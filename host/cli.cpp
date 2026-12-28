#include "disc_image.hpp"
#include "capture_view.hpp"
#include "code_windows.hpp"
#include "core_elf.hpp"
#include "patches.hpp"
#include "regression.hpp"
#include "web_server.hpp"

#include <algorithm>
#include <atomic>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#ifdef PS2CTL_HAS_ZLIB
#include <zlib.h>
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

// These use the Windows headers the way they are set up above.
#include "card_files.hpp"
#include "disk_space.hpp"
#include "game_backup.hpp"
#include "game_code.hpp"
#include "game_files.hpp"
#include "game_title.hpp"
#include "process_tree.hpp"
#include "self_update.hpp"

namespace
{

namespace fs = std::filesystem;

fs::path g_root = PS2_SOURCE_DIR;

std::optional<std::string> environment_value(const char* name)
{
#ifdef _WIN32
    char* value = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&value, &length, name) != 0 || !value) return std::nullopt;
    std::string result(value);
    std::free(value);
    return result;
#else
    const char* value = std::getenv(name);
    if (!value) return std::nullopt;
    return std::string(value);
#endif
}

void print_usage()
{
    std::cout <<
        "PS2 Web Recomp workbench\n\n"
        "Usage: ps2ctl <command> [arguments]\n\n"
        "Commands:\n"
        "  games                                      List configured games\n"
        "  port <name> <disc-image> [port-options]    Prepare and build a game\n"
        "  build <name> [--native [native-options]] [--clean]\n"
        "                                             Rebuild a game version, with --clean from scratch\n"
        "  improve <name>                             Translate the code that playing found, and rebuild\n"
        "  serve <name> [port] [--host ADDRESS] [--game DIR] [--record DIR] [--no-open]\n"
        "  serve --build DIR --disc IMAGE [port] [--host ADDRESS] [--game DIR] [--record DIR] [--no-open]\n"
        "  run <name> [--no-build] [runtime-options]  Update VU1 programs and play\n"
        "  saves <name> [restore|import|export FILE]  List, put back or exchange memory cards\n"
        "  backup <name>                              Create and verify a game ZIP\n"
        "  restore [<backup.zip> [--replace]]         List the backups, or put a game back from one\n"
        "  delete <name> --yes                        Permanently remove a game and its builds\n"
        "  space [<name> --remove-builds | --remove-leftovers [--yes]]\n"
        "                                             Show what games take up on the disk, and free some of it\n"
        "  doctor                                     Check local build tools\n"
        "  version [name]                             Show what a report about a problem should mention\n"
        "  update [--check]                           Download a newer version and rebuild ps2ctl and the launcher\n"
        "  setup [--native-only] [--gs-backend NAME] [--llvm ROOT]\n"
        "                                             Prepare the toolchain\n"
        "  disc <info|list|extract|modules|iso> ...   Inspect and extract disc images\n"
        "  core convert <CORE.GT3/GT4> <output.elf>  Convert a GT CORE image\n"
        "  core dump <ram.bin> <start> <end> <entry> <output.elf>\n"
        "  windows <list|capture|disc|seed|pointers|split> ...\n"
        "  report <cpu|gpu> ...                       Summarize CPU or GPU profiling output\n"
        "  capture-view <capture-dir>                  Generate a GS capture viewer\n"
        "  regress [record <game> [options] | game...] Record or replay native runs\n"
        "  bench <game> <state...> [options]            Measure native CPU/GPU performance\n"
        "  patches <game> <list|apply|clear> ...      Manage installed game patches\n"
        "  pnach <crc|apply> ...                     Inspect or apply PCSX2 patches\n"
        "  templates build <game>                    Build MGS2/MGS3 code templates\n"
        "  help                                       Show this help\n\n"
        "Run ps2ctl port without arguments for its options. Native options: --quick,\n"
        "--gs-backend sdl|wgpu|software.\n";
}

