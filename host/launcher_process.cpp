#include "launcher_process.hpp"

#include "path_text.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>

#ifdef _WIN32
#include <share.h>
#include <windows.h>
#else
#include <signal.h>
#include <unistd.h>
#endif

namespace
{
std::FILE* open_log(const std::filesystem::path& path)
{
#ifdef _WIN32
    // The file stays readable for other programs while the command runs.
    return _wfsopen(path.c_str(), L"wb", _SH_DENYWR);
#else
    return std::fopen(path.c_str(), "wb");
#endif
}

// Whether a command can be asked to end before it is made to. On Windows that is
// a message for windows, which a console program never sees.
#ifdef _WIN32
constexpr bool k_can_ask = false;
#else
constexpr bool k_can_ask = true;
#endif

// The group of programs the command made of itself and what it starts, or 0. On
// Windows ending the command is enough (see c_process_tree).
int own_group(SDL_Process* process)
{
#ifndef _WIN32
    const auto id = static_cast<pid_t>(SDL_GetNumberProperty(SDL_GetProcessProperties(process), SDL_PROP_PROCESS_PID_NUMBER, 0));
    if (id > 0 && getpgid(id) == id) { return id; }
#endif
    static_cast<void>(process);
    return 0;
}

bool group_lives(int group)
{
#ifndef _WIN32
    return group > 0 && kill(-group, 0) == 0;
#else
    static_cast<void>(group);
    return false;
#endif
}

void end(SDL_Process* process, int group, bool force)
{
#ifndef _WIN32
    if (group > 0)
    {
        kill(-group, force ? SIGKILL : SIGTERM);
        return;
    }
#endif
    static_cast<void>(group);
    SDL_KillProcess(process, force);
}

int exit_code(SDL_Process* process, int reported)
{
#ifdef _WIN32
    // SDL reports 0 for every background process. It still holds the process, so
    // the ID cannot belong to another one yet.
    const auto id = SDL_GetNumberProperty(SDL_GetProcessProperties(process), SDL_PROP_PROCESS_PID_NUMBER, 0);
    DWORD code = 1;
    if (const HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(id)))
    {
        GetExitCodeProcess(handle, &code);
        CloseHandle(handle);
    }
    static_cast<void>(reported);
    return static_cast<int>(code);
#else
    static_cast<void>(process);
    return reported;
#endif
}
}

namespace
{
// The names under which the environment holds a variable
std::vector<std::string> spellings(SDL_Environment* values, const std::string& name)
{
#ifdef _WIN32
    std::vector<std::string> found;
    char** entries = SDL_GetEnvironmentVariables(values);
    for (char** entry = entries; entry && *entry; ++entry)
    {
        const std::string text(*entry);
        const auto other = text.substr(0, text.find('='));
        if (SDL_strcasecmp(other.c_str(), name.c_str()) == 0) { found.push_back(other); }
    }
    SDL_free(entries);
    return found;
#else
    static_cast<void>(values);
    return {name};
#endif
}
}

std::string inherited_variable(const std::string& name)
{
    for (const auto& spelling : spellings(SDL_GetEnvironment(), name))
    {
        if (const char* value = SDL_getenv(spelling.c_str())) { return value; }
    }
    return {};
}