std::string lowercase(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c)
    {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

std::string trim(std::string value)
{
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::string unquote_path(std::string value)
{
    value = trim(std::move(value));
    if (value.size() >= 2 && value.front() == value.back() &&
        (value.front() == '"' || value.front() == '\''))
        value = value.substr(1, value.size() - 2);
    return value;
}

// Each platform keeps its own names, so a checkout shared between a Windows and
// another build never mixes their compilers.
fs::path tool_build_directory()
{
#ifdef _WIN32
    return g_root / "build" / "tools-llvm";
#else
    return g_root / "build" / "tools";
#endif
}

fs::path native_build_directory(const std::string& name)
{
#ifdef _WIN32
    return g_root / "build" / ("native-" + name + "-llvm");
#else
    return g_root / "build" / ("native-" + name);
#endif
}

#ifdef _WIN32
fs::path llvm_root_setting()
{
    return g_root / "build" / "workbench" / "llvm-root.txt";
}

std::optional<fs::path> configured_llvm_root()
{
    if (const auto environment = environment_value("PS2_LLVM_ROOT"))
        return fs::path(unquote_path(*environment));
    std::ifstream input(llvm_root_setting());
    std::string value;
    if (!std::getline(input, value)) return std::nullopt;
    value = unquote_path(std::move(value));
    if (value.empty()) return std::nullopt;
    return fs::path(value);
}
#endif

std::optional<fs::path> find_program(std::string_view name)
{
    const auto path_value = environment_value("PATH");
    if (!path_value) return std::nullopt;
    const std::string& paths = *path_value;
#ifdef _WIN32
    constexpr char separator = ';';
    constexpr std::string_view extensions[] = {".exe", ".cmd", ".bat", ""};
#else
    constexpr char separator = ':';
    constexpr std::string_view extensions[] = {""};
#endif
    std::size_t begin = 0;
    while (begin <= paths.size())
    {
        const std::size_t end = paths.find(separator, begin);
        const fs::path directory = paths.substr(begin, end == std::string::npos ? end : end - begin);
        for (const std::string_view extension : extensions)
        {
            fs::path candidate = directory / (std::string(name) + std::string(extension));
            std::error_code ec;
            if (fs::is_regular_file(candidate, ec)) return candidate;
        }
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    return std::nullopt;
}

#ifdef _WIN32
std::wstring widen(const std::string& value)
{
    if (value.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                            static_cast<int>(value.size()), nullptr, 0);
    if (length <= 0) return {};
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                        static_cast<int>(value.size()), result.data(), length);
    return result;
}

std::wstring quote_windows_argument(std::wstring_view value)
{
    std::wstring result = L"\"";
    std::size_t slashes = 0;
    for (const wchar_t c : value)
    {
        if (c == L'\\')
        {
            ++slashes;
        }
        else if (c == L'"')
        {
            result.append(slashes * 2 + 1, L'\\');
            result.push_back(c);
            slashes = 0;
        }
        else
        {
            result.append(slashes, L'\\');
            result.push_back(c);
            slashes = 0;
        }
    }
    result.append(slashes * 2, L'\\');
    result.push_back(L'"');
    return result;
}

int run_process(const std::vector<std::string>& arguments)
{
    if (arguments.empty()) return 2;
    std::wstring command;
    const std::string extension = lowercase(fs::path(arguments.front()).extension().string());
    if (extension == ".bat" || extension == ".cmd")
    {
        command = L"cmd.exe /d /s /c \"\"" + widen(arguments.front()) + L"\"";
        for (std::size_t i = 1; i < arguments.size(); ++i)
        {
            command.push_back(L' ');
            command += quote_windows_argument(widen(arguments[i]));
        }
        command.push_back(L'"');
    }
    else
    {
        for (const std::string& argument : arguments)
        {
            if (!command.empty()) command.push_back(L' ');
            command += quote_windows_argument(widen(argument));
        }
    }
    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    const std::wstring working_directory = g_root.wstring();
    if (!CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, TRUE, 0, nullptr,
                        working_directory.c_str(), &startup, &process))
    {
        std::cerr << "Could not start " << arguments.front() << " (Windows error " << GetLastError() << ")\n";
        return 127;
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return static_cast<int>(exit_code);
}

int run_process_to_file(const std::vector<std::string>& arguments, const fs::path& output_path)
{
    if (arguments.empty()) return 2;
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE output = CreateFileW(output_path.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                &security, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (output == INVALID_HANDLE_VALUE) return 127;
    std::wstring command;
    for (const std::string& argument : arguments)
    {
        if (!command.empty()) command.push_back(L' ');
        command += quote_windows_argument(widen(argument));
    }
    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = output;
    startup.hStdError = output;
    PROCESS_INFORMATION process{};
    const std::wstring working_directory = g_root.wstring();
    const BOOL created = CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, TRUE, 0,
                                        nullptr, working_directory.c_str(), &startup, &process);
    CloseHandle(output);
    if (!created) return 127;
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return static_cast<int>(exit_code);
}
#else
int run_process(const std::vector<std::string>& arguments)
{
    if (arguments.empty()) return 2;
    const pid_t child = fork();
    if (child < 0)
    {
        std::cerr << "Could not start " << arguments.front() << "\n";
        return 127;
    }
    if (child == 0)
    {
        if (chdir(g_root.c_str()) != 0) _exit(126);
        std::vector<char*> argv;
        argv.reserve(arguments.size() + 1);
        for (const std::string& argument : arguments)
            argv.push_back(const_cast<char*>(argument.c_str()));
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    int status = 0;
    if (waitpid(child, &status, 0) < 0) return 127;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

int run_process_to_file(const std::vector<std::string>& arguments, const fs::path& output_path)
{
    if (arguments.empty()) return 2;
    const pid_t child = fork();
    if (child < 0) return 127;
    if (child == 0)
    {
        if (chdir(g_root.c_str()) != 0) _exit(126);
        const int output = open(output_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (output < 0 || dup2(output, STDOUT_FILENO) < 0 || dup2(output, STDERR_FILENO) < 0) _exit(126);
        close(output);
        std::vector<char*> argv;
        argv.reserve(arguments.size() + 1);
        for (const std::string& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    int status = 0;
    if (waitpid(child, &status, 0) < 0) return 127;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}
#endif

std::vector<std::string> tail_arguments(int argc, char** argv, int start)
{
    std::vector<std::string> result;
    for (int i = start; i < argc; ++i) result.emplace_back(argv[i]);
    return result;
}

std::optional<fs::path> boot_elf(const fs::path& game)
{
    const fs::path patched = game / "patched";
    std::error_code ec;
    if (fs::is_directory(patched, ec))
    {
        for (const auto& entry : fs::directory_iterator(patched, ec))
            if (entry.is_regular_file()) return entry.path();
    }
    const fs::path core = game / "core.elf";
    if (fs::is_regular_file(core)) return core;

    std::ifstream config(game / "disc" / "SYSTEM.CNF");
    if (!config) return std::nullopt;
    std::string wanted;
    for (std::string line; std::getline(config, line);)
    {
        const auto equals = line.find('=');
        if (equals == std::string::npos || lowercase(trim(line.substr(0, equals))) != "boot2") continue;
        std::string boot = trim(line.substr(equals + 1));
        if (!boot.empty() && boot.front() == '"' && boot.back() == '"')
            boot = boot.substr(1, boot.size() - 2);
        const auto slash = boot.find_last_of("\\/");
        boot = slash == std::string::npos ? boot : boot.substr(slash + 1);
        const auto version = boot.find(';');
        if (version != std::string::npos) boot.resize(version);
        wanted = lowercase(boot);
        break;
    }
    if (wanted.empty()) return std::nullopt;
    const fs::path disc = game / "disc";
    for (const auto& entry : fs::recursive_directory_iterator(disc, ec))
        if (entry.is_regular_file() && lowercase(entry.path().filename().string()) == wanted)
            return entry.path();
    return std::nullopt;
}

class c_environment_scope
{
public:
    explicit c_environment_scope(const std::map<std::string, std::string>& values)
    {
        for (const auto& [name, value] : values)
        {
            const auto old_value = environment_value(name.c_str());
            m_previous.emplace_back(name, old_value);
#ifdef _WIN32
            _putenv_s(name.c_str(), value.c_str());
#else
            setenv(name.c_str(), value.c_str(), 1);
#endif
        }
    }

    ~c_environment_scope()
    {
        for (const auto& [name, old_value] : m_previous)
        {
#ifdef _WIN32
            _putenv_s(name.c_str(), old_value ? old_value->c_str() : "");
#else
            if (old_value) setenv(name.c_str(), old_value->c_str(), 1);
            else unsetenv(name.c_str());
#endif
        }
    }

private:
    std::vector<std::pair<std::string, std::optional<std::string>>> m_previous;
};

void print_log_tail(const fs::path& path, std::size_t count)
{
    std::ifstream input(path);
    std::vector<std::string> lines;
    for (std::string line; std::getline(input, line);)
    {
        lines.push_back(std::move(line));
        if (lines.size() > count) lines.erase(lines.begin());
    }
    for (const auto& line : lines) std::cerr << line << '\n';
}

int run_with_environment_to_file(const std::vector<std::string>& arguments,
                                 const std::map<std::string, std::string>& environment,
                                 const fs::path& output)
{
    c_environment_scope scope(environment);
    return run_process_to_file(arguments, output);
}

std::string executable_suffix()
{
#ifdef _WIN32
    return ".exe";
#else
    return {};
#endif
}

class c_temporary_directory
{
public:
    explicit c_temporary_directory(fs::path path) : m_path(std::move(path))
    {
        std::error_code ec;
        fs::remove_all(m_path, ec);
        fs::create_directories(m_path);
    }

    ~c_temporary_directory()
    {
        std::error_code ec;
        fs::remove_all(m_path, ec);
    }

    const fs::path& path() const { return m_path; }

private:
    fs::path m_path;
};

int cmake_configure(const fs::path& build, const std::vector<std::string>& options)
{
    std::vector<std::string> args{"cmake", "-S", g_root.string(), "-B", build.string(), "-G", "Ninja",
                                  "-DCMAKE_BUILD_TYPE=Release"};
    args.insert(args.end(), options.begin(), options.end());
    return run_process(args);
}

int cmake_build(const fs::path& build, const std::vector<std::string>& targets)
{
    std::vector<std::string> args{"cmake", "--build", build.string(), "--target"};
    args.insert(args.end(), targets.begin(), targets.end());
    return run_process(args);
}

std::optional<fs::path> find_emsdk_tool(const fs::path& emsdk, const fs::path& category,
                                        const std::string& executable)
{
    const fs::path versions = emsdk / category;
    std::error_code ec;
    if (!fs::is_directory(versions, ec)) return std::nullopt;
    std::vector<fs::path> candidates;
    for (const auto& entry : fs::directory_iterator(versions, ec))
        if (entry.is_directory()) candidates.push_back(entry.path());
    std::sort(candidates.rbegin(), candidates.rend());
    for (const fs::path& candidate : candidates)
    {
        const fs::path tool = candidate / executable;
        if (fs::is_regular_file(tool, ec)) return tool;
    }
    return std::nullopt;
}

std::map<std::string, std::string> emsdk_environment(const fs::path& emsdk)
{
#ifdef _WIN32
    constexpr char path_separator = ';';
    constexpr const char* node_name = "node.exe";
    constexpr const char* python_name = "python.exe";
#else
    constexpr char path_separator = ':';
    constexpr const char* node_name = "bin/node";
    constexpr const char* python_name = "bin/python3";
#endif
    const std::string current_path = environment_value("PATH").value_or(std::string());
    std::string path = (emsdk / "upstream" / "emscripten").string();
    path.push_back(path_separator);
    path += (emsdk / "node").string();
    path.push_back(path_separator);
    path += (emsdk / "python").string();
    if (!current_path.empty())
    {
        path.push_back(path_separator);
        path += current_path;
    }
    std::map<std::string, std::string> environment{
        {"EMSDK", emsdk.string()}, {"PATH", std::move(path)}};
    if (const auto node = find_emsdk_tool(emsdk, "node", node_name))
        environment.emplace("EMSDK_NODE", node->string());
    if (const auto python = find_emsdk_tool(emsdk, "python", python_name))
        environment.emplace("EMSDK_PYTHON", python->string());
    return environment;
}

void open_browser(const std::string& url)
{
#ifdef _WIN32
    const std::vector<std::string> command{"rundll32", "url.dll,FileProtocolHandler", url};
#elif defined(__APPLE__)
    const std::vector<std::string> command{"open", url};
#else
    const std::vector<std::string> command{"xdg-open", url};
#endif
    if (!find_program(command.front())) return;
    static_cast<void>(run_process(command));
}

#ifndef _WIN32
// Compiler versions on PATH such as clang++-19, newest first.
std::vector<std::string> versioned_clang()
{
    std::map<unsigned long, std::string, std::greater<>> found;
    std::istringstream paths(environment_value("PATH").value_or(""));
    for (std::string directory; std::getline(paths, directory, ':');)
    {
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(directory, ec))
        {
            const std::string name = entry.path().filename().string();
            constexpr std::string_view prefix = "clang++-";
            if (!name.starts_with(prefix) || name.size() == prefix.size() || name.size() > prefix.size() + 4 ||
                name.find_first_not_of("0123456789", prefix.size()) != std::string::npos) continue;
            found.emplace(std::stoul(name.substr(prefix.size())), name);
        }
    }
    std::vector<std::string> result;
    for (auto& [version, name] : found) result.push_back(std::move(name));
    return result;
}

struct s_cxx_compiler
{
    std::string m_path;
    bool m_libcxx = false;
};

// The translated code needs a C++20 compiler with <format>. $CXX wins when it
// works; otherwise the newest clang++ (with its own libc++ if the system
// libstdc++ predates GCC 13), then g++.
const std::optional<s_cxx_compiler>& project_compiler()
{
    static const std::optional<s_cxx_compiler> chosen = []() -> std::optional<s_cxx_compiler>
    {
        std::vector<std::string> candidates;
        if (const auto wanted = environment_value("CXX"); wanted && !wanted->empty()) candidates.push_back(*wanted);
        for (auto& name : versioned_clang()) candidates.push_back(std::move(name));
        candidates.insert(candidates.end(), {"clang++", "g++"});
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        const c_temporary_directory probe(g_root / "build" / "workbench" / ("check-cxx-" + std::to_string(nonce)));
        const fs::path source = probe.path() / "probe.cpp";
        std::ofstream(source) << "#include <format>\nint main() { return std::format(\"{}\", 1).size() != 1; }\n";
        for (const auto& candidate : candidates)
        {
            const auto path = candidate.find('/') == std::string::npos ? find_program(candidate) : fs::path(candidate);
            if (!path) continue;
            for (const bool libcxx : {false, true})
            {
                std::vector<std::string> command{path->string(), "-std=c++20"};
                if (libcxx) command.emplace_back("-stdlib=libc++");
                command.insert(command.end(), {source.string(), "-o", (probe.path() / "probe").string()});
                if (run_process_to_file(command, probe.path() / "log.txt") == 0) return s_cxx_compiler{path->string(), libcxx};
            }
        }
        std::cerr << "No C++ compiler here has <format>. Install clang 17 or newer with libc++ (such as clang-19 and\n"
                     "libc++-19-dev) or GCC 13 or newer, or point CXX at one.\n";
        return std::nullopt;
    }();
    return chosen;
}
#endif

// A build folder keeps the compiler it was first configured with: CMake drops
// every other setting when that changes.
bool add_compiler(std::vector<std::string>& options, const fs::path& build)
{
#ifdef _WIN32
    static_cast<void>(build);
    const auto llvm_root = configured_llvm_root();
    if (!llvm_root)
    {
        std::cerr << "Set the LLVM SDK root with setup --llvm ROOT first.\n";
        return false;
    }
    const fs::path compiler = *llvm_root / "bin" / "clang-cl.exe";
    if (!fs::is_regular_file(compiler))
    {
        std::cerr << "clang-cl.exe was not found under " << llvm_root->string() << "\\bin.\n";
        return false;
    }
    options.emplace_back("-DCMAKE_CXX_COMPILER=" + compiler.string());
#else
    if (fs::is_regular_file(build / "build.ninja")) return true;
    const auto& compiler = project_compiler();
    if (!compiler) return false;
    options.emplace_back("-DCMAKE_CXX_COMPILER=" + compiler->m_path);
    if (compiler->m_libcxx) options.emplace_back("-DCMAKE_CXX_FLAGS=-stdlib=libc++");
#endif
    return true;
}

int build_tools()
{
    const fs::path build = tool_build_directory();
    // The translation tools need no native GPU library.
    std::vector<std::string> options{"-DPS2_SDL_GPU=OFF", "-DPS2_NATIVE_WGPU=OFF"};
    if (!add_compiler(options, build) || cmake_configure(build, options) != 0) return 1;
    std::vector<std::string> targets{"eerecomp", "vurecomp", "eetemplates"};
#ifdef PS2CTL_HAS_ZLIB
    targets.emplace_back("mgs_stages");
#endif
    return cmake_build(build, targets);
}

// Track the input recordings separately for each native build. The shared
// generated table may have been updated by a browser build since the last link.
std::string vu1_manifest(const fs::path& game)
{
    const auto captures = game / "vu1";
    if (!fs::is_directory(captures)) return {};
    std::vector<std::string> rows;
    for (const auto& file : fs::directory_iterator(captures))
    {
        if (file.is_regular_file() && file.path().extension() == ".bin")
        {
            rows.push_back(file.path().filename().string() + " " + std::to_string(file.file_size()) + " " +
                           std::to_string(static_cast<long long>(file.last_write_time().time_since_epoch().count())) + "\n");
        }
    }
    std::sort(rows.begin(), rows.end());
    std::string result;
    for (const auto& row : rows)
    {
        result += row;
    }
    return result;
}

int translate_recorded_vu1(const std::string& name, const fs::path& generated, const std::string& manifest)
{
    const auto captures = g_root / "games" / name / "vu1";
    if (manifest.empty()) return 0;
    const auto count = std::count(manifest.begin(), manifest.end(), '\n');
    const fs::path tools = tool_build_directory();
    std::cout << "Translating " << count << " recorded VU1 programs...\n" << std::flush;
    if (fs::is_regular_file(tools / "CMakeCache.txt"))
    {
        if (cmake_build(tools, {"vurecomp"}) != 0) return 1;
    }
    else if (build_tools() != 0)
    {
        return 1;
    }
    const auto compiler = tools / ("vurecomp" + executable_suffix());
    return run_process({compiler.string(), captures.string(), generated.string()});
}

std::optional<fs::path> configured_gpu_package(const char* environment, const char* file)
{
    if (const auto value = environment_value(environment); value && !value->empty())
        return fs::path(unquote_path(*value));
    std::ifstream input(g_root / "build" / "workbench" / file);
    std::string value;
    if (!std::getline(input, value) || value.empty()) return std::nullopt;
    return fs::path(value);
}

bool has_sdl_package(const std::optional<fs::path>& path)
{
    return path && (fs::is_regular_file(*path / "SDL3Config.cmake") ||
                    fs::is_regular_file(*path / "sdl3-config.cmake"));
}

bool managed_sdl(bool browser)
{
    const auto supplied = environment_value(browser ? "PS2_WEB_SDL3_DIR" : "PS2_NATIVE_SDL3_DIR");
    return !supplied || supplied->empty();
}

fs::path emsdk_directory()
{
    const auto configured = environment_value("EMSDK");
    return configured && !configured->empty() ? fs::path(*configured) : g_root / "tools" / "emsdk";
}

fs::path emsdk_toolchain()
{
    return emsdk_directory() / "upstream" / "emscripten" / "cmake" / "Modules" / "Platform" / "Emscripten.cmake";
}

int setup_managed_sdl(bool browser, bool check_only)
{
    std::vector<std::string> args{"cmake", "-DPS2_ROOT=" + g_root.string(),
        std::string("-DPS2_WASM=") + (browser ? "ON" : "OFF")};
    if (browser) args.emplace_back("-DPS2_EMSDK=" + emsdk_directory().string());
    if (check_only)
    {
        args.emplace_back("-DPS2_CHECK_ONLY=ON");
    }
#ifdef _WIN32
    else if (!browser)
    {
        const auto llvm = configured_llvm_root();
        if (!llvm)
        {
            std::cerr << "Set the LLVM SDK root with setup --llvm ROOT first.\n";
            return 1;
        }
        args.emplace_back("-DPS2_CLANG_CL=" + (*llvm / "bin" / "clang-cl.exe").string());
    }
#else
    else if (!browser)
    {
        const auto& compiler = project_compiler();
        if (!compiler) return 1;
        args.emplace_back("-DPS2_CXX_COMPILER=" + compiler->m_path);
    }
#endif
    args.emplace_back("-P");
    args.emplace_back((g_root / "cmake" / "setup_launcher_sdl.cmake").string());
    if (!check_only) return run_process(args);
    fs::create_directories(g_root / "build" / "workbench");
    return run_process_to_file(args, g_root / "build" / "workbench" / "sdl-check.log");
}

// Asks the setup script itself, so a changed SDL pin or patch, or another
// Emscripten release, needs no rebuilt ps2ctl to be noticed.
bool sdl_package_current(bool browser)
{
    return setup_managed_sdl(browser, true) == 0;
}

#ifdef _WIN32
fs::path native_sdl_manifest()
{
    return g_root / "build" / "workbench" / "sdl3-webgpu" / "native-install" / "ps2-sdl.manifest";
}

fs::path dawn_runtime_directory()
{
    return g_root / "build" / "workbench" / "sdl3-webgpu" / "native-runtime";
}

bool ensure_dawn_runtime()
{
    const auto runtime = dawn_runtime_directory();
    for (const char* dll : {"dxcompiler.dll", "dxil.dll", "d3dcompiler_47.dll"})
    {
        if (!fs::is_regular_file(runtime / dll))
        {
            std::cout << "Preparing Dawn Windows shader compiler runtime...\n" << std::flush;
            if (run_process({"cmake", "-DPS2_ROOT=" + g_root.string(),
                "-DPS2_SDL_WORK_DIR=" + (g_root / "build" / "workbench").string(), "-P",
                (g_root / "cmake" / "setup_dawn_runtime.cmake").string()}) != 0)
            {
                return false;
            }
            break;
        }
    }
    for (const char* dll : {"dxcompiler.dll", "dxil.dll", "d3dcompiler_47.dll"})
    {
        if (!fs::is_regular_file(runtime / dll))
        {
            std::cerr << "Missing Dawn runtime dependency: " << (runtime / dll).string() << '\n';
            return false;
        }
    }
    return true;
}
#endif

// Makes the SDL package for SDL_GPU ready: checks one named in the environment,
// builds or refreshes the managed one.
bool ensure_sdl_package(bool browser)
{
    const char* variable = browser ? "PS2_WEB_SDL3_DIR" : "PS2_NATIVE_SDL3_DIR";
    if (!managed_sdl(browser))
    {
        const auto supplied = configured_gpu_package(variable, "");
        if (!has_sdl_package(supplied))
        {
            std::cerr << variable << " holds no SDL3 CMake package: " << supplied->string() << '\n';
            return false;
        }
    }
    else if (!sdl_package_current(browser))
    {
        std::cout << "Preparing pinned SDL3 WebGPU package (" << (browser ? "wasm" : "native") << ")...\n" << std::flush;
        std::optional<c_environment_scope> scope;
        if (browser) scope.emplace(emsdk_environment(emsdk_directory()));
        if (setup_managed_sdl(browser, false) != 0)
        {
            std::cerr << "Building SDL3 failed. " << (browser ? "PS2_WEB_GS_BACKEND=wgpu builds the page" :
                "--gs-backend wgpu or software builds the native runner") << " without it.\n";
            return false;
        }
    }
#ifdef _WIN32
    if (!browser) return ensure_dawn_runtime();
#endif
    return true;
}

// The library the legacy backend links. CMake falls back to software rendering
// without it, so a missing one has to be an error here.
bool ensure_wgpu_native()
{
#ifdef _WIN32
    const fs::path library = g_root / "third_party" / "wgpu-native" / "lib" / "wgpu_native.dll.lib";
#else
    const fs::path library = g_root / "third_party" / "wgpu-native" / "lib" / "libwgpu_native.a";
#endif
    if (fs::is_regular_file(library)) return true;
    std::cout << "Fetching wgpu-native...\n" << std::flush;
    return run_process({"cmake", "-DPS2_ROOT=" + g_root.string(), "-P",
                        (g_root / "cmake" / "setup_wgpu_native.cmake").string()}) == 0 && fs::is_regular_file(library);
}

enum class e_backend { sdl, wgpu, software };

std::string_view backend_name(e_backend backend)
{
    return backend == e_backend::sdl ? "sdl" : backend == e_backend::wgpu ? "wgpu" : "software";
}

std::optional<e_backend> parse_backend(std::string_view name)
{
    for (const auto backend : {e_backend::sdl, e_backend::wgpu, e_backend::software})
        if (name == backend_name(backend)) return backend;
    std::cerr << "Invalid native GS backend: " << name << " (expected sdl, wgpu or software).\n";
    return std::nullopt;
}

struct s_native_options
{
    std::optional<e_backend> m_backend;
    std::optional<bool> m_quick;
    // Rebuilds keep what the last port or build chose; those two start over from the default.
    bool m_keep_backend = true;
};

std::string cache_text(const fs::path& build)
{
    std::ifstream cache(build / "CMakeCache.txt");
    return {std::istreambuf_iterator<char>(cache), std::istreambuf_iterator<char>()};
}

// SDL_GPU is the default wherever cmake/setup_sdl_webgpu.cmake can build its SDL.
// SDL turns its WebGPU driver off on macOS, Dawn has no Linux package for other
// processors, and that package needs the libstdc++ of GCC 13, which
// project_compiler replaces with libc++ on older systems. Those keep wgpu-native.
std::optional<e_backend> native_backend(const fs::path& build, const s_native_options& options)
{
    if (options.m_backend) return options.m_backend;
    if (const auto wanted = environment_value("PS2_NATIVE_GS_BACKEND"); wanted && !wanted->empty())
        return parse_backend(*wanted);
    if (options.m_keep_backend)
    {
        std::ifstream receipt(build / "gs-backend.txt");
        std::string name;
        if (std::getline(receipt, name)) return parse_backend(name);
        // Builds without the receipt predate SDL_GPU as the default, so only that choice counts.
        if (cache_text(build).find("PS2_SDL_GPU:BOOL=ON") != std::string::npos) return e_backend::sdl;
    }
    if (!managed_sdl(false)) return e_backend::sdl;
#ifdef _WIN32
    return e_backend::sdl;
#elif defined(__linux__) && defined(__x86_64__)
    const auto& compiler = project_compiler();
    if (!compiler) return std::nullopt;
    return compiler->m_libcxx ? e_backend::wgpu : e_backend::sdl;
#else
    return e_backend::wgpu;
#endif
}

bool ensure_native_backend(e_backend backend)
{
    return backend == e_backend::sdl ? ensure_sdl_package(false) : backend == e_backend::wgpu ? ensure_wgpu_native() : true;
}

std::vector<std::string> native_backend_flags(e_backend backend)
{
    // wgpu-native and the Dawn inside a managed SDL define the same symbols, so a
    // build that leaves SDL_GPU must look for the system's SDL again.
    if (backend != e_backend::sdl)
        return {"-DPS2_SDL_GPU=OFF", std::string("-DPS2_NATIVE_WGPU=") + (backend == e_backend::wgpu ? "ON" : "OFF"),
                "-USDL3_DIR", "-UDawn_DIR"};
    std::vector<std::string> options{"-DPS2_SDL_GPU=ON", "-DPS2_NATIVE_WGPU=OFF"};
    if (const auto sdl = configured_gpu_package("PS2_NATIVE_SDL3_DIR", "sdl3-native-dir.txt"))
        options.emplace_back("-DSDL3_DIR=" + sdl->string());
    const auto own_dawn = environment_value("PS2_DAWN_DIR");
    if (managed_sdl(false) || (own_dawn && !own_dawn->empty()))
    {
        if (const auto dawn = configured_gpu_package("PS2_DAWN_DIR", "dawn-dir.txt"))
            options.emplace_back("-DDawn_DIR=" + dawn->string());
    }
#ifdef _WIN32
    options.emplace_back("-DPS2_DAWN_RUNTIME_DIR=" + dawn_runtime_directory().string());
#endif
    return options;
}

// The page draws through SDL_GPU unless PS2_WEB_GS_BACKEND asks for the older
// direct WebGPU renderer.
std::optional<e_backend> web_backend()
{
    const auto wanted = environment_value("PS2_WEB_GS_BACKEND");
    if (!wanted || wanted->empty() || *wanted == "sdl") return e_backend::sdl;
    if (*wanted == "wgpu") return e_backend::wgpu;
    std::cerr << "Invalid PS2_WEB_GS_BACKEND: " << *wanted << " (expected sdl or wgpu).\n";
    return std::nullopt;
}

int build_native(const std::string& name, const fs::path& generated, const s_native_options& choice = {})
{
    const auto manifest = vu1_manifest(g_root / "games" / name);
    const fs::path build = native_build_directory(name);
    const auto backend = native_backend(build, choice);
    if (!backend || !ensure_native_backend(*backend)) return 1;
    std::vector<std::string> options{"-DPS2_GENERATED=" + generated.string()};
    if (choice.m_quick) options.emplace_back(std::string("-DPS2_GAME_FLAGS=") + (*choice.m_quick ? "-O1" : ""));
    if (!add_compiler(options, build)) return 1;
    const auto flags = native_backend_flags(*backend);
    options.insert(options.end(), flags.begin(), flags.end());
    if (translate_recorded_vu1(name, generated, manifest) != 0) return 1;
    if (cmake_configure(build, options) != 0) return 1;
    if (cmake_build(build, {"ps2run"}) != 0) return 1;
#ifdef _WIN32
    if (*backend == e_backend::sdl && managed_sdl(false))
    {
        std::ofstream surface_stamp(build / "sdl-surface.manifest", std::ios::trunc);
        surface_stamp << "Windows WebGPU surface and adapter fixes v2\n";
        surface_stamp.close();
        if (!surface_stamp)
        {
            std::cerr << "Could not save the SDL surface qualification receipt.\n";
            return 1;
        }
    }
#endif
    std::ofstream(build / "gs-backend.txt", std::ios::trunc) << backend_name(*backend) << '\n';
    std::ofstream stamp(build / "vu1.manifest", std::ios::binary);
    stamp << manifest;
    stamp.close();
    if (!stamp)
    {
        std::cerr << "Could not save the VU1 recording list. The next launch may rebuild.\n";
    }
    return 0;
}

// The BOOT2 value as the disc spells it, the argv[0] a game sees.
std::string boot_value_from_system_cnf(const fs::path& path)
{
    std::ifstream input(path);
    if (!input) throw std::runtime_error("cannot read SYSTEM.CNF");
    for (std::string line; std::getline(input, line);)
    {
        const auto equals = line.find('=');
        if (equals == std::string::npos || lowercase(trim(line.substr(0, equals))) != "boot2") continue;
        std::string value = trim(line.substr(equals + 1));
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
            value = value.substr(1, value.size() - 2);
        return value;
    }
    throw std::runtime_error("SYSTEM.CNF does not define BOOT2");
}

std::string boot_file_from_system_cnf(const fs::path& path)
{
    std::string value = boot_value_from_system_cnf(path);
    const auto colon = value.find(':');
    if (colon != std::string::npos) value.erase(0, colon + 1);
    std::replace(value.begin(), value.end(), '\\', '/');
    while (!value.empty() && value.front() == '/') value.erase(value.begin());
    const auto version = value.find(';');
    if (version != std::string::npos) value.resize(version);
    if (value.empty() || value.find("..") != std::string::npos)
        throw std::runtime_error("SYSTEM.CNF contains an invalid BOOT2 path");
    return value;
}

bool text_file_has_data(const fs::path& path)
{
    std::ifstream input(path);
    for (std::string line; std::getline(input, line);)
        if (!trim(line).empty()) return true;
    return false;
}

std::string source_fingerprint(const fs::path& path)
{
    const fs::path absolute = fs::absolute(path).lexically_normal();
    const auto size = fs::file_size(absolute);
    const auto modified = fs::last_write_time(absolute).time_since_epoch().count();
    return absolute.string() + "\t" + std::to_string(size) + "\t" +
           std::to_string(static_cast<long long>(modified));
}

struct s_regression_options
{
    std::uint64_t m_frames = 3000;
    std::uint64_t m_frame_every = 0;
    std::vector<std::string> m_presses;
    fs::path m_state;
    // Recordings in the format of the former regress.sh always ran with an empty card.
    bool m_state_card = true;
};

struct s_regression_result
{
    std::string m_summary;
    std::vector<std::pair<std::string, std::string>> m_frames;
};

bool read_regression_record(const fs::path& path, s_regression_options& options,
                            s_regression_result& result)
{
    std::ifstream input(path);
    std::string line;
    if (!std::getline(input, line)) return false;
    if (line.starts_with("run "))
    {
        options.m_state_card = false;
        std::vector<std::string> arguments;
        std::string current;
        bool escaped = false;
        for (const char c : std::string_view(line).substr(4))
        {
            if (escaped) { current.push_back(c); escaped = false; }
            else if (c == '\\') escaped = true;
            else if (std::isspace(static_cast<unsigned char>(c)))
            {
                if (!current.empty()) { arguments.push_back(std::move(current)); current.clear(); }
            }
            else current.push_back(c);
        }
        if (escaped) current.push_back('\\');
        if (!current.empty()) arguments.push_back(std::move(current));
        for (std::size_t i = 0; i < arguments.size(); ++i)
        {
            if (i + 1 >= arguments.size()) return false;
            const std::string& option = arguments[i++];
            const std::string& value = arguments[i];
            if (option == "--frames") options.m_frames = std::strtoull(value.c_str(), nullptr, 10);
            else if (option == "--frame-every") options.m_frame_every = std::strtoull(value.c_str(), nullptr, 10);
            else if (option == "--press") options.m_presses.push_back(value);
            else if (option == "--load-state") options.m_state = value;
            else return false;
        }
        while (std::getline(input, line))
        {
            if (line.starts_with("stopped ")) result.m_summary = line;
            else
            {
                std::istringstream row(line);
                std::string name, digest;
                if (row >> name >> digest) result.m_frames.emplace_back(std::move(name), std::move(digest));
            }
        }
        if (!options.m_frame_every) options.m_frame_every = std::max<std::uint64_t>(1, options.m_frames / 6);
        return options.m_frames != 0 && !result.m_summary.empty();
    }
    if (line != "PS2CTL_REGRESSION 1") return false;
    while (std::getline(input, line))
    {
        std::istringstream row(line);
        std::string key;
        row >> key;
        if (key == "frames") row >> options.m_frames;
        else if (key == "frame_every") row >> options.m_frame_every;
        else if (key == "press")
        {
            std::string press;
            row >> std::quoted(press);
            options.m_presses.push_back(std::move(press));
        }
        else if (key == "state")
        {
            std::string state;
            row >> std::quoted(state);
            options.m_state = state;
        }
        else if (key == "result")
        {
            std::uint64_t frames = 0, cycles = 0;
            std::string reason;
            row >> frames >> cycles >> std::quoted(reason);
            result.m_summary = "stopped " + std::to_string(frames) + " " +
                               std::to_string(cycles) + " " + reason;
        }
        else if (key == "frame")
        {
            std::string name, digest;
            row >> std::quoted(name) >> digest;
            result.m_frames.emplace_back(std::move(name), std::move(digest));
        }
        else return false;
        if (row.fail()) return false;
    }
    if (!options.m_frame_every) options.m_frame_every = std::max<std::uint64_t>(1, options.m_frames / 6);
    return options.m_frames != 0 && !result.m_summary.empty();
}

std::optional<s_regression_result> run_regression(const std::string& name,
                                                   const s_regression_options& options)
{
    const fs::path game = g_root / "games" / name;
    const auto elf = boot_elf(game);
    const fs::path generated = g_root / "generated" / name;
    const fs::path disc = game / "disc.iso";
    if (!elf || !fs::is_directory(generated) || !fs::is_regular_file(disc))
    {
        std::cerr << name << ": translated game or disc image is missing\n";
        return std::nullopt;
    }
    if (build_native(name, generated) != 0) return std::nullopt;
    const fs::path runner = native_build_directory(name) / ("ps2run" + executable_suffix());
    if (!fs::is_regular_file(runner))
    {
        std::cerr << name << ": native runner was not produced\n";
        return std::nullopt;
    }
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    c_temporary_directory temporary(g_root / "build" / "workbench" /
        ("regress-" + name + "-" + std::to_string(nonce)));
    const fs::path frame_directory = temporary.path() / "frames";
    fs::create_directories(frame_directory);
    const fs::path memory_card = temporary.path() / "card.ps2";
    if (!options.m_state.empty() && options.m_state_card)
    {
        fs::path snapshot_card = options.m_state;
        if (lowercase(snapshot_card.extension().string()) == ".gz") snapshot_card.replace_extension();
        if (lowercase(snapshot_card.extension().string()) == ".state") snapshot_card.replace_extension(".ps2");
        else snapshot_card += ".ps2";
        if (fs::is_regular_file(snapshot_card))
            fs::copy_file(snapshot_card, memory_card, fs::copy_options::overwrite_existing);
    }
    std::vector<std::string> arguments{runner.string(), elf->string(), "--disc", disc.string(),
        "--memcard", memory_card.string(), "--frames", std::to_string(options.m_frames),
        "--frame-every", std::to_string(options.m_frame_every ? options.m_frame_every :
                                         std::max<std::uint64_t>(1, options.m_frames / 6)),
        "--frames-dir", frame_directory.string()};
    if (fs::is_regular_file(game / "patches.txt"))
    {
        arguments.emplace_back("--patches");
        arguments.push_back((game / "patches.txt").string());
    }
    if (!options.m_state.empty())
    {
        arguments.emplace_back("--load-state");
        arguments.push_back(options.m_state.string());
    }
    for (const auto& press : options.m_presses)
    {
        arguments.emplace_back("--press");
        arguments.push_back(press);
    }
    const fs::path log = temporary.path() / "run.log";
    static_cast<void>(run_process_to_file(arguments, log));
    std::ifstream log_input(log);
    std::string summary;
    constexpr std::string_view prefix = "[ee] stopped after ";
    for (std::string line; std::getline(log_input, line);)
    {
        if (!line.starts_with(prefix)) continue;
        const std::size_t frames_end = line.find(" frames, ", prefix.size());
        const std::size_t cycles_end = line.find(" cycles: ", frames_end == std::string::npos ? 0 : frames_end + 9);
        if (frames_end == std::string::npos || cycles_end == std::string::npos) continue;
        summary = "stopped " + line.substr(prefix.size(), frames_end - prefix.size()) + " " +
                  line.substr(frames_end + 9, cycles_end - (frames_end + 9)) + " " +
                  line.substr(cycles_end + 9);
    }
    if (summary.empty())
    {
        print_log_tail(log, 5);
        std::cerr << name << ": run left no regression result\n";
        return std::nullopt;
    }
    s_regression_result result;
    result.m_summary = std::move(summary);
    std::vector<fs::path> frames;
    for (const auto& entry : fs::directory_iterator(frame_directory))
        if (entry.is_regular_file() && entry.path().extension() == ".ppm") frames.push_back(entry.path());
    std::sort(frames.begin(), frames.end());
    for (const auto& frame : frames)
        result.m_frames.emplace_back(frame.filename().string(), ps2ctl::sha256_file(frame));
    return result;
}

bool write_regression_record(const fs::path& path, const s_regression_options& options,
                             const s_regression_result& result)
{
    std::ofstream output(path, std::ios::trunc);
    if (!output) return false;
    output << "PS2CTL_REGRESSION 1\nframes " << options.m_frames << "\nframe_every "
           << (options.m_frame_every ? options.m_frame_every : std::max<std::uint64_t>(1, options.m_frames / 6)) << '\n';
    for (const auto& press : options.m_presses) output << "press " << std::quoted(press) << '\n';
    if (!options.m_state.empty()) output << "state " << std::quoted(options.m_state.string()) << '\n';
    std::istringstream summary(result.m_summary);
    std::string marker, reason;
    std::uint64_t frames = 0, cycles = 0;
    summary >> marker >> frames >> cycles;
    std::getline(summary >> std::ws, reason);
    output << "result " << frames << ' ' << cycles << ' ' << std::quoted(reason) << '\n';
    for (const auto& [name, digest] : result.m_frames)
        output << "frame " << std::quoted(name) << ' ' << digest << '\n';
    return static_cast<bool>(output);
}

int regression_command(int argc, char** argv)
{
    if (argc == 2 || (argc >= 3 && std::string_view(argv[2]) != "record"))
    {
        std::vector<std::string> games;
        if (argc >= 3) for (int i = 2; i < argc; ++i) games.emplace_back(argv[i]);
        else
        {
            const fs::path directory = g_root / "games";
            if (fs::is_directory(directory))
                for (const auto& game : fs::directory_iterator(directory))
                    if (game.is_directory() && fs::is_regular_file(game.path() / "regress.txt"))
                        games.push_back(game.path().filename().string());
            std::sort(games.begin(), games.end());
        }
        if (games.empty())
        {
            std::cerr << "No regression recordings found. Use: ps2ctl regress record <game>\n";
            return 2;
        }
        int failed = 0;
        for (const auto& name : games)
        {
            if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
            {
                std::cerr << "Invalid game name: " << name << '\n';
                failed = 1;
                continue;
            }
            s_regression_options options;
            s_regression_result expected;
            if (!read_regression_record(g_root / "games" / name / "regress.txt", options, expected))
            {
                std::cout << name << ": invalid or missing regression recording\n";
                failed = 1;
                continue;
            }
            const auto actual = run_regression(name, options);
            if (!actual) { failed = 1; continue; }
            if (actual->m_summary == expected.m_summary && actual->m_frames == expected.m_frames)
                std::cout << name << ": same\n";
            else
            {
                std::cout << name << ": differs\n  expected: " << expected.m_summary
                          << "\n  actual:   " << actual->m_summary << '\n';
                const std::size_t count = std::max(expected.m_frames.size(), actual->m_frames.size());
                for (std::size_t i = 0; i < count; ++i)
                {
                    if (i >= expected.m_frames.size()) std::cout << "  extra frame: " << actual->m_frames[i].first << '\n';
                    else if (i >= actual->m_frames.size()) std::cout << "  missing frame: " << expected.m_frames[i].first << '\n';
                    else if (expected.m_frames[i] != actual->m_frames[i])
                        std::cout << "  frame differs: " << expected.m_frames[i].first << '\n';
                }
                failed = 1;
            }
        }
        return failed;
    }
    if (argc < 4 || std::string_view(argv[2]) != "record")
    {
        std::cerr << "Usage: ps2ctl regress record <game> [--frames N] [--frame-every N] [--press F:BUTTON]... [--load-state FILE]\n"
                     "       ps2ctl regress [game...]\n";
        return 2;
    }
    const std::string name = argv[3];
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
    {
        std::cerr << "Invalid game name.\n";
        return 2;
    }
    s_regression_options options;
    for (int i = 4; i < argc; ++i)
    {
        const std::string_view option(argv[i]);
        if (option == "--frames" && i + 1 < argc) options.m_frames = std::strtoull(argv[++i], nullptr, 10);
        else if (option == "--frame-every" && i + 1 < argc) options.m_frame_every = std::strtoull(argv[++i], nullptr, 10);
        else if (option == "--press" && i + 1 < argc) options.m_presses.emplace_back(argv[++i]);
        else if (option == "--load-state" && i + 1 < argc) options.m_state = fs::absolute(unquote_path(argv[++i]));
        else
        {
            std::cerr << "Unknown or incomplete regression option: " << option << '\n';
            return 2;
        }
    }
    if (!options.m_frames)
    {
        std::cerr << "Regression frame count must be positive.\n";
        return 2;
    }
    if (!options.m_frame_every) options.m_frame_every = std::max<std::uint64_t>(1, options.m_frames / 6);
    if (options.m_presses.empty())
    {
        options.m_presses.emplace_back("300:start");
        for (std::uint64_t frame = 600; frame < options.m_frames; frame += 300)
            options.m_presses.push_back(std::to_string(frame) + ":cross");
    }
    const auto result = run_regression(name, options);
    if (!result) return 1;
    const fs::path record = g_root / "games" / name / "regress.txt";
    if (!write_regression_record(record, options, *result))
    {
        std::cerr << "Cannot write regression recording: " << record.string() << '\n';
        return 1;
    }
    std::cout << name << ": recorded " << result->m_summary.substr(8) << ", "
              << result->m_frames.size() << " frame hashes\n";
    return 0;
}

std::optional<fs::path> seven_zip()
{
    auto archiver = find_program("7z");
    if (!archiver) { archiver = find_program("7zz"); }
    if (!archiver) { archiver = find_program("7za"); }
    return archiver;
}

void backup_game(const std::string& id)
{
    const auto data = game_files::data_directory(g_root, id);
    const auto generated = g_root / "generated" / id;
    const auto backups = g_root / "backups";
    game_files::require_plain(backups);
    game_files::require_plain(generated.parent_path());
    game_files::require_plain(generated);
    game_files::check_tree(data);
    if (game_files::is_link(data / "disc.iso") && !fs::is_regular_file(data / "disc.iso"))
    {
        throw std::runtime_error("The disc image linked as disc.iso is missing: " + fs::read_symlink(data / "disc.iso").string());
    }
    std::vector<std::string> inputs{(fs::path("games") / id).string()};
    if (fs::exists(generated))
    {
        game_files::check_tree(generated);
        inputs.push_back((fs::path("generated") / id).string());
    }
    else
    {
        std::cout << "No generated folder found. Backing up game data only.\n";
    }

    const auto tool = seven_zip();
    if (!tool && (!find_program("zip") || !find_program("unzip")))
    {
        throw std::runtime_error("Install 7-Zip and add it to PATH to back up games.");
    }
    fs::create_directories(backups);
    const auto now = std::chrono::system_clock::now();
    const auto time = std::chrono::system_clock::to_time_t(now);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &time);
#else
    localtime_r(&time, &local);
#endif
    char stamp[32]{};
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &local);
    const auto base = id + "-" + stamp;
    auto filename = base + ".zip";
    for (unsigned i = 1; fs::exists(backups / filename); ++i)
    {
        filename = base + "-" + std::to_string(i) + ".zip";
    }
    const auto staging = backups / (filename + ".partial");
    if (!fs::create_directory(staging))
    {
        throw std::runtime_error("Backup already in progress or staging directory exists");
    }
    const auto archive = staging / filename;
    try
    {
        std::cout << "Backing up " << id << " to " << filename << '\n' << std::flush;
        std::vector<std::string> args = tool ?
            std::vector<std::string>{tool->string(), "a", "-tzip", "-mx=1", "-bsp1", "-spf2", "-sse", archive.string()} :
            std::vector<std::string>{"zip", "-1", "-r", archive.string()};
        args.insert(args.end(), inputs.begin(), inputs.end());
        if (run_process(args) != 0)
        {
            throw std::runtime_error("Could not create the backup");
        }
        std::cout << "Verifying backup...\n" << std::flush;
        const std::vector<std::string> verify = tool ?
            std::vector<std::string>{tool->string(), "t", archive.string()} :
            std::vector<std::string>{"unzip", "-tq", archive.string()};
        if (run_process(verify) != 0 || fs::exists(backups / filename))
        {
            throw std::runtime_error("Verification failed or destination already exists");
        }
        fs::rename(archive, backups / filename);
    }
    catch (...)
    {
        std::error_code ec;
        fs::remove(archive, ec);
        fs::remove(staging, ec);
        throw;
    }
    std::error_code ec;
    fs::remove(staging, ec);
    std::cout << "Backup saved: " << (backups / filename).string() << '\n';
}

void unpack(const fs::path& source, const fs::path& destination)
{
    // CMake unpacks both formats too, though not every compression method 7-Zip knows.
    const auto archiver = seven_zip();
    const int result = archiver ? run_process({archiver->string(), "x", "-y", "-bsp1", "-o" + destination.string(), source.string()}) :
        run_process({"cmake", "-E", "chdir", destination.string(), "cmake", "-E", "tar", "xf", source.string()});
    if (result != 0)
        throw std::runtime_error(archiver ? "could not extract the archive" :
            "could not extract the archive; installing 7-Zip (7z, 7zz or 7za on PATH) may help");
}

// Puts a backup back in the library, over a game with the same name only when asked to.
void restore_game(const std::string& file, bool replace)
{
    fs::path archive = unquote_path(file);
    // A name from the list is enough.
    if (!fs::exists(archive) && !archive.has_parent_path()) { archive = game_backup::folder_of(g_root) / archive; }
    if (!fs::is_regular_file(archive)) { throw std::runtime_error("There is no backup " + archive.string()); }
    archive = fs::absolute(archive);
    game_files::require_plain(game_backup::folder_of(g_root));
    if (!game_backup::clear_unfinished(g_root))
    {
        throw std::runtime_error("The last restore did not finish. Look in " + game_backup::work_folder(g_root).string());
    }
    // The name says which game it is, so that nobody waits for a long unpacking first.
    const auto expected = game_backup::named(archive).m_id;
    if (!replace && !expected.empty() && fs::exists(g_root / "games" / expected))
    {
        throw std::runtime_error(expected + " is already in the library. Add --replace to put the backup in its place.");
    }
    const auto unpacked = game_backup::work_folder(g_root) / "new";
    fs::create_directories(unpacked);
    try
    {
        std::cout << "Restoring " << archive.filename().string() << '\n' << std::flush;
        unpack(archive, unpacked);
        const auto id = game_backup::put_in_place(g_root, unpacked, replace);
        std::cout << "Restored " << id << '\n';
    }
    catch (...)
    {
        game_backup::clear_unfinished(g_root);
        throw;
    }
    game_backup::clear_unfinished(g_root);
}

fs::path program_directory()
{
#ifdef _WIN32
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return fs::path(path).parent_path();
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    if (_NSGetExecutablePath(path.data(), &size) != 0) return {};
    return fs::weakly_canonical(fs::path(path.c_str())).parent_path();
#else
    std::error_code ec;
    return fs::read_symlink("/proc/self/exe", ec).parent_path();
#endif
}

// The cl.exe a build folder was set up with only works with the variables of
// Visual Studio's developer prompt. Gives the script that sets them, if needed.
std::optional<fs::path> developer_prompt([[maybe_unused]] const fs::path& build, [[maybe_unused]] std::string& architecture)
{
#ifdef _WIN32
    if (const auto include = environment_value("INCLUDE"); include && !include->empty()) return std::nullopt;
    constexpr std::string_view setting = "CMAKE_CXX_COMPILER:";
    std::istringstream cache(cache_text(build));
    for (std::string line; std::getline(cache, line);)
    {
        if (!line.starts_with(setting)) continue;
        const fs::path compiler = trim(line.substr(line.find('=') + 1));
        if (lowercase(compiler.filename().string()) != "cl.exe") return std::nullopt;
        // <Visual Studio>/VC/Tools/MSVC/<version>/bin/Hostx64/x64/cl.exe
        architecture = compiler.parent_path().filename().string();
        fs::path root = compiler;
        for (int i = 0; i < 8; ++i) root = root.parent_path();
        const auto script = root / "Common7" / "Tools" / "VsDevCmd.bat";
        if (fs::is_regular_file(script)) return script;
        return std::nullopt;
    }
#endif
    return std::nullopt;
}

// Builds targets of a folder that may have been set up in the developer prompt.
int build_targets(const fs::path& build, const std::vector<std::string>& targets)
{
    std::string architecture;
    const auto prompt = developer_prompt(build, architecture);
    if (!prompt) return cmake_build(build, targets);
    const auto script = build / "prompt-build.cmd";
    std::ofstream(script, std::ios::trunc) << "@echo off\n"
                                              "call \"%~1\" -no_logo -arch=%~2 -host_arch=x64 || exit /b 1\n"
                                              "cmake --build \"%~3\" --target %~4 %~5\n";
    std::vector<std::string> line{script.string(), prompt->string(), architecture, build.string()};
    line.insert(line.end(), targets.begin(), targets.end());
    const int result = run_process(line);
    std::error_code ec;
    fs::remove(script, ec);
    return result;
}

// Unpacks a CHD with a program of its own, which is built the first time.
void unpack_chd(const fs::path& source, const fs::path& destination)
{
    const fs::path build = program_directory();
    if (!fs::is_regular_file(build / "CMakeCache.txt"))
        throw std::runtime_error("This ps2ctl is not in the folder it was built in, so it cannot read CHD images. Turn it into an ISO with chdman first.");
#ifdef _WIN32
    const fs::path program = build / "ps2chd.exe";
#else
    const fs::path program = build / "ps2chd";
#endif
    if (!fs::exists(program)) std::cout << "Building the CHD reader. This happens once and needs the internet.\n" << std::flush;
    if (build_targets(build, {"ps2chd"}) != 0) throw std::runtime_error("Could not build the CHD reader");
    std::cout << "Unpacking " << source.filename().string() << '\n' << std::flush;
    if (run_process({program.string(), source.string(), destination.string()}) != 0)
    {
        std::error_code ec;
        fs::remove(destination, ec);
        throw std::runtime_error("Could not unpack the CHD image");
    }
}

fs::path archived_disc_image(const fs::path& source, const fs::path& destination)
{
    unpack(source, destination);

    std::vector<fs::path> candidates;
    for (const auto& entry : fs::recursive_directory_iterator(destination))
    {
        if (entry.is_symlink() || !entry.is_regular_file()) continue;
        const std::string extension = lowercase(entry.path().extension().string());
        if (extension == ".iso" || extension == ".bin" || extension == ".img") candidates.push_back(entry.path());
    }
    const auto rank = [](const fs::path& path)
    {
        const std::string extension = lowercase(path.extension().string());
        return extension == ".iso" ? 0 : extension == ".bin" ? 1 : 2;
    };
    std::sort(candidates.begin(), candidates.end(), [&](const fs::path& left, const fs::path& right)
    {
        if (rank(left) != rank(right)) return rank(left) < rank(right);
        return fs::file_size(left) > fs::file_size(right);
    });
    if (candidates.empty()) throw std::runtime_error("archive contains no ISO, BIN, or IMG image");
    return candidates.front();
}

// One line that rewrites itself, like 7-Zip's.
void print_percent(int percent)
{
    std::cout << "\r  " << percent << '%' << (percent == 100 ? "\n" : "") << std::flush;
}

// Turns any supported source into an ISO. The image appears under its name only
// once it is complete, and an earlier one is replaced rather than written into:
// it can be a link to the user's own disc image.
void normalize_disc_source(const fs::path& source, const fs::path& iso, bool link)
{
    std::error_code ec;
    // Another name for the same data can be made anew without touching the data.
    if (!fs::is_symlink(iso) && fs::equivalent(source, iso, ec) && !(link && game_files::shares_data(iso)))
        throw std::runtime_error("the disc image and the ISO to write are the same file");
    fs::create_directories(iso.parent_path());
    fs::path partial = iso;
    partial += ".partial";
    fs::remove(partial);
    const std::string extension = lowercase(source.extension().string());
    if (extension == ".zip" || extension == ".7z")
    {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        const c_temporary_directory temporary(iso.parent_path() / (".disc-archive-" + std::to_string(nonce)));
        const fs::path contained = archived_disc_image(source, temporary.path());
        if (ps2ctl::is_plain_image(contained)) fs::rename(contained, partial);
        else ps2ctl::make_iso(contained, partial, print_percent);
    }
    else if (extension == ".chd") { unpack_chd(source, partial); }
    else if (link && extension != ".cue" && ps2ctl::is_plain_image(source))
    {
#ifdef _WIN32
        // Symbolic links need special rights there. A hard link does not, but stays on one drive.
        fs::create_hard_link(fs::canonical(source), partial, ec);
        if (!ec) std::cout << "Linked to the disc image, so it takes no extra space.\n" << std::flush;
        else
        {
            std::cout << "Copying the disc image, because its drive cannot be linked to from here.\n" << std::flush;
            ps2ctl::make_iso(source, partial, print_percent);
        }
#else
        fs::create_symlink(fs::canonical(source), partial);
#endif
    }
    else ps2ctl::make_iso(source, partial, print_percent);
    fs::remove(iso);
    fs::rename(partial, iso);
}

std::vector<std::uint8_t> read_file(const fs::path& path)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) throw std::runtime_error("cannot open file: " + path.string());
    const std::streamoff length = input.tellg();
    if (length < 0) throw std::runtime_error("cannot determine file size: " + path.string());
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length));
    input.seekg(0, std::ios::beg);
    if (!bytes.empty() && !input.read(reinterpret_cast<char*>(bytes.data()), length))
        throw std::runtime_error("cannot read file: " + path.string());
    return bytes;
}

std::uint32_t read_u32_le(const std::uint8_t* data)
{
    return static_cast<std::uint32_t>(data[0]) |
           (static_cast<std::uint32_t>(data[1]) << 8) |
           (static_cast<std::uint32_t>(data[2]) << 16) |
           (static_cast<std::uint32_t>(data[3]) << 24);
}

void write_module(const fs::path& directory, const std::string& name,
                  const std::vector<std::uint8_t>& bytes)
{
    fs::create_directories(directory);
    std::ofstream output(directory / (name + ".snr"), std::ios::binary | std::ios::trunc);
    if (!output || !output.write(reinterpret_cast<const char*>(bytes.data()),
                                 static_cast<std::streamsize>(bytes.size())))
        throw std::runtime_error("cannot write module " + name);
}

bool extract_modules(ps2ctl::c_disc_image& image, const std::vector<ps2ctl::s_disc_file>& files,
                     const fs::path& directory)
{
    std::error_code ec;
    fs::remove_all(directory, ec);
    fs::create_directories(directory);
    std::size_t count = 0;
    for (const ps2ctl::s_disc_file& file : files)
    {
        if (file.m_size < 8) continue;
        const auto header = image.read_range(file, 0, 8);
        const std::string magic(header.begin(), header.begin() + 4);
        std::string flattened = file.m_path;
        std::replace(flattened.begin(), flattened.end(), '/', '_');
        if (magic == "SNR2")
        {
            write_module(directory, flattened, image.read_range(file, 0, file.m_size));
            ++count;
        }
        else if (magic == "xff2")
        {
            const auto extension = flattened.find_last_of('.');
            if (extension != std::string::npos) flattened.resize(extension);
            write_module(directory, flattened, image.read_range(file, 0, file.m_size));
            ++count;
        }
        else if (magic == std::string("AFS\0", 4))
        {
            const std::uint32_t members = read_u32_le(header.data() + 4);
            if (members > (file.m_size - 8) / 8) continue;
            const auto table = image.read_range(file, 8, members * 8);
            for (std::uint32_t i = 0; i < members; ++i)
            {
                const std::uint32_t offset = read_u32_le(table.data() + i * 8);
                const std::uint32_t size = read_u32_le(table.data() + i * 8 + 4);
                if (size < 4 || offset > file.m_size || size > file.m_size - offset) continue;
                const auto signature = image.read_range(file, offset, 4);
                if (std::string(signature.begin(), signature.end()) != "SNR2") continue;
                const std::string name = flattened + "_" +
                    (i < 10000 ? std::string(4 - std::to_string(i).size(), '0') : std::string()) +
                    std::to_string(i);
                write_module(directory, name, image.read_range(file, offset, size));
                ++count;
            }
        }
    }
    if (count == 0)
    {
        fs::remove_all(directory, ec);
        return false;
    }
    std::cout << "Extracted " << count << " relocatable modules\n";
    return true;
}

// Says what an import that was cut short had not finished: "disc" while the
// game's files still come from the disc image, "translation" while the translated
// code may be a mix of old and new. The file is gone once both are complete.
fs::path import_marker(const fs::path& game) { return game / "import-pending"; }