std::string start_separately(const std::vector<std::string>& arguments)
{
    std::vector<const char*> raw;
    for (const auto& argument : arguments) { raw.push_back(argument.c_str()); }
    raw.push_back(nullptr);
    const auto options = SDL_CreateProperties();
    SDL_SetPointerProperty(options, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, raw.data());
    SDL_SetBooleanProperty(options, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
    SDL_Process* process = SDL_CreateProcessWithProperties(options);
    const std::string problem = process ? "" : SDL_GetError();
    SDL_DestroyProperties(options);
    SDL_DestroyProcess(process);
    return problem;
}

c_launcher_process::~c_launcher_process()
{
    m_stop = true;
    if (m_reader.joinable()) { m_reader.join(); }
}

std::string c_launcher_process::start(const std::vector<std::string>& arguments,
                                      const std::vector<std::pair<std::string, std::string>>& environment,
                                      const std::filesystem::path& log, std::function<void()> wake)
{
    if (running()) { return "Another command is still running."; }
    if (arguments.empty()) { return "There is no command to run."; }
    std::vector<const char*> raw;
    for (const auto& argument : arguments) { raw.push_back(argument.c_str()); }
    raw.push_back(nullptr);
    const std::unique_ptr<SDL_Environment, decltype(&SDL_DestroyEnvironment)> values(
        SDL_CreateEnvironment(true), SDL_DestroyEnvironment);
    if (!values) { return SDL_GetError(); }
    for (const auto& [name, value] : environment)
    {
        // Of two spellings, programs would use either.
        for (const auto& spelling : spellings(values.get(), name)) { SDL_UnsetEnvironmentVariable(values.get(), spelling.c_str()); }
        if (!SDL_SetEnvironmentVariable(values.get(), name.c_str(), value.c_str(), true)) { return SDL_GetError(); }
    }
    std::FILE* file = open_log(log);
    if (!file) { return "Could not open the activity log."; }

    const auto options = SDL_CreateProperties();
    SDL_SetPointerProperty(options, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, raw.data());
    SDL_SetPointerProperty(options, SDL_PROP_PROCESS_CREATE_ENVIRONMENT_POINTER, values.get());
    SDL_SetNumberProperty(options, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetNumberProperty(options, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
    SDL_SetBooleanProperty(options, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
#ifdef _WIN32
    // What keeps Windows from opening a console window for the command.
    SDL_SetBooleanProperty(options, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
#endif
    SDL_Process* process = SDL_CreateProcessWithProperties(options);
    const std::string problem = process ? "" : SDL_GetError();
    SDL_DestroyProperties(options);
    if (!process)
    {
        std::fclose(file);
        return "Could not start " + arguments.front() + ": " + problem;
    }
    m_wake = std::move(wake);
    m_output.take(true);
    m_stop = false;
    m_done = false;
    try
    {
        m_reader = std::thread(&c_launcher_process::read, this, process, file);
    }
    catch (const std::exception&)
    {
        SDL_KillProcess(process, true);
        SDL_DestroyProcess(process);
        std::fclose(file);
        return "Could not start the output reader.";
    }
    return {};
}

void c_launcher_process::read(SDL_Process* process, std::FILE* log)
{
    SDL_IOStream* output = SDL_GetProcessOutput(process);
    std::array<char, 16384> bytes{};
    bool logged = output != nullptr;
    bool open = output != nullptr;
    bool exited = false;
    bool killed = false;
    bool forced = false;
    int group = 0;
    Uint64 next_kill = 0;
    int reported = 1;
    for (;;)
    {
        const std::size_t count = open ? SDL_ReadIO(output, bytes.data(), bytes.size()) : 0;
        if (count)
        {
            logged = std::fwrite(bytes.data(), 1, count, log) == count && logged;
            m_output.append({bytes.data(), count});
            m_wake();
        }
        else if (open && SDL_GetIOStatus(output) != SDL_IO_STATUS_NOT_READY)
        {
            open = false;
        }
        if (m_stop && !exited && SDL_GetTicks() >= next_kill)
        {
            if (!killed) { group = own_group(process); }
            forced = killed || !k_can_ask;
            end(process, group, forced);
            killed = true;
            next_kill = SDL_GetTicks() + 2000;
        }
        if (count) { continue; }
        // A program the command started can keep the pipe open. Take what is
        // there after the command ends without waiting for that program.
        if (exited) { break; }
        std::fflush(log);
        // A build tool takes a moment to clean up, and the next command may need its files.
        exited = SDL_WaitProcess(process, false, &reported) && (forced || !group_lives(group));
        if (!exited) { SDL_Delay(12); }
    }
    m_result = {exit_code(process, reported), killed, std::fclose(log) == 0 && logged};
    SDL_DestroyProcess(process);
    m_done = true;
    m_wake();
}

std::optional<c_launcher_process::s_result> c_launcher_process::finish()
{
    if (!running() || !m_done) { return std::nullopt; }
    m_reader.join();
    return m_result;
}