std::string pending_import(const fs::path& game)
{
    std::ifstream input(import_marker(game));
    std::string stage;
    std::getline(input, stage);
    return stage;
}

void mark_import(const fs::path& game, const char* stage)
{
    std::ofstream output(import_marker(game), std::ios::trunc);
    output << stage << '\n';
    output.close();
    if (!output) throw std::runtime_error("cannot write " + import_marker(game).string());
}

int translate_game(const fs::path& elf, const fs::path& entries, const fs::path& generated,
                   const fs::path& modules, const std::vector<fs::path>& programs,
                   const fs::path& overlays = {}, const fs::path& templates = {})
{
    const fs::path recompiler = tool_build_directory() / ("eerecomp" + executable_suffix());
    std::vector<std::string> arguments{recompiler.string(), elf.string(), "--entries", entries.string()};
    if (fs::is_directory(modules))
    {
        arguments.emplace_back("--modules");
        arguments.push_back(modules.string());
    }
    if (fs::is_directory(overlays))
    {
        arguments.emplace_back("--overlays");
        arguments.push_back(overlays.string());
    }
    if (fs::is_directory(templates))
    {
        arguments.emplace_back("--templates");
        arguments.push_back(templates.string());
    }
    for (const fs::path& program : programs)
    {
        arguments.emplace_back("--program");
        arguments.push_back(program.string());
    }
    arguments.emplace_back("--out");
    arguments.push_back(generated.string());
    const fs::path game = entries.parent_path();
    std::cout << "Translating game code...\n" << std::flush;
    mark_import(game, "translation");
    // A game that is played meanwhile may find more, which then counts as new.
    const auto known = game_code::read_entries(entries);
    const int result = run_process(arguments);
    if (result != 0) return result;
    std::ofstream translated(game_code::translated_file(generated), std::ios::trunc);
    for (const auto& entry : known) translated << entry << '\n';
    translated.close();
    if (!translated) throw std::runtime_error("cannot write " + game_code::translated_file(generated).string());
    fs::remove(import_marker(game));
    return 0;
}

void copy_snapshot(const fs::path& source, const fs::path& destination)
{
    const std::string extension = lowercase(source.extension().string());
    if (extension != ".gz")
    {
        fs::copy_file(source, destination, fs::copy_options::overwrite_existing);
        return;
    }
#ifdef PS2CTL_HAS_ZLIB
    gzFile input = gzopen(source.string().c_str(), "rb");
    if (!input) throw std::runtime_error("cannot open compressed snapshot: " + source.string());
    std::ofstream output(destination, std::ios::binary | std::ios::trunc);
    if (!output)
    {
        gzclose(input);
        throw std::runtime_error("cannot create snapshot: " + destination.string());
    }
    std::array<char, 1u << 16> buffer{};
    int count = 0;
    while ((count = gzread(input, buffer.data(), static_cast<unsigned>(buffer.size()))) > 0)
    {
        output.write(buffer.data(), count);
        if (!output)
        {
            gzclose(input);
            throw std::runtime_error("cannot write decompressed snapshot");
        }
    }
    const int result = gzclose(input);
    if (count < 0 || result != Z_OK) throw std::runtime_error("snapshot decompression failed");
#else
    throw std::runtime_error("this build has no zlib support for .gz snapshots");
#endif
}

// Leaves <file>.gz beside a large file of the page for the server to send.
void compress_for_web(const fs::path& path)
{
#ifdef PS2CTL_HAS_ZLIB
    fs::path packed = path;
    packed += ".gz";
    std::error_code ec;
    const auto packed_time = fs::last_write_time(packed, ec);
    if (!ec && packed_time >= fs::last_write_time(path)) return;
    // Its age is all that is checked above, so an unfinished file must not have its name.
    fs::path unfinished = packed;
    unfinished += ".partial";
    std::ifstream input(path, std::ios::binary);
    gzFile output = gzopen(unfinished.string().c_str(), "wb9");
    bool good = input && output;
    std::vector<char> buffer(1u << 20);
    while (good && input)
    {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = static_cast<unsigned>(input.gcount());
        good = !count || gzwrite(output, buffer.data(), count) == static_cast<int>(count);
    }
    if (output && gzclose(output) != Z_OK) good = false;
    input.close();
    if (good)
    {
        fs::rename(unfinished, packed, ec);
        if (!ec) return;
    }
    fs::remove(unfinished, ec);
    fs::remove(packed, ec);
    std::cerr << "Could not compress " << path.string() << "; the page still works, uncompressed.\n";
#else
    static_cast<void>(path);
#endif
}

int build_browser(const std::string& name, const fs::path& elf, const fs::path& generated)
{
    const fs::path game = g_root / "games" / name;
    const auto backend = web_backend();
    if (!backend) return 2;
    if (!fs::is_regular_file(emsdk_toolchain()))
    {
        std::cerr << "Emscripten SDK not found. Run ps2ctl setup, or set EMSDK to its install directory.\n";
        return 2;
    }
    const auto manifest = vu1_manifest(game);
    if (translate_recorded_vu1(name, generated, manifest) != 0) return 1;
    // The path the page passes to the game as its own.
    const fs::path boot_file = game / "boot.txt";
    if (!text_file_has_data(boot_file))
    {
        try
        {
            std::ofstream(boot_file, std::ios::trunc) << boot_value_from_system_cnf(game / "disc" / "SYSTEM.CNF") << '\n';
        }
        catch (const std::exception& error)
        {
            std::cerr << "Cannot tell the game's boot path: " << error.what() << '\n';
            return 1;
        }
    }
    const fs::path patch_file = game / "patches.txt";
    const fs::path build = g_root / "build" / ("web-" + name);
    std::vector<std::string> options{
        "-DCMAKE_TOOLCHAIN_FILE=" + emsdk_toolchain().string(),
        "-DPS2_GENERATED=" + generated.string(),
        "-DPS2_WEB_ELF=" + elf.string(),
        "-DPS2_WEB_BOOT_FILE=" + boot_file.string(),
        "-DPS2_WEB_PATCHES=" + (fs::is_regular_file(patch_file) ? patch_file.string() : ""),
        "-DPS2_NATIVE_WGPU=OFF"};
    if (*backend == e_backend::sdl)
    {
        if (!ensure_sdl_package(true)) return 1;
        const auto sdl = configured_gpu_package("PS2_WEB_SDL3_DIR", "sdl3-web-dir.txt");
        options.emplace_back("-DPS2_SDL_GPU=ON");
        if (sdl) options.emplace_back("-DSDL3_DIR=" + sdl->string());
    }
    else options.emplace_back("-DPS2_SDL_GPU=OFF");
    {
        c_environment_scope scope(emsdk_environment(emsdk_directory()));
        if (cmake_configure(build, options) != 0) return 1;
        if (cmake_build(build, {"ps2web"}) != 0) return 1;
    }
    for (const char* file : {"ps2web.wasm", "ps2web.data", "ps2web.js"}) compress_for_web(build / file);
    fs::remove(game / "web-patch-pending");
    return 0;
}

bool verify_browser_tools()
{
    const auto emsdk = emsdk_directory();
    const auto toolchain = emsdk_toolchain();
    std::cout << "Checking browser tools in " << emsdk.string() << "\n" << std::flush;
    if (!fs::is_regular_file(toolchain))
    {
        std::cerr << "Missing Emscripten toolchain: " << toolchain.string() << '\n';
        return false;
    }
    // Exercise the same CMake, Ninja and SDK environment as a browser build.
    // A fresh directory prevents cached results from masking a broken SDK.
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const c_temporary_directory probe(g_root / "build" / "workbench" / ("check-web-" + std::to_string(nonce)));
    const auto build = probe.path() / "build";
    std::ofstream project(probe.path() / "CMakeLists.txt");
    project << "cmake_minimum_required(VERSION 3.20)\n"
               "project(browser_check LANGUAGES CXX)\n"
               "add_executable(browser_check main.cpp)\n"
               "set_target_properties(browser_check PROPERTIES SUFFIX \".js\")\n";
    project.close();
    std::ofstream source(probe.path() / "main.cpp");
    source << "int main() { return 0; }\n";
    source.close();
    if (!project || !source)
    {
        std::cerr << "Cannot write browser check in " << probe.path().string() << '\n';
        return false;
    }
    std::cout << "Compiling a WebAssembly test program...\n" << std::flush;
    c_environment_scope scope(emsdk_environment(emsdk));
    if (run_process({"cmake", "-S", probe.path().string(), "-B", build.string(), "-G", "Ninja",
                     "-DCMAKE_TOOLCHAIN_FILE=" + toolchain.string(), "-DCMAKE_BUILD_TYPE=Release"}) != 0 ||
        cmake_build(build, {"browser_check"}) != 0)
    {
        return false;
    }
    std::ifstream wasm(build / "browser_check.wasm", std::ios::binary);
    std::array<char, 4> magic{};
    wasm.read(magic.data(), 4);
    return wasm && std::string_view(magic.data(), 4) == std::string_view("\0asm", 4) &&
           fs::is_regular_file(build / "browser_check.js");
}

bool ensure_emsdk()
{
    const auto emsdk = emsdk_directory();
    if (fs::is_regular_file(emsdk_toolchain()))
    {
        std::cout << "Found existing Emscripten SDK at " << emsdk.string() << '\n' << std::flush;
        return true;
    }
    std::cout << "Installing Emscripten 6.0.11 in " << emsdk.string() << '\n' << std::flush;
    if (!find_program("git"))
    {
        std::cerr << "Git is needed to install Emscripten.\n";
        return false;
    }
#ifdef _WIN32
    const fs::path manager = emsdk / "emsdk.bat";
#else
    const fs::path manager = emsdk / "emsdk";
#endif
    if (!fs::exists(manager))
    {
        // Git refuses a folder with files in it, as a clone that was cut short would leave.
        fs::path unfinished = emsdk;
        unfinished += ".partial";
        std::error_code ec;
        fs::remove_all(unfinished, ec);
        fs::create_directories(emsdk.parent_path());
        if (run_process({"git", "clone", "--depth", "1", "https://github.com/emscripten-core/emsdk.git", unfinished.string()}) != 0)
            return false;
        fs::rename(unfinished, emsdk, ec);
        if (ec)
        {
            std::cerr << "Cannot create " << emsdk.string() << ": " << ec.message() << '\n';
            return false;
        }
    }
    return run_process({manager.string(), "install", "6.0.11"}) == 0 &&
           run_process({manager.string(), "activate", "6.0.11"}) == 0;
}

bool check_build_programs()
{
    if (find_program("cmake") && find_program("ninja")) return true;
    std::cerr << "Install CMake and Ninja first.\n";
    return false;
}

int setup_workbench(bool native_only, const std::optional<fs::path>& requested_llvm_root,
                    const std::optional<e_backend>& requested_backend = std::nullopt)
{
    std::cout << (native_only ? "Setting up native tools.\n" : "Setting up native and browser tools.\n") << std::flush;
    if (!check_build_programs()) return 1;
#ifdef _WIN32
    if (requested_llvm_root)
    {
        const fs::path root = fs::absolute(*requested_llvm_root);
        if (!fs::is_regular_file(root / "bin" / "clang-cl.exe"))
        {
            std::cerr << "LLVM root must contain bin\\clang-cl.exe: " << root.string() << '\n';
            return 1;
        }
        fs::create_directories(llvm_root_setting().parent_path());
        std::ofstream output(llvm_root_setting(), std::ios::trunc);
        output << root.string() << '\n';
        output.close();
        if (!output)
        {
            std::cerr << "Cannot save the LLVM root setting.\n";
            return 1;
        }
    }
#else
    static_cast<void>(requested_llvm_root);
#endif
    const auto backend = native_backend({}, {requested_backend, std::nullopt, false});
    const auto page = native_only ? std::optional(e_backend::wgpu) : web_backend();
    if (!backend || !page) return 2;
    if (!native_only && !ensure_emsdk()) return 1;
    std::cout << "Native GS backend: " << backend_name(*backend) << '\n' << std::flush;
    if (!ensure_native_backend(*backend)) return 1;
    if (*page == e_backend::sdl && !ensure_sdl_package(true)) return 1;
    std::cout << "Building native recompiler tools...\n" << std::flush;
    if (build_tools() != 0) { return 1; }
    std::cout << "Native tools ready.\n" << std::flush;
    if (!native_only)
    {
        try
        {
            if (!verify_browser_tools())
            {
                std::cerr << "Browser check failed. Check EMSDK and the compiler output above.\n";
                return 1;
            }
        }
        catch (const std::exception& ex)
        {
            std::cerr << "Browser check failed: " << ex.what() << '\n';
            return 1;
        }
        std::cout << "WebAssembly test passed. Native and browser tools ready.\n"
                     "To build and launch a game, select Library > game > Browser.\n";
    }
    return 0;
}

void print_port_usage()
{
    std::cerr << R"(Usage: ps2ctl port <name> <disc-image> [options]

Turns a PS2 disc image you own (ISO, raw BIN or IMG, CUE, CHD, ZIP or 7z) into a
browser build in build/web-<name> and a native one in build/native-<name>. It
reads the boot program named in SYSTEM.CNF, translates its machine code to C++,
runs it headless to find code the static pass missed (adding those entry points
and translating again), compiles the vector unit programs those runs recorded
and builds both. Names hold letters, digits, underscores and hyphens.

  --frames N          frames per exploring run (default 3600)
  --press F:BUTTON    input for the exploring runs, repeatable; the default
                      presses start at frame 300 and cross every 300 frames
  --rounds N          exploring runs at most, 1 to 64 (default 8)
  --state FILE        start the exploring runs from this machine snapshot (.gz
                      is fine) instead of from boot, with the memory card
                      <name>.ps2 beside it if there is one; --frames and
                      --press count on from the snapshot's frame
  --no-explore        translate and build without running the game
  --native-only       skip the browser build and the Emscripten SDK it needs
  --gs-backend NAME   native GS backend: sdl (SDL_GPU WebGPU), wgpu (legacy
                      wgpu-native) or software. Default: PS2_NATIVE_GS_BACKEND,
                      else sdl where its SDL can be built and wgpu elsewhere.
                      The page's is PS2_WEB_GS_BACKEND: sdl (default) or wgpu
  --quick             compile the native runner's game code with -O1: it builds
                      in about two thirds of the time and runs about a sixth
                      slower, for work on a port rather than for playing
  --pnach FILE        apply a PCSX2 patch file, repeatable; patches that land
                      in the executable are translated with it, the rest are
                      written into memory at boot or every frame
  --pnach-section S   also apply the patches under [S] in those files, the way
                      enabling them in PCSX2 does, repeatable; lines outside
                      any section always apply
)";
}

int port_game(int argc, char** argv, bool cached_only = false)
{
    if (argc < 4)
    {
        print_port_usage();
        return 2;
    }
    const std::string name = argv[2];
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
    {
        std::cerr << "Game name may contain only letters, digits, underscore and hyphen.\n";
        return 2;
    }
    const fs::path source = fs::absolute(unquote_path(argv[3]));
    bool native_only = false;
    bool explore = true;
    s_native_options native{std::nullopt, false, false};
    std::uint64_t frames = 3600;
    unsigned rounds = 8;
    std::vector<std::string> presses;
    std::optional<fs::path> snapshot;
    std::vector<fs::path> pnach_files;
    std::vector<std::string> pnach_sections;
    for (int i = 4; i < argc; ++i)
    {
        const std::string option = argv[i];
        if (option == "--native-only") native_only = true;
        else if (option == "--no-explore") explore = false;
        else if (option == "--quick") native.m_quick = true;
        else if (option == "--gs-backend" && i + 1 < argc)
        {
            native.m_backend = parse_backend(argv[++i]);
            if (!native.m_backend) return 2;
        }
        else if (option == "--frames" && i + 1 < argc) frames = std::strtoull(argv[++i], nullptr, 10);
        else if (option == "--rounds" && i + 1 < argc) rounds = static_cast<unsigned>(std::strtoul(argv[++i], nullptr, 10));
        else if (option == "--press" && i + 1 < argc) presses.emplace_back(argv[++i]);
        else if (option == "--state" && i + 1 < argc) snapshot = fs::absolute(unquote_path(argv[++i]));
        else if (option == "--pnach" && i + 1 < argc) pnach_files.emplace_back(fs::absolute(unquote_path(argv[++i])));
        else if (option == "--pnach-section" && i + 1 < argc) pnach_sections.emplace_back(argv[++i]);
        else
        {
            std::cerr << "Unsupported or incomplete port option: " << option << '\n';
            return 2;
        }
    }
    if (frames == 0 || rounds == 0 || rounds > 64)
    {
        std::cerr << "Exploration frames must be nonzero and rounds must be from 1 to 64.\n";
        return 2;
    }
    if (presses.empty())
    {
        presses.emplace_back("300:start");
        for (std::uint64_t at = 600; at < frames; at += 300)
            presses.push_back(std::to_string(at) + ":cross");
    }
    try
    {
        if (!fs::is_regular_file(source)) throw std::runtime_error("disc image does not exist: " + source.string());
        const std::string extension = lowercase(source.extension().string());
        if (extension != ".iso" && extension != ".bin" && extension != ".img" &&
            extension != ".cue" && extension != ".chd" && extension != ".zip" && extension != ".7z")
            throw std::runtime_error("use an ISO, raw BIN/IMG, CUE sheet, CHD, ZIP, or 7z archive");
        // Settle the toolchain first: a game takes minutes, a missing library should not cost them.
        if (!check_build_programs() || (!native_only && !web_backend())) return 1;
        const auto backend = native_backend(native_build_directory(name), native);
        if (!backend) return 1;
        native.m_backend = backend;
        std::cout << "Native GS backend: " << backend_name(*backend) << '\n' << std::flush;
        if (!native_only && !ensure_emsdk()) return 1;
        if (!ensure_native_backend(*backend)) return 1;
        const fs::path game = g_root / "games" / name;
        const fs::path disc_root = game / "disc";
        const fs::path generated = g_root / "generated" / name;
        const fs::path iso = game / "disc.iso";
        const fs::path entries = game / "entries.txt";
        const fs::path vu1 = game / "vu1";
        const fs::path overlays = game / "overlays";
        const fs::path templates = game / "templates";
        const fs::path windows_file = game / "windows.txt";
        const fs::path windows_extra = fs::is_regular_file(windows_file) ? windows_file : fs::path{};
        const fs::path pointer_file = game / "seed_pointers";
        fs::create_directories(disc_root);
        fs::create_directories(generated);
        const fs::path system_cnf_path = disc_root / "SYSTEM.CNF";
        const fs::path cached_source_path = game / "disc-source.txt";
        const std::string requested_source = source_fingerprint(source);
        std::error_code ec;
        const bool linked = fs::is_symlink(iso);
        const bool unfinished = pending_import(game) == "disc";
        // The game's own copy named as the source.
        const bool own_copy = source.lexically_normal() == iso.lexically_normal() || (!linked && !game_files::shares_data(iso) && fs::equivalent(source, iso, ec));
        std::string saved_source;
        {
            std::ifstream saved_source_file(cached_source_path);
            std::getline(saved_source_file, saved_source);
        }
        // SYSTEM.CNF is extracted once the image is complete. Games ported by
        // the former scripts have no boot.txt, so their files are extracted again.
        const bool reuse_iso = fs::is_regular_file(iso) && fs::is_regular_file(system_cnf_path) &&
            (cached_only || own_copy || saved_source == requested_source ||
             (saved_source.empty() && !unfinished && (!linked || fs::equivalent(source, iso, ec))));
        bool reuse_disc = false;
        std::string boot_guest;
        fs::path elf;
        if (reuse_iso && !unfinished && text_file_has_data(game / "boot.txt"))
        {
            try
            {
                boot_guest = boot_file_from_system_cnf(system_cnf_path);
                const fs::path core = game / "core.elf";
                elf = fs::is_regular_file(core) ? core : disc_root / fs::path(boot_guest).filename();
                reuse_disc = fs::is_regular_file(elf);
            }
            catch (const std::exception&)
            {
                reuse_disc = false;
            }
        }
        if (cached_only && !reuse_iso)
            throw std::runtime_error("incomplete cached import. Port the original disc before changing patches.");
        if (own_copy && !reuse_iso)
            throw std::runtime_error("incomplete import. Port the original disc image instead of " + iso.string());
        if (reuse_disc)
        {
            std::cout << "Reusing cached disc import from boot.txt...\n" << std::flush;
        }
        else if (reuse_iso)
        {
            std::cout << "Reusing the imported disc image...\n" << std::flush;
        }
        else
        {
            std::cout << "Importing disc image...\n" << std::flush;
            normalize_disc_source(source, iso, true);
        }
        if (!reuse_disc)
        {
            mark_import(game, "disc");
            std::ofstream(cached_source_path, std::ios::trunc) << (own_copy || cached_only ? saved_source : requested_source) << '\n';
        }
        std::cout << "Reading ISO filesystem...\n" << std::flush;
        ps2ctl::c_disc_image image(iso);
        std::cout << "Scanning disc files...\n" << std::flush;
        const std::vector<ps2ctl::s_disc_file> disc_files = image.files();
        std::cout << "Found " << disc_files.size() << " files on disc\n" << std::flush;
        if (!reuse_disc)
        {
            const auto system_cnf = image.find("SYSTEM.CNF");
            if (!system_cnf) throw std::runtime_error("disc image has no SYSTEM.CNF");
            std::cout << "Extracting boot files...\n" << std::flush;
            image.extract(*system_cnf, system_cnf_path);
            boot_guest = boot_file_from_system_cnf(system_cnf_path);
            const auto boot_record = image.find(boot_guest);
            if (!boot_record) throw std::runtime_error("BOOT2 program is missing from the disc image: " + boot_guest);
            const fs::path boot_elf_path = disc_root / fs::path(boot_guest).filename();
            image.extract(*boot_record, boot_elf_path);
            elf = boot_elf_path;
            // A core.elf in the game's folder stands in for the boot program: one
            // made earlier, or a program dumped from RAM with ps2ctl core dump.
            const fs::path core = game / "core.elf";
            if (!reuse_iso || !fs::is_regular_file(core))
            {
                for (const ps2ctl::s_disc_file& file : disc_files)
                {
                    const std::string filename = lowercase(fs::path(file.m_path).filename().string());
                    if (filename != "core.gt3" && filename != "core.gt4") continue;
                    const fs::path core_file = disc_root / fs::path(file.m_path).filename();
                    image.extract(file, core_file);
                    ps2ctl::convert_core_to_elf(core_file, core);
                    std::cout << "Using translated " << filename << '\n';
                    break;
                }
            }
            if (fs::is_regular_file(core)) elf = core;
        }
        std::cout << "Boots " << boot_guest << ", translating " << elf.lexically_relative(g_root).generic_string() << '\n';
        // PCSX2 names a game by its boot program, also where another one is translated.
        std::optional<std::uint32_t> boot_crc;
        if (const fs::path boot_program = disc_root / fs::path(boot_guest).filename(); fs::is_regular_file(boot_program))
        {
            boot_crc = ps2ctl::pnach_crc(boot_program);
            std::ostringstream crc;
            crc << std::hex << std::uppercase << std::setfill('0') << std::setw(8) << *boot_crc;
            std::cout << "PCSX2 patch files for it end in _" << crc.str() << ".pnach\n" << std::flush;
        }
        if (reuse_disc && !cached_only && pnach_files.empty() && fs::is_regular_file(game / "patch-source.pnach") &&
            fs::is_regular_file(game / "patch-selection.txt"))
        {
            pnach_files.push_back(game / "patch-source.pnach");
            std::ifstream selection(game / "patch-selection.txt");
            std::string aspect;
            std::getline(selection, aspect);
            for (std::string section; std::getline(selection, section);)
            {
                if (!section.empty()) pnach_sections.push_back(section);
            }
        }
        // Stage and validate the selection before replacing the active profile.
        const bool changing = !pnach_files.empty() || fs::exists(game / "patched") ||
                              fs::exists(game / "patches.txt") || cached_only;
        if (changing)
        {
            const c_temporary_directory staging(game / ".patch-work");
            const auto work = staging.path();
            if (!pnach_files.empty())
            {
                for (const auto& file : pnach_files)
                {
                    auto stem = file.stem().string();
                    const auto split = stem.find_last_of('_');
                    if (split != std::string::npos) stem.erase(0, split + 1);
                    if (boot_crc && stem.size() >= 8 && (stem.size() == 8 || stem[8] == '(' || stem[8] == ' ') &&
                        stem.find_first_not_of("0123456789abcdefABCDEF") >= 8 &&
                        std::stoul(stem.substr(0, 8), nullptr, 16) != *boot_crc)
                        throw std::runtime_error("PNACH filename CRC does not match the boot program");
                }
                const auto result = ps2ctl::apply_patches(elf, work / "patched" / elf.filename(),
                                                         work / "patches.txt", pnach_files, pnach_sections);
                std::ofstream settings(work / "patch-selection.txt");
                settings << result.m_aspect << '\n';
                for (const auto& section : pnach_sections) settings << section << '\n';
                settings.close();
                if (!settings) throw std::runtime_error("cannot save patch selection");
                if (pnach_files.size() == 1)
                {
                    fs::copy_file(pnach_files.front(), work / "patch-source.pnach");
                }
                else if (!(std::ofstream(work / "patch-source.pnach", std::ios::binary) << ps2ctl::merge_pnach(pnach_files)))
                {
                    throw std::runtime_error("cannot save the PNACH files");
                }
            }
            for (const auto* marker : {"patch-pending", "web-patch-pending"})
            {
                if (!std::ofstream(game / marker)) throw std::runtime_error("cannot mark pending patch rebuild");
            }
            fs::remove_all(game / "patched");
            fs::remove(game / "patches.txt");
            fs::remove(game / "patch-selection.txt");
            if (!reuse_disc && pnach_files.empty()) fs::remove(game / "patch-source.pnach");
            if (!pnach_files.empty())
            {
                fs::rename(work / "patched", game / "patched");
                fs::rename(work / "patches.txt", game / "patches.txt");
                fs::rename(work / "patch-selection.txt", game / "patch-selection.txt");
                fs::remove(game / "patch-source.pnach");
                fs::rename(work / "patch-source.pnach", game / "patch-source.pnach");
                elf = game / "patched" / elf.filename();
            }
        }
        if (!cached_only)
        {
            std::ofstream boot_output(game / "boot.txt", std::ios::trunc);
            boot_output << boot_value_from_system_cnf(system_cnf_path) << '\n';
            if (!boot_output) throw std::runtime_error("cannot write boot argument file");
            std::ofstream source_output(cached_source_path, std::ios::trunc);
            source_output << (own_copy ? saved_source : requested_source) << '\n';
            if (!source_output) throw std::runtime_error("cannot write disc source marker");
        }
        if (!fs::exists(entries)) std::ofstream(entries).close();

        const std::vector<std::uint8_t> elf_bytes = read_file(elf);
        std::string elf_text(elf_bytes.begin(), elf_bytes.end());
        const std::string elf_text_lower = lowercase(elf_text);
        const fs::path modules = game / "modules";
        if (elf_text.find("SNR2") != std::string::npos || elf_text.find("xff2") != std::string::npos)
        {
            bool has_cached_modules = false;
            if (reuse_disc && fs::is_directory(modules))
            {
                for (const auto& module : fs::directory_iterator(modules))
                    has_cached_modules |= module.is_regular_file();
            }
            if (!has_cached_modules)
            {
                mark_import(game, "disc");
                extract_modules(image, disc_files, modules);
            }
        }
        else
        {
            fs::remove_all(modules, ec);
        }
        std::vector<fs::path> programs;
        for (const ps2ctl::s_disc_file& file : disc_files)
        {
            const std::string filename = fs::path(file.m_path).filename().string();
            if (lowercase(fs::path(filename).extension().string()) != ".elf" ||
                lowercase(file.m_path) == lowercase(boot_guest)) continue;
            if (elf_text_lower.find(lowercase(filename)) == std::string::npos) continue;
            const fs::path program = disc_root / file.m_path;
            if (!reuse_disc || !fs::is_regular_file(program))
            {
                mark_import(game, "disc");
                image.extract(file, program);
            }
            programs.push_back(program);
            std::cout << "Found secondary executable " << file.m_path << '\n';
        }

        mark_import(game, "translation");
        std::cout << "Preparing " << name << " from " << source.filename().string() << '\n';
        std::cout << "Building recompiler tools...\n" << std::flush;
        if (build_tools() != 0) return 1;
        const bool has_windows = ps2ctl::code_windows_exist(elf, windows_extra);
        if (has_windows)
        {
            fs::create_directories(overlays);
            ps2ctl::capture_disc_overlays(elf, iso, overlays, windows_extra);
            ps2ctl::seed_overlay_functions(overlays, entries);
        }
        if (translate_game(elf, entries, generated, modules, programs, overlays, templates) != 0) return 1;
        std::cout << "Building native game...\n" << std::flush;
        if (build_native(name, generated, native) != 0) return 1;

        if (explore)
        {
            fs::create_directories(vu1);
            fs::create_directories(game / "shots");
            const fs::path runner = native_build_directory(name) / ("ps2run" + executable_suffix());
            const fs::path misses = game / "misses.txt";
            const fs::path memory_card = game / "explore.ps2";
            const fs::path start_state = game / "explore-start.state";
            fs::path snapshot_card;
            if (snapshot)
            {
                if (!fs::is_regular_file(*snapshot))
                    throw std::runtime_error("snapshot does not exist: " + snapshot->string());
                copy_snapshot(*snapshot, start_state);
                snapshot_card = *snapshot;
                if (lowercase(snapshot_card.extension().string()) == ".gz") snapshot_card.replace_extension();
                if (lowercase(snapshot_card.extension().string()) == ".state") snapshot_card.replace_extension(".ps2");
                else snapshot_card += ".ps2";
            }
            for (unsigned round = 0; round < rounds; ++round)
            {
                std::cout << "Running discovery round " << (round + 1) << '/' << rounds
                          << " for " << frames << " frames, log in games/" << name << "/explore.log...\n" << std::flush;
                fs::remove(misses, ec);
                fs::remove(memory_card, ec);
                fs::remove(game / "explore_ram.bin", ec);
                if (snapshot && fs::is_regular_file(snapshot_card))
                    fs::copy_file(snapshot_card, memory_card, fs::copy_options::overwrite_existing);
                const std::map<std::string, std::string> environment{
                    {"PS2_DUMP", (game / "explore_ram.bin").string()},
                    {"PS2_GPU_LOW_POWER", "1"}, {"PS2_VU_RECORD", vu1.string()}};
                std::vector<std::string> run{runner.string(), elf.string(), "--disc", iso.string(),
                    "--misses", misses.string(), "--memcard", memory_card.string(), "--frames",
                    std::to_string(frames), "--frames-dir", (game / "shots").string(),
                    "--frame-every", "300"};
                if (snapshot)
                {
                    run.emplace_back("--load-state");
                    run.push_back(start_state.string());
                }
                for (const std::string& press : presses)
                {
                    run.emplace_back("--press");
                    run.push_back(press);
                }
                const fs::path log = game / "explore.log";
                const int status = run_with_environment_to_file(run, environment, log);
                std::string reason;
                bool missing_code = false;
                {
                    std::ifstream lines(log);
                    constexpr std::string_view halted = "[ee] halted: ";
                    for (std::string line; std::getline(lines, line);)
                    {
                        if (reason.empty() && line.starts_with(halted)) reason = trim(line.substr(halted.size()));
                        missing_code |= line.find("missing code") != std::string::npos;
                    }
                }
                if (reason.empty() && status != 0)
                {
                    reason = "stopped with status " + std::to_string(status);
                    print_log_tail(log, 5);
                }
                if (has_windows && fs::is_regular_file(game / "explore_ram.bin"))
                {
                    // Only a run that met missing code is worth the code these translate.
                    if (missing_code && fs::is_regular_file(pointer_file))
                    {
                        const std::size_t seeded = ps2ctl::seed_pointer_entries(elf, game / "explore_ram.bin",
                            misses, windows_extra, pointer_file);
                        if (seeded) std::cout << "Seeded " << seeded << " code pointers from RAM\n";
                    }
                }
                std::size_t captured = 0;
                std::size_t seeded_overlays = 0;
                if (has_windows && fs::is_regular_file(game / "explore_ram.bin"))
                {
                    captured = ps2ctl::capture_code_windows(elf, game / "explore_ram.bin", overlays,
                                                            misses, windows_extra);
                    if (captured) seeded_overlays = ps2ctl::seed_overlay_functions(overlays, entries);
                }
                std::set<std::string> known;
                std::ifstream known_input(entries);
                for (std::string token; known_input >> token;) known.insert(game_code::normalized_entry(token).value_or(token));
                std::vector<std::string> added;
                std::ifstream miss_input(misses);
                for (std::string token; miss_input >> token;)
                {
                    const auto value = game_code::normalized_entry(token);
                    if (value && known.insert(*value).second) added.push_back(*value);
                }
                std::sort(added.begin(), added.end());
                std::cout << "Discovery round " << (round + 1) << ": " << (reason.empty() ? "ran to the end" : reason) << ", "
                          << added.size() << " new entry points, " << captured << " new code images, "
                          << seeded_overlays << " overlay function seeds\n" << std::flush;
                if (added.empty() && captured == 0)
                {
                    std::cout << "No new entry points; discovery is complete.\n";
                    break;
                }
                std::ofstream append(entries, std::ios::app);
                for (const std::string& token : added) append << token << '\n';
                append.close();
                if (translate_game(elf, entries, generated, modules, programs, overlays, templates) != 0) return 1;
                std::cout << "Building native game...\n" << std::flush;
                if (build_native(name, generated, native) != 0) return 1;
            }
            fs::remove(start_state, ec);
            if (build_native(name, generated, native) != 0) return 1;
        }
        if (!native_only)
        {
            std::cout << "Building browser game...\n" << std::flush;
            if (build_browser(name, elf, generated) != 0) return 1;
        }
        fs::remove(game / "patch-pending");
        std::cout << "Ready: ps2ctl run " << name << '\n';
        if (!native_only)
        {
            std::cout << "Browser build ready for " << name << '\n';
            std::cout << "Serve: ps2ctl serve " << name << '\n';
        }
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "Port failed: " << error.what() << '\n';
        return 1;
    }
}

// The folder this program is in
struct s_git_result
{
    int m_status;
    // Without the line break at the end
    std::string m_text;
};

s_git_result run_git(std::vector<std::string> arguments)
{
    arguments.insert(arguments.begin(), "git");
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const c_temporary_directory work(program_directory() / ("update-git-" + std::to_string(stamp)));
    const int status = run_process_to_file(arguments, work.path() / "output.txt");
    std::ifstream input(work.path() / "output.txt");
    std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    return {status, trim(std::move(text))};
}

int build_programs(const fs::path& build)
{
    std::vector<std::string> targets{"ps2ctl"};
    // It was set aside if there was one.
    if (!self_update::set_aside_before(build, self_update::k_programs[1]).empty()) targets.emplace_back("ps2launcher");
    return build_targets(build, targets);
}

// The launcher reads the first word of the first line and shows the rest.
int update_command(bool check_only)
{
    const auto problem = [](const std::string& text)
    {
        std::cerr << text << '\n';
        return 1;
    };
    const fs::path build = program_directory();
    if (!find_program("git")) return problem("Git is not installed or not on PATH. Updates are downloaded with it.");
    if (!fs::is_regular_file(build / "CMakeCache.txt")) return problem("This ps2ctl is not in the folder it was built in, so it cannot update itself.");
    // Nobody is there to answer.
    const c_environment_scope quiet({{"GIT_TERMINAL_PROMPT", "0"}, {"GCM_INTERACTIVE", "never"}, {"LC_ALL", "C"}});
    if (const auto top = run_git({"rev-parse", "--show-cdup"}); top.m_status != 0 || !top.m_text.empty())
        return problem("Git does not know this folder as a copy made with git clone, so there is nothing to update from.\n" + top.m_text);
    const auto branch = run_git({"symbolic-ref", "--short", "-q", "HEAD"});
    if (branch.m_status != 0) return problem("No branch is checked out. Updates need one: git switch main");
    const auto remote = run_git({"config", "branch." + branch.m_text + ".remote"});
    const auto merge = run_git({"config", "branch." + branch.m_text + ".merge"});
    const std::string switch_branch = "To get updates again, switch to the main one: git switch main";
    if (remote.m_status != 0 || merge.m_status != 0 || !merge.m_text.starts_with("refs/heads/"))
        return problem("The branch " + branch.m_text + " only exists here. " + switch_branch);
    const auto listed = run_git({"ls-remote", "--exit-code", remote.m_text, merge.m_text});
    if (listed.m_status == 2) return problem("The branch " + branch.m_text + " is no longer online. " + switch_branch);
    if (listed.m_status != 0) return problem("Could not check for updates.\n" + listed.m_text);
    const std::string online = "refs/remotes/" + remote.m_text + '/' + merge.m_text.substr(std::string_view("refs/heads/").size());
    const auto fetched = run_git({"fetch", "--quiet", remote.m_text, '+' + merge.m_text + ':' + online});
    if (fetched.m_status != 0) return problem("Could not download the update.\n" + fetched.m_text);

    const bool contained = run_git({"merge-base", "--is-ancestor", online, "HEAD"}).m_status == 0;
    const bool behind = !contained && run_git({"merge-base", "--is-ancestor", "HEAD", online}).m_status == 0;
    // The online branch was rewritten, and this version is one it had before.
    const bool replaced = !contained && !behind &&
        run_git({"merge-base", "--fork-point", online, "HEAD"}).m_text == run_git({"rev-parse", "HEAD"}).m_text;
    if (!contained && !behind && !replaced)
        return problem("The branch " + branch.m_text + " has commits of your own that are not online. Combine them with the update: git pull");
    const bool unfinished = !self_update::stage(build).empty();
    if (check_only)
    {
        if (contained && !unfinished)
        {
            std::cout << "Current version " << run_git({"rev-parse", "--short", "HEAD"}).m_text << '\n';
            return 0;
        }
        const auto count = run_git({"rev-list", "--count", "--no-merges", "HEAD.." + online}).m_text;
        if (contained) std::cout << "Update: the last one was not finished\n";
        else std::cout << "Update: " << count << (count == "1" ? " change\n" : " changes\n");
        const auto subjects = run_git({"log", "--no-merges", "--format=%s", "-n", "8", "HEAD.." + online}).m_text;
        if (!contained && !subjects.empty()) std::cout << subjects << '\n';
        return 0;
    }

    if (!contained)
    {
        const auto changed = run_git({"status", "--porcelain", "--untracked-files=no"});
        if (changed.m_status != 0 || !changed.m_text.empty())
            return problem("These files were changed here, and an update would overwrite them. Commit or undo the changes first:\n" + changed.m_text);
        std::cout << "Downloading the update...\n" << std::flush;
        if (!self_update::mark(build, "source")) return problem("Cannot write to " + build.string());
        const auto moved = run_git(replaced ? std::vector<std::string>{"reset", "--keep", online} :
                                              std::vector<std::string>{"merge", "--ff-only", "--quiet", online});
        if (moved.m_status != 0)
        {
            std::error_code ec;
            if (!unfinished) fs::remove(self_update::marker(build), ec);
            return problem("Could not apply the update.\n" + moved.m_text);
        }
    }
    std::cout << "Building the launcher...\n" << std::flush;
    if (!self_update::mark(build, "build") || !self_update::set_aside(build))
        return problem("Could not replace the running programs in " + build.string());
    if (build_programs(build) != 0)
    {
        self_update::restore(build);
        self_update::mark(build, "source");
        return problem("The new version could not be built, so the programs stay as they were. Run ps2ctl update to try again.");
    }
    std::error_code ec;
    fs::remove(self_update::marker(build), ec);
    std::cout << "Updated to " << run_git({"rev-parse", "--short", "HEAD"}).m_text << '\n';
    return 0;
}

// What somebody needs to know to help with a problem
int print_version(const std::string& game)
{
    const auto commit = run_git({"log", "-1", "--format=%h of %cs"});
    const auto changed = run_git({"status", "--porcelain", "--untracked-files=no"});
    std::cout << "Version: " << (commit.m_status == 0 ? commit.m_text : "unknown")
              << (changed.m_status == 0 && !changed.m_text.empty() ? ", with changes made here" : "") << '\n';
    fs::path build = tool_build_directory();
    if (!game.empty())
    {
        if (fs::is_directory(native_build_directory(game))) build = native_build_directory(game);
        std::ifstream receipt(native_build_directory(game) / "gs-backend.txt");
        std::string renderer;
        std::getline(receipt, renderer);
        std::cout << "Game: " << game << ", renderer " << (renderer.empty() ? "not chosen" : renderer) << '\n';
    }
    constexpr std::string_view setting = "CMAKE_CXX_COMPILER:";
    std::string compiler = "none yet";
    std::istringstream cache(cache_text(build));
    for (std::string line; std::getline(cache, line);)
    {
        if (!line.starts_with(setting)) continue;
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const c_temporary_directory work(program_directory() / ("version-" + std::to_string(stamp)));
        run_process_to_file({trim(line.substr(line.find('=') + 1)), "--version"}, work.path() / "output.txt");
        std::ifstream output(work.path() / "output.txt");
        if (!std::getline(output, compiler)) compiler = "does not start";
        break;
    }
    std::cout << "Compiler: " << trim(compiler) << '\n';
    return 0;
}

int list_games()
{
    const fs::path directory = g_root / "games";
    std::error_code ec;
    if (!fs::is_directory(directory, ec))
    {
        std::cout << "No games yet. Use: ps2ctl port <name> <disc-image>\n";
        return 0;
    }
    bool any = false;
    for (const auto& entry : fs::directory_iterator(directory, ec))
    {
        if (!entry.is_directory()) continue;
        any = true;
        const auto title = game_title::read(entry.path());
        std::cout << entry.path().filename().string() << (title.empty() ? "" : "  ") << title << '\n';
    }
    if (!any) std::cout << "No games yet. Use: ps2ctl port <name> <disc-image>\n";
    return 0;
}

int run_command(int argc, char** argv);
int main_impl(int argc, char** argv);

std::string prompt(const std::string& label)
{
    std::cout << label;
    std::string value;
    std::getline(std::cin, value);
    return trim(std::move(value));
}

int interactive_workbench()
{
    for (;;)
    {
        std::vector<std::string> games;
        const fs::path directory = g_root / "games";
        std::error_code ec;
        if (fs::is_directory(directory, ec))
        {
            for (const auto& entry : fs::directory_iterator(directory, ec))
            {
                if (entry.is_directory()) games.push_back(entry.path().filename().string());
            }
        }
        std::sort(games.begin(), games.end());

        std::cout << "\nPS2 Web Recomp\n"
                     "  1. Add or port a game\n";
        for (std::size_t i = 0; i < games.size(); ++i)
        {
            std::cout << "  " << (i + 2) << ". " << games[i] << "\n";
        }
        std::cout << "  0. Setup tools\n"
                     "  q. Quit\n";
        const std::string choice = prompt("Select: ");
        if (choice.empty() || choice == "q" || choice == "Q") return 0;
        if (choice == "0")
        {
            std::optional<fs::path> llvm_root;
#ifdef _WIN32
            const std::string input = prompt("LLVM SDK root for clang-cl (blank keeps the saved setting): ");
            if (!input.empty()) llvm_root = fs::path(unquote_path(input));
#endif
            if (setup_workbench(false, llvm_root) != 0) std::cerr << "Setup did not complete.\n";
            continue;
        }
        if (choice == "1")
        {
            const std::string name = prompt("Game name: ");
            const std::string image = prompt("Disc image path (ISO, BIN, IMG, CUE or CHD): ");
            if (name.empty() || image.empty()) continue;
            std::vector<std::string> arguments{"ps2ctl", "port", name, image};
            const std::string patch_file = prompt("PCSX2 PNACH file (optional, Enter to skip): ");
            if (!patch_file.empty())
            {
                arguments.emplace_back("--pnach");
                arguments.push_back(patch_file);
                const std::string patch_section = prompt("Enabled PNACH section (optional): ");
                if (!patch_section.empty())
                {
                    arguments.emplace_back("--pnach-section");
                    arguments.push_back(patch_section);
                }
            }
            std::vector<char*> raw;
            for (std::string& argument : arguments) raw.push_back(argument.data());
            raw.push_back(nullptr);
            if (port_game(static_cast<int>(arguments.size()), raw.data()) != 0)
                std::cerr << "Porting stopped. Correct the reported issue and try again.\n";
            continue;
        }

        char* end = nullptr;
        const unsigned long selected = std::strtoul(choice.c_str(), &end, 10);
        if (!end || *end || selected < 2 || selected >= games.size() + 2)
        {
            std::cerr << "Choose a listed game or action.\n";
            continue;
        }
        const std::string& name = games[static_cast<std::size_t>(selected - 2)];
        std::cout << "\n" << name << "\n"
                     "  1. Play in a native window\n"
                     "  2. Start the browser version\n"
                     "  3. Rebuild the browser version\n"
                     "  4. Rebuild the native version\n"
                     "  0. Back\n";
        const std::string action = prompt("Select: ");
        if (action == "0" || action.empty()) continue;
        if (action == "1")
        {
            std::vector<std::string> arguments{"ps2ctl", "run", name};
            std::vector<char*> raw;
            for (std::string& argument : arguments) raw.push_back(argument.data());
            raw.push_back(nullptr);
            const int result = run_command(static_cast<int>(arguments.size()), raw.data());
            if (result != 0) std::cerr << "Could not launch the native game.\n";
        }
        else if (action == "2")
        {
            std::vector<std::string> arguments{"ps2ctl", "serve", name};
            std::vector<char*> raw;
            for (std::string& argument : arguments) raw.push_back(argument.data());
            raw.push_back(nullptr);
            if (main_impl(static_cast<int>(arguments.size()), raw.data()) != 0)
                std::cerr << "Could not start the browser server.\n";
        }
        else if (action == "3" || action == "4")
        {
            const bool native = action == "4";
            const fs::path game = g_root / "games" / name;
            const auto elf = boot_elf(game);
            const fs::path generated = g_root / "generated" / name;
            if (!elf || !fs::is_directory(generated))
            {
                std::cerr << "This game has no translated code yet. Port it first.\n";
                continue;
            }
            const int result = native ? build_native(name, generated) :
                build_browser(name, *elf, generated);
            if (result != 0) std::cerr << "Build did not complete.\n";
        }
        else
        {
            std::cerr << "Choose one of the listed actions.\n";
        }
    }
}

int doctor()
{
    const struct s_requirement { const char* name; const char* label; } requirements[] =
    {
        {"cmake", "CMake"}, {"ninja", "Ninja"}
    };
    bool missing = false;
    for (const auto& requirement : requirements)
    {
        const bool found = find_program(requirement.name).has_value();
        std::cout << (found ? "[ok]   " : "[missing] ") << requirement.label << '\n';
        missing |= !found;
    }
#ifdef _WIN32
    const auto llvm_root = configured_llvm_root();
    const bool compiler_found = llvm_root && fs::is_regular_file(*llvm_root / "bin" / "clang-cl.exe");
#else
    const bool compiler_found = project_compiler().has_value();
#endif
    std::cout << (compiler_found ? "[ok]   " : "[missing] ") << "C++ compiler\n";
    missing |= !compiler_found;
    const auto backend = native_backend({}, {std::nullopt, std::nullopt, false});
    std::cout << (backend ? "[ok]   " : "[missing] ") << "Native GS backend: " << (backend ? backend_name(*backend) : "none") << '\n';
    missing |= !backend;
    if (backend == e_backend::sdl)
    {
        const bool has_sdl = managed_sdl(false) ? sdl_package_current(false) :
            has_sdl_package(configured_gpu_package("PS2_NATIVE_SDL3_DIR", ""));
        std::cout << (has_sdl ? "[ok]   " : "[missing] ") << "SDL3 native WebGPU package" << (has_sdl ? "" : " (run ps2ctl setup)") << '\n';
        missing |= !has_sdl;
    }
    const auto toolchain = emsdk_toolchain();
    if (web_backend() == e_backend::sdl)
    {
        const bool has_web_sdl = managed_sdl(true) ? fs::is_regular_file(toolchain) && sdl_package_current(true) :
            has_sdl_package(configured_gpu_package("PS2_WEB_SDL3_DIR", ""));
        std::cout << (has_web_sdl ? "[ok]   " : "[optional] ") << "SDL3 wasm WebGPU package\n";
    }
    const bool has_emsdk = fs::is_regular_file(toolchain);
    std::cout << (has_emsdk ? "[ok]   " : "[missing] ") << "Emscripten SDK";
    if (!has_emsdk) std::cout << " (run ps2ctl setup)";
    std::cout << '\n';
    return missing ? 1 : 0;
}

bool native_runner_windowed(const fs::path& build)
{
    return fs::is_regular_file(build / ("ps2run" + executable_suffix())) &&
           cache_text(build).find("PS2_SDL3_ENABLED:BOOL=ON") != std::string::npos;
}

bool import_unfinished(const fs::path& game)
{
    return !pending_import(game).empty() || fs::exists(game / "patch-pending");
}

// A disc that was not read to the end has to be named again.
bool import_needs_disc(const fs::path& game)
{
    return import_unfinished(game) && (pending_import(game) == "disc" || !fs::is_regular_file(game / "disc.iso") ||
        (fs::exists(game / "patches.txt") && !fs::is_regular_file(game / "patch-source.pnach")));
}

// Translates a game again from what its last import left, with the patches and
// the renderer it has.
int translate_again(const std::string& name)
{
    const fs::path game = g_root / "games" / name;
    const auto backend = native_backend(native_build_directory(name), {});
    if (!backend) return 2;
    std::vector<std::string> args{"ps2ctl", "port", name, (game / "disc.iso").string(), "--native-only", "--no-explore",
                                  "--gs-backend", std::string(backend_name(*backend))};
    std::vector<char*> raw;
    for (auto& arg : args) raw.push_back(arg.data());
    return port_game(static_cast<int>(raw.size()), raw.data());
}

// Playing or building a game whose import or patching was cut short completes
// that first.
int finish_import(const std::string& name)
{
    const fs::path game = g_root / "games" / name;
    if (!import_unfinished(game)) return 0;
    if (import_needs_disc(game))
    {
        const bool patched = fs::exists(game / "patches.txt");
        std::cerr << "The last import of " << name << " did not finish. Import its disc image again"
                  << (patched ? " with its patches" : "") << ", or run: ps2ctl port " << name << " <disc-image>\n";
        return 2;
    }
    std::cout << "The last import did not finish. Completing it first...\n" << std::flush;
    return translate_again(name);
}

// Adds the code that playing found to the translation.
int improve_game(const std::string& name)
{
    const fs::path game = g_root / "games" / name;
    const fs::path generated = g_root / "generated" / name;
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos ||
        !boot_elf(game) || !fs::is_directory(generated))
    {
        std::cerr << "Game profile or translated code is missing. Run: ps2ctl port " << name << " <disc-image>\n";
        return 2;
    }
    if (import_unfinished(game)) return finish_import(name);
    // Older versions kept no copy when the patches came from more than one file.
    if (!fs::is_regular_file(game / "disc.iso") ||
        (fs::exists(game / "patches.txt") && !fs::is_regular_file(game / "patch-source.pnach")))
    {
        std::cerr << "The disc image or patch file " << name << " was made from is missing. Run: ps2ctl port "
                  << name << " <disc-image>\n";
        return 2;
    }
    const auto found = game_code::untranslated(game, generated);
    if (const int result = translate_again(name); result != 0) return result;
    if (!found) std::cout << "Translated all the code found so far.\n";
    else if (*found) std::cout << "Translated " << *found << " new code location" << (*found == 1 ? "" : "s") << ".\n";
    else std::cout << "Playing has found no new code since the last time.\n";
    return 0;
}

// Removes what the last build of a game left, so that the next one compiles all
// of it again. Nothing goes before it is clear that there are tools to do so.
bool remove_build(const std::string& name, bool native, const s_native_options& choice)
{
    const fs::path build = native ? native_build_directory(name) : g_root / "build" / ("web-" + name);
    const auto backend = native ? native_backend(build, choice) : web_backend();
    if (!backend) return false;
    if (native)
    {
        // The compiler is only looked for where there is no build yet.
        std::vector<std::string> options;
        if (!ensure_native_backend(*backend) || !add_compiler(options, build / "none")) return false;
    }
    else if (!fs::is_regular_file(emsdk_toolchain()))
    {
        std::cerr << "Emscripten SDK not found. Run ps2ctl setup, or set EMSDK to its install directory.\n";
        return false;
    }
    else if (*backend == e_backend::sdl && !ensure_sdl_package(true)) return false;
    try
    {
        // Both refuse names and links that lead out of the build folder.
        game_files::data_directory(g_root, name);
        game_files::require_plain(build.parent_path());
        game_files::require_plain(build);
        std::cout << "Removing the last build of " << name << "...\n" << std::flush;
        fs::remove_all(build);
        if (native)
        {
            // The renderer stays the one chosen before.
            fs::create_directories(build);
            std::ofstream(build / "gs-backend.txt", std::ios::trunc) << backend_name(*backend) << '\n';
        }
        return true;
    }
    catch (const std::exception& error)
    {
        std::cerr << "Could not remove the last build. Close the game if it is running. " << error.what() << '\n';
        return false;
    }
}

bool native_runner_ready(const fs::path& build, e_backend backend)
{
    if (!native_runner_windowed(build)) return false;
    const std::string cache = cache_text(build);
    const auto set = [&](const char* option, bool on)
    {
        return cache.find(std::string(option) + ":BOOL=" + (on ? "ON" : "OFF")) != std::string::npos;
    };
#ifdef _WIN32
    if (backend == e_backend::sdl)
    {
        for (const char* dll : {"dxcompiler.dll", "dxil.dll", "d3dcompiler_47.dll"})
        {
            if (!fs::is_regular_file(build / dll)) return false;
        }
        if (managed_sdl(false))
        {
            std::error_code ec;
            const auto installed = fs::last_write_time(native_sdl_manifest(), ec);
            if (ec) return false;
            const auto linked = fs::last_write_time(build / "sdl-surface.manifest", ec);
            if (ec || linked < installed) return false;
        }
    }
#endif
    if (backend == e_backend::sdl && managed_sdl(false) && !sdl_package_current(false)) return false;
    return set("PS2_SDL_GPU", backend == e_backend::sdl) && set("PS2_NATIVE_WGPU", backend == e_backend::wgpu);
}

void keep_card(const std::string& name)
{
    const auto kept = card_files::keep(g_root / "games" / name, name);
    if (kept == card_files::e_kept::yes) std::cout << "Kept a copy of the memory card.\n" << std::flush;
    else if (kept == card_files::e_kept::failed) std::cerr << "Could not keep a copy of the memory card.\n";
}

int space_command(const std::vector<std::string>& args)
{
    try
    {
        if (args.size() == 2 && args[1] == "--remove-builds")
        {
            // Asks for the game first, so that a wrong name is not taken for one without builds.
            game_files::data_directory(g_root, args[0]);
            disk_space::remove_folders(game_files::build_folders(g_root, args[0]));
            std::cout << "Removed the builds of " << args[0] << ". The next play or build compiles it again.\n";
            return 0;
        }
        const bool remove = !args.empty() && args[0] == "--remove-leftovers";
        if (remove ? args.size() > 2 || (args.size() == 2 && args[1] != "--yes") : !args.empty())
        {
            std::cerr << "Usage: ps2ctl space\n"
                         "       ps2ctl space <name> --remove-builds       The next play compiles the game again\n"
                         "       ps2ctl space --remove-leftovers [--yes]   Builds and code of games that are gone\n";
            return 2;
        }
        const std::atomic<bool> stop = false;
        if (remove)
        {
            const auto found = disk_space::leftovers(g_root);
            if (found.empty())
            {
                std::cout << "There are no leftovers.\n";
                return 0;
            }
            for (const auto& folder : found) std::cout << folder << '\n';
            if (args.size() == 1)
            {
                std::cout << "Add --yes to remove these folders.\n";
                return 0;
            }
            std::vector<fs::path> folders;
            for (const auto& folder : found) folders.push_back(g_root / text_path(folder));
            disk_space::remove_folders(folders);
            std::cout << "Removed them.\n";
            return 0;
        }
        const auto report = disk_space::measure(g_root, stop);
        const auto line = [](const std::string& name, const std::string& data, const std::string& code, const std::string& builds)
        {
            std::cout << std::left << std::setw(30) << name << std::right << std::setw(12) << data << std::setw(12) << code << std::setw(12) << builds << '\n';
        };
        line("", "game files", "code", "builds");
        for (const auto& game : report.m_games)
            line(game.m_id, disk_space::bytes_text(game.m_data), disk_space::bytes_text(game.m_code), disk_space::bytes_text(game.m_builds));
        std::cout << "Tools for all games: " << disk_space::bytes_text(report.m_tools) << "\nBackups: " << disk_space::bytes_text(report.m_backups)
                  << "\nLeftovers: " << disk_space::bytes_text(report.m_leftover_bytes) << '\n';
        for (const auto& folder : report.m_leftovers) std::cout << "  " << folder << '\n';
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

int saves_command(int argc, char** argv)
{
    const std::string_view action = argc > 3 ? argv[3] : "list";
    if (argc < 3 || argc > 5 || (action == "list" ? argc > 4 : argc != 5 || (action != "restore" && action != "import" && action != "export")))
    {
        std::cerr << "Usage: ps2ctl saves <name> [list]\n"
                     "       ps2ctl saves <name> restore <copy>     Put a copy from the list back\n"
                     "       ps2ctl saves <name> import <card.ps2>  Use another card, such as one from the page or PCSX2\n"
                     "       ps2ctl saves <name> export <card.ps2>\n";
        return 2;
    }
    const std::string name = argv[2];
    try
    {
        const auto game = game_files::data_directory(g_root, name);
        if (action == "list")
        {
            std::cout << (card_files::problem(card_files::card(game, name)).empty() ? "Current card: " : "No card yet: ")
                      << card_files::card(game, name).string() << '\n';
            for (const auto& copy : card_files::copies(game)) std::cout << copy.m_stamp << "  " << card_files::stamp_text(copy.m_stamp) << '\n';
            return 0;
        }
        if (action == "export")
        {
            const auto target = fs::absolute(unquote_path(argv[4]));
            const auto problem = card_files::problem(card_files::card(game, name));
            if (!problem.empty()) throw std::runtime_error("The game has no saves yet.");
            if (fs::exists(target)) throw std::runtime_error("This file exists already: " + target.string());
            if (!card_files::copy_whole(card_files::card(game, name), target)) throw std::runtime_error("Could not write " + target.string());
            std::cout << "Exported the memory card.\n";
            return 0;
        }
        fs::path source;
        if (action == "import") source = fs::absolute(unquote_path(argv[4]));
        else
        {
            for (const auto& copy : card_files::copies(game))
                if (copy.m_stamp == argv[4]) source = copy.m_path;
            if (source.empty()) throw std::runtime_error("There is no such copy. See: ps2ctl saves " + name);
        }
        if (const auto problem = card_files::replace(game, name, source); !problem.empty()) throw std::runtime_error(problem);
        std::cout << "Replaced the memory card. The one before is in the list of copies.\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

int run_command(int argc, char** argv)
{
    if (argc < 3)
    {
        std::cerr << "Usage: ps2ctl run <name> [--no-build] [runtime-options]\n";
        return 2;
    }
    const std::string name = argv[2];
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
    {
        std::cerr << "Invalid game name.\n";
        return 2;
    }
    const fs::path game = g_root / "games" / name;
    const fs::path build = native_build_directory(name);
    const fs::path runner = build / ("ps2run" + executable_suffix());
    const auto elf = boot_elf(game);
    if (!elf)
    {
        std::cerr << "Missing game executable. Run: ps2ctl port " << name << " <disc-image> --native-only\n";
        return 2;
    }
    const bool no_build = argc > 3 && std::string_view(argv[3]) == "--no-build";
    if (no_build && fs::exists(game / "patch-pending"))
    {
        std::cerr << "Patch rebuild incomplete. Leave out --no-build to complete it.\n";
        return 2;
    }
    if (!no_build)
    {
        if (const int result = finish_import(name); result != 0) return result;
        const auto backend = native_backend(build, {});
        if (!backend) return 2;
        const bool ready = native_runner_ready(build, *backend);
        const auto generated = g_root / "generated" / name;
        const auto manifest = vu1_manifest(game);
        std::ifstream stamp(build / "vu1.manifest", std::ios::binary);
        const std::string linked((std::istreambuf_iterator<char>(stamp)), std::istreambuf_iterator<char>());
        stamp.close();
        if (!ready || manifest != linked)
        {
            if (!fs::is_directory(generated))
            {
                std::cerr << "Missing translated code. Run: ps2ctl port " << name << " <disc-image> --native-only\n";
                return 2;
            }
            std::cout << (ready ? "Updating native VU1 programs...\n" : "Building native game...\n") << std::flush;
            if (build_native(name, generated) != 0)
            {
                if (ready) std::cerr << "To use the previous build: ps2ctl run " << name << " --no-build\n";
                return 1;
            }
        }
        else if (cmake_build(build, {"ps2run"}) != 0)
        {
            std::cerr << "Native update failed. To use the previous build: ps2ctl run " << name << " --no-build\n";
            return 1;
        }
    }
    if (!native_runner_windowed(build))
    {
        if (fs::is_regular_file(runner))
            std::cerr << "This native build has no window: it found no SDL3. Install SDL 3.2 or newer with its development\n"
                         "files, or set SDL3_DIR, then run: ps2ctl build " << name << " --native\n";
        else std::cerr << "No native build available. Run: ps2ctl build " << name << " --native\n";
        return 2;
    }
    std::vector<std::string> arguments{runner.string(), elf->string(), "--disc",
                                       (game / "disc.iso").string(), "--memcard",
                                       (game / (name + ".ps2")).string()};
    arguments.emplace_back("--window");
    const fs::path patches = game / "patches.txt";
    if (fs::is_regular_file(patches))
    {
        arguments.emplace_back("--patches");
        arguments.push_back(patches.string());
        std::ifstream selection(game / "patch-selection.txt");
        std::string aspect;
        if (std::getline(selection, aspect) && !aspect.empty())
        {
            arguments.insert(arguments.end(), {"--aspect", aspect});
        }
    }
    auto extra = tail_arguments(argc, argv, no_build ? 4 : 3);
    arguments.insert(arguments.end(), extra.begin(), extra.end());
    // The launcher goes by this line: what follows is the game's, and no longer a build.
    std::cout << "Starting " << name << "...\n" << std::flush;
    // The copy before is for a session that did not get to the one after.
    keep_card(name);
    const int result = run_process(arguments);
    keep_card(name);
    return result;
}

// Shell patterns with *, ? and [sets], case insensitive like disc paths.
bool glob_match(std::string_view pattern, std::string_view value)
{
    const auto upper = [](char c) { return static_cast<char>(std::toupper(static_cast<unsigned char>(c))); };
    std::size_t p = 0;
    std::size_t v = 0;
    std::size_t star = std::string_view::npos;
    std::size_t retry = 0;
    // Matches one character and gives the length of the pattern piece, 0 for no match.
    const auto piece = [&](char c) -> std::size_t
    {
        if (p >= pattern.size()) return 0;
        const std::size_t close = pattern[p] == '[' ? pattern.find(']', p + (pattern.substr(p + 1).starts_with('!') ? 3 : 2)) :
            std::string_view::npos;
        if (close == std::string_view::npos) return pattern[p] == '?' || upper(pattern[p]) == c ? 1 : 0;
        const bool negate = pattern[p + 1] == '!';
        bool found = false;
        for (std::size_t i = p + (negate ? 2 : 1); i < close; ++i)
        {
            const char low = upper(pattern[i]);
            if (i + 2 < close && pattern[i + 1] == '-')
            {
                found |= low <= c && c <= upper(pattern[i + 2]);
                i += 2;
            }
            else found |= low == c;
        }
        return found != negate ? close + 1 - p : 0;
    };
    while (v < value.size())
    {
        if (p < pattern.size() && pattern[p] == '*')
        {
            star = p++;
            retry = v;
        }
        else if (const std::size_t length = piece(upper(value[v])))
        {
            p += length;
            ++v;
        }
        else if (star != std::string_view::npos)
        {
            p = star + 1;
            v = ++retry;
        }
        else return false;
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

int disc_command(int argc, char** argv)
{
    if (argc < 4)
    {
        std::cerr << "Usage: ps2ctl disc <info|list|extract|modules|iso> <image> [destination] [patterns...]\n";
        return 2;
    }
    const std::string action = argv[2];
    const fs::path source = fs::absolute(unquote_path(argv[3]));
    try
    {
        if (action == "iso")
        {
            if (argc != 5)
            {
                std::cerr << "Usage: ps2ctl disc iso <source.bin|source.cue|source.chd|source.zip|source.7z> <destination.iso>\n";
                return 2;
            }
            const fs::path destination = fs::absolute(unquote_path(argv[4]));
            normalize_disc_source(source, destination, false);
            return 0;
        }
        if (action != "info" && action != "list" && action != "extract" && action != "modules")
        {
            std::cerr << "Unknown disc action: " << action << '\n';
            return 2;
        }
        if ((action == "extract" || action == "modules") && argc < 5)
        {
            std::cerr << "Usage: ps2ctl disc " << action << " <image> <destination> [patterns...]\n";
            return 2;
        }
        ps2ctl::c_disc_image image(source);
        const auto files = image.files();
        if (action == "info")
        {
            const auto layers = image.layers();
            for (std::size_t i = 0; i < layers.size(); ++i)
                std::cout << "layer " << i << ": volume " << layers[i].m_volume << ", base sector "
                          << layers[i].m_base << ", " << layers[i].m_sectors << " sectors\n";
            const auto system = image.find("SYSTEM.CNF");
            if (system)
            {
                const auto bytes = image.read_range(*system, 0, system->m_size);
                std::cout.write(reinterpret_cast<const char*>(bytes.data()),
                                static_cast<std::streamsize>(bytes.size()));
                if (!bytes.empty() && bytes.back() != '\n') std::cout << '\n';
            }
            else std::cout << "SYSTEM.CNF not found\n";
            return 0;
        }
        if (action == "list")
        {
            for (const auto& file : files)
                std::cout << file.m_layer << ' ' << std::setw(10) << (file.m_offset / 2048) << ' '
                          << std::setw(12) << file.m_size << "  " << file.m_path << '\n';
            return 0;
        }
        const fs::path destination = fs::absolute(unquote_path(argv[4]));
        if (action == "modules")
        {
            extract_modules(image, files, destination);
            return 0;
        }
        std::vector<std::string> patterns;
        std::uint64_t limit = 64ull << 20;
        for (int i = 5; i < argc; ++i)
        {
            const std::string argument = argv[i];
            if (argument == "--limit" && i + 1 < argc)
            {
                char* end = nullptr;
                const unsigned long long mib = std::strtoull(argv[++i], &end, 10);
                if (!end || *end)
                {
                    std::cerr << "--limit must be an integer number of MiB.\n";
                    return 2;
                }
                limit = mib << 20;
            }
            else patterns.push_back(argument);
        }
        std::size_t extracted = 0;
        for (const auto& file : files)
        {
            if (!patterns.empty() && std::none_of(patterns.begin(), patterns.end(), [&](const std::string& pattern)
                { return glob_match(pattern, file.m_path); })) continue;
            if (patterns.empty() && limit && file.m_size > limit)
            {
                std::cout << "left in the image: " << file.m_path << " (" << (file.m_size >> 20) << " MiB)\n";
                continue;
            }
            const fs::path relative = fs::path(file.m_path).lexically_normal();
            if (relative.empty() || relative.is_absolute() || *relative.begin() == "..")
                throw std::runtime_error("unsafe path on disc: " + file.m_path);
            image.extract(file, destination / relative);
            ++extracted;
        }
        std::cout << extracted << " files extracted to " << destination.string() << '\n';
        return 0;
    }
    catch (const std::exception& exception)
    {
        std::cerr << "Disc operation failed: " << exception.what() << '\n';
        return 1;
    }
}

int core_command(int argc, char** argv)
{
    if (argc == 5 && std::string_view(argv[2]) == "convert")
    {
        try
        {
            ps2ctl::convert_core_to_elf(fs::absolute(unquote_path(argv[3])),
                                        fs::absolute(unquote_path(argv[4])));
            return 0;
        }
        catch (const std::exception& exception)
        {
            std::cerr << "CORE conversion failed: " << exception.what() << '\n';
            return 1;
        }
    }
    if (argc == 8 && std::string_view(argv[2]) == "dump")
    {
        auto parse_address = [](const char* value, std::uint32_t& result)
        {
            char* end = nullptr;
            const unsigned long parsed = std::strtoul(value, &end, 16);
            if (!end || *end || end == value || parsed > 0xfffffffful) return false;
            result = static_cast<std::uint32_t>(parsed);
            return true;
        };
        std::uint32_t start = 0, end = 0, entry = 0;
        if (!parse_address(argv[4], start) || !parse_address(argv[5], end) ||
            !parse_address(argv[6], entry))
        {
            std::cerr << "Dump addresses must be hexadecimal values.\n";
            return 2;
        }
        try
        {
            ps2ctl::convert_dump_to_elf(fs::absolute(unquote_path(argv[3])), start, end, entry,
                                        fs::absolute(unquote_path(argv[7])));
            std::cout << "0x" << std::hex << std::setfill('0') << std::setw(8) << start << "-0x"
                      << std::setw(8) << end << " entry 0x" << std::setw(8) << entry << " -> "
                      << argv[7] << '\n';
            return 0;
        }
        catch (const std::exception& exception)
        {
            std::cerr << "RAM dump conversion failed: " << exception.what() << '\n';
            return 1;
        }
    }
    if (std::string_view(argv[2]) != "convert")
    {
        std::cerr << "Usage: ps2ctl core convert <CORE.GT3|CORE.GT4> <output.elf>\n"
                     "       ps2ctl core dump <ram.bin> <start> <end> <entry> <output.elf>\n";
        return 2;
    }
    std::cerr << "Usage: ps2ctl core convert <CORE.GT3|CORE.GT4> <output.elf>\n";
    return 2;
}

int windows_command(int argc, char** argv)
{
    if (argc < 4)
    {
        std::cerr << "Usage: ps2ctl windows list <elf> [--extra FILE]\n"
                     "       ps2ctl windows capture <elf> <ram-dump> <output-dir> [misses] [--extra FILE]\n"
                     "       ps2ctl windows disc <elf> <disc-image> <output-dir> [--extra FILE]\n"
                     "       ps2ctl windows seed <overlay-dir> <entries-file>\n"
                     "       ps2ctl windows pointers <elf> <ram-dump> <misses-file> [windows.txt] [seed_pointers] [--dry]\n"
                     "       ps2ctl windows split <old-dir> <windows.txt> <entries> <new-dir> [ram-dump]\n";
        return 2;
    }
    const std::string_view action(argv[2]);
    std::vector<std::string> positional;
    fs::path extra;
    bool dry_run = false;
    for (int i = 3; i < argc; ++i)
    {
        if (std::string_view(argv[i]) == "--extra" && i + 1 < argc)
        {
            extra = fs::absolute(unquote_path(argv[++i]));
        }
        else if (std::string_view(argv[i]) == "--dry") dry_run = true;
        else positional.emplace_back(argv[i]);
    }
    try
    {
        if (action == "list" && positional.size() == 1)
        {
            ps2ctl::list_code_windows(fs::absolute(unquote_path(positional[0])), extra);
            return 0;
        }
        if (action == "capture" && (positional.size() == 3 || positional.size() == 4))
        {
            ps2ctl::capture_code_windows(fs::absolute(unquote_path(positional[0])),
                fs::absolute(unquote_path(positional[1])), fs::absolute(unquote_path(positional[2])),
                positional.size() == 4 ? fs::absolute(unquote_path(positional[3])) : fs::path{}, extra);
            return 0;
        }
        if (action == "disc" && positional.size() == 3)
        {
            ps2ctl::capture_disc_overlays(fs::absolute(unquote_path(positional[0])),
                fs::absolute(unquote_path(positional[1])), fs::absolute(unquote_path(positional[2])), extra);
            return 0;
        }
        if (action == "seed" && positional.size() == 2)
        {
            const std::size_t count = ps2ctl::seed_overlay_functions(
                fs::absolute(unquote_path(positional[0])), fs::absolute(unquote_path(positional[1])));
            std::cout << count << " new overlay function entries\n";
            return 0;
        }
        if (action == "pointers" && positional.size() >= 3 && positional.size() <= 5)
        {
            const std::size_t count = ps2ctl::seed_pointer_entries(
                fs::absolute(unquote_path(positional[0])), fs::absolute(unquote_path(positional[1])),
                fs::absolute(unquote_path(positional[2])),
                positional.size() >= 4 ? fs::absolute(unquote_path(positional[3])) : fs::path{},
                positional.size() >= 5 ? fs::absolute(unquote_path(positional[4])) : fs::path{}, dry_run);
            std::cout << count << " code pointers found\n";
            return 0;
        }
        if (action == "split" && (positional.size() == 4 || positional.size() == 5))
        {
            ps2ctl::split_code_windows(fs::absolute(unquote_path(positional[0])),
                fs::absolute(unquote_path(positional[1])), fs::absolute(unquote_path(positional[2])),
                fs::absolute(unquote_path(positional[3])),
                positional.size() == 5 ? fs::absolute(unquote_path(positional[4])) : fs::path{});
            return 0;
        }
        std::cerr << "Invalid windows command arguments. Run 'ps2ctl help' for usage.\n";
        return 2;
    }
    catch (const std::exception& exception)
    {
        std::cerr << "Code window operation failed: " << exception.what() << '\n';
        return 1;
    }
}

int gpu_report_command(int argc, char** argv)
{
    if ((argc != 4 && argc != 5) || std::string_view(argv[2]) != "gpu")
    {
        std::cerr << "Usage: ps2ctl report gpu <profile-file> [rows]\n";
        return 2;
    }
    std::size_t rows = 15;
    if (argc == 5)
    {
        char* end = nullptr;
        const unsigned long parsed = std::strtoul(argv[4], &end, 10);
        if (!end || *end || parsed == 0 || parsed > 10000)
        {
            std::cerr << "Rows must be an integer from 1 to 10000.\n";
            return 2;
        }
        rows = static_cast<std::size_t>(parsed);
    }
    struct s_batch
    {
        std::uint64_t m_ns = 0;
        std::uint64_t m_count = 0;
        std::uint64_t m_primitives = 0;
        std::uint64_t m_tiles = 0;
    };
    using t_key = std::array<std::string, 7>;
    std::ifstream input(fs::absolute(unquote_path(argv[3])));
    if (!input)
    {
        std::cerr << "Cannot open GPU profile: " << argv[3] << '\n';
        return 1;
    }
    std::set<std::string> frames;
    std::map<std::string, std::uint64_t> pipelines;
    std::map<t_key, s_batch> batches;
    std::uint64_t total_ns = 0;
    for (std::string line; std::getline(input, line);)
    {
        std::istringstream parser(line);
        std::vector<std::string> fields;
        for (std::string value; parser >> value;) fields.push_back(std::move(value));
        if (fields.size() < 4) continue;
        auto parse = [&](std::size_t at, std::uint64_t& value)
        {
            if (at >= fields.size()) return false;
            char* end = nullptr;
            value = std::strtoull(fields[at].c_str(), &end, 10);
            return end && *end == '\0';
        };
        std::uint64_t ns = 0;
        if (!parse(3, ns)) continue;
        frames.insert(fields[0]);
        pipelines[fields[2]] += ns;
        total_ns += ns;
        if (fields.size() < 14) continue;
        std::uint64_t primitives = 0, tiles = 0, kind = 0, formats = 0, flags = 0, textured = 0;
        if (!parse(6, primitives) || !parse(7, tiles) || !parse(10, kind) ||
            !parse(11, formats) || !parse(12, flags) || !parse(13, textured)) continue;
        const std::string size = primitives > 1000 ? "over 1000" : primitives > 16 ? "over 16" : "up to 16";
        static constexpr std::array<std::string_view, 4> kinds{"triangle", "sprite", "line", "point"};
        const std::string kind_name = kind < kinds.size() ? std::string(kinds[kind]) : "?";
        auto hex_byte = [](std::uint64_t value)
        {
            std::ostringstream text;
            text << std::hex << std::setfill('0') << std::setw(2) << (value & 0xff);
            return text.str();
        };
        const t_key key{fields[2], size, kind_name, "frame " + hex_byte(formats),
            textured ? "texture " + hex_byte(formats >> 8) : "untextured",
            (flags & 512) ? "z " + hex_byte(formats >> 16) : "no z test",
            (flags & 8) ? "blend" : ""};
        s_batch& batch = batches[key];
        batch.m_ns += ns;
        ++batch.m_count;
        batch.m_primitives += primitives;
        batch.m_tiles += tiles;
    }
    if (frames.empty())
    {
        std::cerr << "No GPU profile samples.\n";
        return 1;
    }
    const double frame_count = static_cast<double>(frames.size());
    std::cout << frames.size() << " frames, " << std::fixed << std::setprecision(2)
              << static_cast<double>(total_ns) / frame_count / 1e6 << " ms of GPU time per frame\n";
    std::vector<std::pair<std::string, std::uint64_t>> sorted_pipelines(pipelines.begin(), pipelines.end());
    std::sort(sorted_pipelines.begin(), sorted_pipelines.end(), [](const auto& left, const auto& right)
        { return left.second > right.second; });
    for (const auto& [name, ns] : sorted_pipelines)
        std::cout << "  " << std::left << std::setw(12) << name << std::right << std::setw(6)
                  << std::setprecision(2) << static_cast<double>(ns) / frame_count / 1e6 << " ms\n";
    std::cout << "batches per frame by kind: ms, batches, primitives, tiles\n";
    std::vector<std::pair<t_key, s_batch>> sorted_batches(batches.begin(), batches.end());
    std::sort(sorted_batches.begin(), sorted_batches.end(), [](const auto& left, const auto& right)
        { return left.second.m_ns > right.second.m_ns; });
    for (std::size_t i = 0; i < std::min(rows, sorted_batches.size()); ++i)
    {
        const auto& [key, batch] = sorted_batches[i];
        std::cout << "  " << std::fixed << std::setprecision(2)
                  << std::setw(6) << static_cast<double>(batch.m_ns) / frame_count / 1e6 << ' '
                  << std::setprecision(1) << std::setw(6) << static_cast<double>(batch.m_count) / frame_count << ' '
                  << std::setprecision(0)
                  << std::setw(8) << static_cast<double>(batch.m_primitives) / frame_count << ' '
                  << std::setw(8) << static_cast<double>(batch.m_tiles) / frame_count << "  ";
        bool first = true;
        for (const auto& field : key)
        {
            if (field.empty()) continue;
            if (!first) std::cout << ", ";
            std::cout << field;
            first = false;
        }
        std::cout << '\n';
    }
    return 0;
}

int cpu_report_command(int argc, char** argv)
{
    if ((argc != 5 && argc != 6) || std::string_view(argv[2]) != "cpu")
    {
        std::cerr << "Usage: ps2ctl report cpu <ps2run> <profile-file> [rows]\n";
        return 2;
    }
    std::size_t rows = 20;
    if (argc == 6)
    {
        char* end = nullptr;
        const unsigned long parsed = std::strtoul(argv[5], &end, 10);
        if (!end || *end || parsed == 0 || parsed > 10000)
        {
            std::cerr << "Rows must be an integer from 1 to 10000.\n";
            return 2;
        }
        rows = static_cast<std::size_t>(parsed);
    }
    const fs::path binary = fs::absolute(unquote_path(argv[3]));
    std::string command = "nm -C ";
#ifdef _WIN32
    command += "\"" + binary.string() + "\"";
    FILE* pipe = _popen(command.c_str(), "r");
#else
    command += "'";
    for (const char c : binary.string()) command += c == '\'' ? "'\\''" : std::string(1, c);
    command += "'";
    FILE* pipe = popen(command.c_str(), "r");
#endif
    if (!pipe)
    {
        std::cerr << "Could not start nm to read runner symbols.\n";
        return 1;
    }
    std::vector<std::pair<std::uint64_t, std::string>> symbols;
    std::array<char, 8192> buffer{};
    while (std::fgets(buffer.data(), static_cast<int>(buffer.size()), pipe))
    {
        std::istringstream line(buffer.data());
        std::string address, type, name;
        if (!(line >> address >> type) || type.size() != 1 || std::string_view("tTwW").find(type[0]) == std::string_view::npos)
            continue;
        std::getline(line >> std::ws, name);
        if (name.empty()) continue;
        try { symbols.emplace_back(std::stoull(address, nullptr, 16), std::move(name)); }
        catch (...) { }
    }
#ifdef _WIN32
    const int nm_status = _pclose(pipe);
#else
    const int nm_status = pclose(pipe);
#endif
    if (nm_status != 0 || symbols.empty())
    {
        std::cerr << "Could not read symbols from " << binary.string() << ". Ensure nm is installed.\n";
        return 1;
    }
    std::sort(symbols.begin(), symbols.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::ifstream input(fs::absolute(unquote_path(argv[4])));
    if (!input)
    {
        std::cerr << "Cannot open CPU profile: " << argv[4] << '\n';
        return 1;
    }
    std::map<std::string, std::uint64_t> functions;
    std::map<std::string, std::uint64_t> groups;
    std::uint64_t total = 0;
    for (std::string line; std::getline(input, line);)
    {
        if (line.empty() || line.front() == '#' || line.front() == '^') continue;
        std::istringstream fields(line);
        std::string first, second, library;
        if (!(fields >> first >> second)) continue;
        if (first == "@")
        {
            try
            {
                const std::uint64_t hits = std::stoull(second);
                groups["outside the binary"] += hits;
                total += hits;
            }
            catch (...) { }
            continue;
        }
        std::uint64_t address = 0, hits = 0;
        try
        {
            address = std::stoull(first, nullptr, 16);
            hits = std::stoull(second);
        }
        catch (...) { continue; }
        const auto upper = std::upper_bound(symbols.begin(), symbols.end(), address,
            [](std::uint64_t value, const auto& symbol) { return value < symbol.first; });
        std::string name = upper == symbols.begin() ? "?" : std::prev(upper)->second;
        const std::size_t arguments = name.find('(');
        if (arguments != std::string::npos) name.resize(arguments);
        std::string group = "runtime: other";
        if (name.starts_with("gen::m_"))
        {
            const std::size_t begin = 7;
            const std::size_t end = name.find("_unit_", begin);
            if (end != std::string::npos) group = "game code: module " + name.substr(begin, end - begin);
            else group = "game code: main program";
        }
        else if (name.starts_with("gen::")) group = "game code: main program";
        else if (name.starts_with("ps2::vu") || name.find("vu1_") != std::string::npos) group = "runtime: VU";
        else if (name.starts_with("ps2::gs") || name.starts_with("ps2::gif")) group = "runtime: GS";
        else if (name.starts_with("ps2::iop")) group = "runtime: IOP";
        functions[name] += hits;
        groups[group] += hits;
        total += hits;
    }
    if (!total)
    {
        std::cout << "no samples\n";
        return 1;
    }
    const auto sorted = [](const auto& source)
    {
        std::vector<std::pair<std::string, std::uint64_t>> result(source.begin(), source.end());
        std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        return result;
    };
    std::cout << total << " samples\n";
    for (const auto& [name, hits] : sorted(groups))
        std::cout << std::fixed << std::setprecision(1) << std::setw(6)
                  << static_cast<double>(hits) * 100.0 / total << "%  " << name << '\n';
    std::cout << '\n';
    std::size_t shown = 0;
    for (const auto& [name, hits] : sorted(functions))
    {
        if (shown++ >= rows) break;
        const std::string display = name.substr(0, 110);
        std::cout << std::fixed << std::setprecision(1) << std::setw(6)
                  << static_cast<double>(hits) * 100.0 / total << "%  " << display << '\n';
    }
    return 0;
}

int benchmark_command(int argc, char** argv)
{
    if (argc < 4)
    {
        std::cerr << "Usage: ps2ctl bench <game> <state>... [--frames N] [--scale N] [--gpu]\n";
        return 2;
    }
    const std::string name = argv[2];
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
    {
        std::cerr << "Invalid game name.\n";
        return 2;
    }
    std::uint64_t frames = 600;
    unsigned int scale = 1;
    bool gpu = false;
    std::vector<fs::path> states;
    for (int i = 3; i < argc; ++i)
    {
        const std::string_view option(argv[i]);
        if (option == "--frames" && i + 1 < argc) frames = std::strtoull(argv[++i], nullptr, 10);
        else if (option == "--scale" && i + 1 < argc) scale = static_cast<unsigned int>(std::strtoul(argv[++i], nullptr, 10));
        else if (option == "--gpu") gpu = true;
        else states.push_back(fs::absolute(unquote_path(argv[i])));
    }
    if (frames == 0 || scale == 0 || scale > 3 || states.empty())
    {
        std::cerr << "Provide at least one state, positive frames, and a scale from 1 to 3.\n";
        return 2;
    }
    const fs::path game = g_root / "games" / name;
    const auto elf = boot_elf(game);
    const fs::path generated = g_root / "generated" / name;
    const fs::path disc = game / "disc.iso";
    if (!elf || !fs::is_directory(generated) || !fs::is_regular_file(disc))
    {
        std::cerr << name << ": translated game or disc image is missing\n";
        return 2;
    }
    for (const auto& state : states)
        if (!fs::is_regular_file(state))
        {
            std::cerr << "Save state does not exist: " << state.string() << '\n';
            return 2;
        }
    if (build_native(name, generated) != 0) return 1;
    const fs::path runner = native_build_directory(name) / ("ps2run" + executable_suffix());
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    c_temporary_directory temporary(g_root / "build" / "workbench" /
        ("bench-" + name + "-" + std::to_string(nonce)));
    const auto report = [](int (*command)(int, char**), std::vector<std::string> values)
    {
        std::vector<char*> raw;
        for (std::string& value : values) raw.push_back(value.data());
        return command(static_cast<int>(raw.size()), raw.data());
    };
    int failures = 0;
    for (std::size_t i = 0; i < states.size(); ++i)
    {
        const fs::path& state = states[i];
        const std::string stem = state.filename().string();
        const fs::path output = temporary.path() / std::to_string(i);
        fs::create_directories(output);
        std::cout << "== " << stem << ", " << frames << " frames at " << scale << "x\n";
        std::vector<std::string> arguments{runner.string(), elf->string(), "--disc", disc.string(),
            "--load-state", state.string(), "--run", std::to_string(frames + 61)};
        if (fs::is_regular_file(game / "patches.txt"))
        {
            arguments.emplace_back("--patches");
            arguments.push_back((game / "patches.txt").string());
        }
        const fs::path time_log = output / "time.log";
        const std::map<std::string, std::string> time_environment{
            {"PS2_SCALE", std::to_string(scale)}, {"PS2_TIME", "+60," + std::to_string(frames)}};
        static_cast<void>(run_with_environment_to_file(arguments, time_environment, time_log));
        std::uint64_t start_frame = 0;
        bool found_time = false;
        std::ifstream time_input(time_log);
        for (std::string line; std::getline(time_input, line);)
        {
            constexpr std::string_view state_prefix = "[state] loaded frame ";
            constexpr std::string_view time_prefix = "[time] ";
            if (line.starts_with(state_prefix))
            {
                try { start_frame = std::stoull(line.substr(state_prefix.size())); }
                catch (...) { }
            }
            if (line.starts_with(time_prefix))
            {
                std::cout << line << '\n';
                found_time = true;
            }
        }
        if (!found_time)
        {
            print_log_tail(time_log, 5);
            std::cerr << "No timing result for " << stem << ".\n";
            ++failures;
            continue;
        }
        const std::uint64_t profile_from = start_frame + 60;
        const fs::path cpu_profile = output / "cpu.prof";
        const auto cpu_environment = std::map<std::string, std::string>{
            {"PS2_SCALE", std::to_string(scale)}, {"PS2_PROFILE", cpu_profile.string()},
            {"PS2_PROFILE_FROM", std::to_string(profile_from)}};
        static_cast<void>(run_with_environment_to_file(arguments, cpu_environment, output / "cpu.log"));
        if (report(cpu_report_command, {"ps2ctl", "report", "cpu", runner.string(), cpu_profile.string(), "15"}) != 0)
            ++failures;
        if (gpu)
        {
            const fs::path gpu_profile = output / "gpu.prof";
            const std::string gpu_spec = std::to_string(profile_from) + "," +
                std::to_string(profile_from + frames) + "," + gpu_profile.string();
            const auto gpu_environment = std::map<std::string, std::string>{
                {"PS2_SCALE", std::to_string(scale)}, {"PS2_GPU_PROFILE", gpu_spec}};
            static_cast<void>(run_with_environment_to_file(arguments, gpu_environment, output / "gpu.log"));
            if (report(gpu_report_command, {"ps2ctl", "report", "gpu", gpu_profile.string(), "10"}) != 0)
                ++failures;
        }
        std::cout << '\n';
    }
    return failures ? 1 : 0;
}

int patches_command(int argc, char** argv)
{
    if (argc >= 4)
    {
        const std::string name = argv[2];
        if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
        {
            std::cerr << "Invalid game name.\n";
            return 2;
        }
        const auto game = g_root / "games" / name;
        const std::string_view command(argv[3]);
        if (command == "list" && argc <= 5)
        {
            try
            {
                const auto path = argc == 5 ? fs::absolute(unquote_path(argv[4])) : game / "patch-source.pnach";
                const auto parsed = ps2ctl::read_pnach({path}, {});
                std::cout << parsed.m_patches.size() << " ungrouped writes\n";
                for (const auto& section : parsed.m_sections) std::cout << "[" << section << "]\n";
                return 0;
            }
            catch (const std::exception& e)
            {
                std::cerr << e.what() << '\n';
                return 1;
            }
        }
        if ((command == "clear" && argc == 4) || (command == "apply" && argc >= 5))
        {
            std::vector<std::string> args{"ps2ctl", "port", name, (game / "disc.iso").string(), "--native-only", "--no-explore"};
            if (command == "apply")
            {
                int i = 4;
                for (; i < argc && !std::string_view(argv[i]).starts_with("--"); ++i) args.insert(args.end(), {"--pnach", argv[i]});
                for (; i < argc; i += 2)
                {
                    if (std::string_view(argv[i]) != "--section" || i + 1 >= argc)
                    {
                        std::cerr << "Expected --section NAME.\n";
                        return 2;
                    }
                    args.insert(args.end(), {"--pnach-section", argv[i + 1]});
                }
            }
            std::vector<char*> raw;
            for (auto& arg : args) raw.push_back(arg.data());
            return port_game(static_cast<int>(raw.size()), raw.data(), true);
        }
    }
    std::cerr << "Usage: ps2ctl patches <game> list [file.pnach]\n"
                 "       ps2ctl patches <game> apply <file.pnach>... [--section NAME]...\n"
                 "       ps2ctl patches <game> clear\n";
    return 2;
}

int pnach_command(int argc, char** argv)
{
    if (argc == 4 && std::string_view(argv[2]) == "crc")
    {
        try
        {
            std::cout << std::uppercase << std::hex << ps2ctl::pnach_crc(fs::absolute(unquote_path(argv[3]))) << '\n';
            return 0;
        }
        catch (const std::exception& exception)
        {
            std::cerr << "Could not read ELF CRC: " << exception.what() << '\n';
            return 1;
        }
    }
    if (argc < 7 || std::string_view(argv[2]) != "apply")
    {
        std::cerr << "Usage: ps2ctl pnach crc <elf>\n"
                     "       ps2ctl pnach apply <elf> <patched-elf> <runtime-list> [--section NAME]... <file.pnach>...\n";
        return 2;
    }
    const fs::path input = fs::absolute(unquote_path(argv[3]));
    const fs::path output = fs::absolute(unquote_path(argv[4]));
    const fs::path runtime = fs::absolute(unquote_path(argv[5]));
    std::vector<fs::path> files;
    std::vector<std::string> sections;
    for (int i = 6; i < argc; ++i)
    {
        const std::string argument = argv[i];
        if (argument == "--section" && i + 1 < argc) sections.emplace_back(argv[++i]);
        else files.emplace_back(fs::absolute(unquote_path(argument)));
    }
    if (files.empty())
    {
        std::cerr << "At least one PNACH file is required.\n";
        return 2;
    }
    try
    {
        ps2ctl::apply_patches(input, output, runtime, files, sections);
        std::cout << "PCSX2 ELF CRC: " << std::uppercase << std::hex << ps2ctl::pnach_crc(input) << '\n';
        return 0;
    }
    catch (const std::exception& exception)
    {
        std::cerr << "PNACH application failed: " << exception.what() << '\n';
        return 1;
    }
}

int templates_command(int argc, char** argv)
{
    if (argc != 4 || std::string_view(argv[2]) != "build")
    {
        std::cerr << "Usage: ps2ctl templates build <game>\n";
        return 2;
    }
#ifndef PS2CTL_HAS_ZLIB
    std::cerr << "MGS2/MGS3 template extraction requires zlib. Reconfigure with zlib installed.\n";
    return 1;
#else
    const std::string name = argv[3];
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
    {
        std::cerr << "Invalid game name.\n";
        return 2;
    }
    const fs::path game = g_root / "games" / name;
    const fs::path disc = game / "disc.iso";
    if (!fs::is_regular_file(disc))
    {
        std::cerr << "Disc image is missing: " << disc.string() << '\n';
        return 2;
    }
    if (build_tools() != 0) return 1;
    const fs::path tools = tool_build_directory();
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    c_temporary_directory temporary(g_root / "build" / "workbench" /
        ("template-images-" + name + "-" + std::to_string(nonce)));
    if (run_process({(tools / ("mgs_stages" + executable_suffix())).string(),
                     disc.string(), temporary.path().string()}) != 0) return 1;
    std::ifstream load_file(temporary.path() / "load.txt");
    std::string load_address;
    if (!load_file || !(load_file >> load_address))
    {
        std::cerr << "Stage extractor did not produce a load address.\n";
        return 1;
    }
    std::vector<fs::path> images;
    for (const auto& entry : fs::directory_iterator(temporary.path()))
        if (entry.is_regular_file() && entry.path().extension() == ".bin") images.push_back(entry.path());
    std::sort(images.begin(), images.end());
    if (images.empty())
    {
        std::cerr << "Stage extractor produced no code images.\n";
        return 1;
    }
    std::vector<std::string> arguments{(tools / ("eetemplates" + executable_suffix())).string(),
                                       load_address, (game / "templates").string()};
    for (const fs::path& image : images) arguments.push_back(image.string());
    std::error_code ec;
    fs::remove_all(game / "templates", ec);
    fs::create_directories(game / "templates");
    return run_process(arguments);
#endif
}

int main_impl(int argc, char** argv)
{
    // The checkout this was built from, unless it has moved.
    if (const auto root = environment_value("PS2CTL_ROOT"); root && !root->empty())
        g_root = fs::absolute(unquote_path(*root)).lexically_normal();
    if (argc < 2) return interactive_workbench();
    if (std::string_view(argv[1]) == "help" || std::string_view(argv[1]) == "--help" ||
        std::string_view(argv[1]) == "-h")
    {
        print_usage();
        return 0;
    }
    const std::string_view command(argv[1]);
    if (command == "games" || command == "list") return list_games();
    if (command == "backup" || command == "delete")
    {
        const bool erase = command == "delete";
        if (erase ? (argc != 4 || std::string_view(argv[3]) != "--yes") : argc != 3)
        {
            std::cerr << "Usage: ps2ctl backup <name> | ps2ctl delete <name> --yes\n";
            return 2;
        }
        try
        {
            if (erase)
            {
                game_files::erase(g_root, argv[2]);
                std::cout << "Deleted " << argv[2] << '\n';
            }
            else
            {
                backup_game(argv[2]);
            }
            return 0;
        }
        catch (const std::exception& ex)
        {
            std::cerr << command << " failed: " << ex.what() << '\n';
            return 1;
        }
    }
    if (command == "restore")
    {
        if (argc == 2)
        {
            const auto backups = game_backup::list(g_root);
            for (const auto& backup : backups)
            {
                std::cout << backup.m_path.filename().string() << "  " << disk_space::bytes_text(backup.m_bytes) << '\n';
            }
            if (backups.empty()) std::cout << "No backups yet. Make one with: ps2ctl backup <name>\n";
            return 0;
        }
        const bool replace = argc == 4 && std::string_view(argv[3]) == "--replace";
        if (argc != 3 && !replace)
        {
            std::cerr << "Usage: ps2ctl restore [<backup.zip> [--replace]]\n";
            return 2;
        }
        try
        {
            restore_game(argv[2], replace);
            return 0;
        }
        catch (const std::exception& ex)
        {
            std::cerr << "restore failed: " << ex.what() << '\n';
            return 1;
        }
    }
    if (command == "saves") return saves_command(argc, argv);
    if (command == "space") return space_command({argv + 2, argv + argc});
    if (command == "doctor") return doctor();
    if (command == "version") return print_version(argc > 2 ? argv[2] : "");
    if (command == "port") return port_game(argc, argv);
    if (command == "update")
    {
        const bool check = argc == 3 && std::string_view(argv[2]) == "--check";
        if (argc == 2 || check) return update_command(check);
        std::cerr << "Usage: ps2ctl update [--check]\n";
        return 2;
    }
    if (command == "improve")
    {
        if (argc == 3) return improve_game(argv[2]);
        std::cerr << "Usage: ps2ctl improve <name>\n";
        return 2;
    }
    if (command == "build")
    {
        bool native = false, clean = false;
        s_native_options options{std::nullopt, false, true};
        bool valid = argc >= 3;
        for (int i = 3; i < argc && valid; ++i)
        {
            const std::string_view option(argv[i]);
            if (option == "--native") native = true;
            else if (option == "--clean") clean = true;
            else if (option == "--quick") options.m_quick = true;
            else if (option == "--gs-backend" && i + 1 < argc)
            {
                options.m_backend = parse_backend(argv[++i]);
                if (!options.m_backend) return 2;
            }
            else valid = false;
        }
        if (!valid || (!native && (options.m_backend || *options.m_quick)))
        {
            std::cerr << "Usage: ps2ctl build <name> [--clean]\n"
                         "       ps2ctl build <name> --native [--clean] [--quick] [--gs-backend sdl|wgpu|software]\n"
                         "--clean removes the last build first and compiles all of it again.\n"
                         "PS2_WEB_GS_BACKEND=wgpu builds the page with direct WebGPU instead of SDL_GPU.\n";
            return 2;
        }
        const std::string name = argv[2];
        const fs::path game = g_root / "games" / name;
        const auto elf = boot_elf(game);
        const fs::path generated = g_root / "generated" / name;
        if (!elf || !fs::is_directory(generated))
        {
            std::cerr << "Game profile or translated code is missing. Run: ps2ctl port " << name << " <disc-image>\n";
            return 2;
        }
        if (clean && !import_needs_disc(game) && !remove_build(name, native, options)) return 1;
        if (const int result = finish_import(name); result != 0) return result;
        if (native) return build_native(name, generated, options);
        return build_browser(name, *elf, generated);
    }
    if (command == "serve")
    {
        std::string name;
        unsigned long port = 8620;
        bool port_given = false;
        bool open_page = true;
        std::string host = "127.0.0.1";
        fs::path record;
        fs::path custom_build;
        fs::path custom_disc;
        fs::path custom_game;
        bool custom_game_given = false;
        for (int i = 2; i < argc; ++i)
        {
            const std::string_view option(argv[i]);
            if (option == "--host" && i + 1 < argc) host = argv[++i];
            else if (option == "--record" && i + 1 < argc) record = fs::absolute(unquote_path(argv[++i]));
            else if (option == "--build" && i + 1 < argc) custom_build = fs::absolute(unquote_path(argv[++i]));
            else if (option == "--disc" && i + 1 < argc) custom_disc = fs::absolute(unquote_path(argv[++i]));
            else if (option == "--game" && i + 1 < argc)
            {
                custom_game = fs::absolute(unquote_path(argv[++i]));
                custom_game_given = true;
            }
            else if (option == "--no-open") open_page = false;
            else if (!option.starts_with('-') && name.empty() && custom_build.empty() && custom_disc.empty()) name = option;
            else if (!port_given)
            {
                char* end = nullptr;
                port = std::strtoul(argv[i], &end, 10);
                if (!end || *end || port == 0 || port > 65535)
                {
                    std::cerr << "Port must be an integer from 1 to 65535.\n";
                    return 2;
                }
                port_given = true;
            }
            else
            {
                std::cerr << "Unknown or incomplete serve option: " << option << '\n';
                return 2;
            }
        }
        const bool custom = !custom_build.empty() || !custom_disc.empty();
        if (custom && (custom_build.empty() || custom_disc.empty() || !name.empty()))
        {
            std::cerr << "Custom serving needs --build DIR and --disc IMAGE, without a game name.\n";
            return 2;
        }
        if (!custom && name.empty())
        {
            std::cerr << "Usage: ps2ctl serve <name> [port] [--host ADDRESS] [--game DIR] [--record DIR] [--no-open]\n"
                         "       ps2ctl serve --build DIR --disc IMAGE [port] [--host ADDRESS] [--game DIR] [--record DIR] [--no-open]\n";
            return 2;
        }
        if (!custom && name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
        {
            std::cerr << "Invalid game name.\n";
            return 2;
        }
        const fs::path build = custom ? custom_build : g_root / "build" / ("web-" + name);
        const fs::path disc = custom ? custom_disc : g_root / "games" / name / "disc.iso";
        const fs::path game = custom_game_given ? custom_game : custom ? fs::path{} : g_root / "games" / name;
        if (!custom && (fs::exists(game / "web-patch-pending") || fs::exists(game / "patch-pending")))
        {
            std::cerr << "Finish the native patch update first, then run: ps2ctl build " << name << "\n";
            return 2;
        }
        if (!fs::is_regular_file(build / "ps2web.html") || !fs::is_regular_file(disc))
        {
            if (custom) std::cerr << "Custom web build or disc image does not exist.\n";
            else std::cerr << "This game has no browser build or disc image yet. Run: ps2ctl port "
                           << name << " <disc-image>\n";
            return 2;
        }
        std::string url_host = host;
        if (host.empty() || host == "0.0.0.0" || host == "::" || host == "[::]") url_host = "127.0.0.1";
        if (url_host.find(':') != std::string::npos && !url_host.starts_with('['))
            url_host = '[' + url_host + ']';
        std::string url = "http://" + url_host + ':' + std::to_string(port) + "/";
        if (!custom && fs::is_regular_file(game / "patches.txt"))
        {
            std::ifstream selection(game / "patch-selection.txt");
            std::string aspect;
            if (std::getline(selection, aspect) &&
                (aspect == "4:3" || aspect == "16:9" || aspect == "21:9" || aspect == "32:9"))
            {
                url += "?aspect=" + aspect;
            }
        }
        return ps2ctl::run_web_server(build, disc, game,
                                      host, static_cast<std::uint16_t>(port), record,
                                      [url, open_page]
                                      {
                                          // The opener can stay for as long as the browser runs.
                                          if (open_page) std::thread([url] { open_browser(url); }).detach();
                                      });
    }
    if (command == "run" || command == "play") return run_command(argc, argv);
    if (command == "setup")
    {
        bool native_only = false;
        std::optional<fs::path> llvm_root;
        std::optional<e_backend> backend;
        for (int i = 2; i < argc; ++i)
        {
            const std::string_view option(argv[i]);
            if (option == "--native-only") native_only = true;
            else if (option == "--gs-backend" && i + 1 < argc)
            {
                backend = parse_backend(argv[++i]);
                if (!backend) return 2;
            }
            else if (option == "--llvm" && i + 1 < argc) llvm_root = fs::path(unquote_path(argv[++i]));
            else
            {
                std::cerr << "Usage: ps2ctl setup [--native-only] [--gs-backend sdl|wgpu|software] [--llvm ROOT]\n";
                return 2;
            }
        }
        return setup_workbench(native_only, llvm_root, backend);
    }
    if (command == "disc") return disc_command(argc, argv);
    if (command == "core") return core_command(argc, argv);
    if (command == "windows") return windows_command(argc, argv);
    if (command == "report")
    {
        if (argc >= 3 && std::string_view(argv[2]) == "cpu") return cpu_report_command(argc, argv);
        return gpu_report_command(argc, argv);
    }
    if (command == "bench") return benchmark_command(argc, argv);
    if (command == "capture-view")
    {
        if (argc != 3)
        {
            std::cerr << "Usage: ps2ctl capture-view <capture-directory>\n";
            return 2;
        }
        try
        {
            ps2ctl::build_gs_capture_view(fs::absolute(unquote_path(argv[2])));
            return 0;
        }
        catch (const std::exception& exception)
        {
            std::cerr << "Capture viewer generation failed: " << exception.what() << '\n';
            return 1;
        }
    }
    if (command == "regress") return regression_command(argc, argv);
    if (command == "patches") return patches_command(argc, argv);
    if (command == "templates") return templates_command(argc, argv);
    if (command == "pnach") return pnach_command(argc, argv);
    std::cerr << "Unknown command: " << command << "\n\n";
    print_usage();
    return 2;
}

}

int main(int argc, char** argv)
{
#ifdef _WIN32
    if (GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) == FILE_TYPE_PIPE)
    {
        std::setvbuf(stdout, nullptr, _IONBF, 0);
    }
#endif
    // Keep messages in order with the output of the programs started in between.
    std::cout << std::unitbuf;
    // The launcher asks for this, to be able to cancel.
    std::optional<c_process_tree> tree;
    if (environment_value("PS2CTL_PROCESS_TREE")) tree.emplace();
    return main_impl(argc, argv);
}
