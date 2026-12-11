#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace
{

namespace fs = std::filesystem;

const fs::path g_root = PS2_SOURCE_DIR;

void print_usage()
{
    std::cout <<
        "PS2 Web Recomp workbench\n\n"
        "Usage: ps2ctl <command> [arguments]\n\n"
        "Commands:\n"
        "  games                                      List configured games\n"
        "  port <name> <disc-image> [port-options]    Prepare and build a game\n"
        "  build <name>                               Rebuild the browser version\n"
        "  serve <name> [port]                        Serve the browser version\n"
        "  run <name> [runtime-options]               Launch the native version\n"
        "  doctor                                     Check local build tools\n"
        "  setup [--native-only]                      Prepare the toolchain\n"
        "  help                                       Show this help\n\n"
        "Port options are passed to the port workflow, including --frames,\n"
        "--press, --no-explore, --native-only, --quick and --pnach.\n";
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

std::optional<fs::path> find_program(std::string_view name)
{
    const char* path_value = std::getenv("PATH");
    if (!path_value) return std::nullopt;
    const std::string paths(path_value);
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
    for (const std::string& argument : arguments)
    {
        if (!command.empty()) command.push_back(L' ');
        command += quote_windows_argument(widen(argument));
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
        std::cout << entry.path().filename().string() << '\n';
    }
    if (!any) std::cout << "No games yet. Use: ps2ctl port <name> <disc-image>\n";
    return 0;
}

int doctor()
{
    const struct s_requirement { const char* name; const char* label; } requirements[] =
    {
        {"bash", "Bash"}, {"python3", "Python 3"}, {"cmake", "CMake"},
        {"ninja", "Ninja"}, {"c++", "C++ compiler"}, {"git", "Git"}
    };
    bool missing = false;
    for (const auto& requirement : requirements)
    {
        const bool found = find_program(requirement.name).has_value();
        std::cout << (found ? "[ok]   " : "[missing] ") << requirement.label << '\n';
        missing |= !found;
    }
    const char* emsdk = std::getenv("EMSDK");
    const fs::path env_script = emsdk ? fs::path(emsdk) / "emsdk_env.sh" : g_root / "tools" / "emsdk" / "emsdk_env.sh";
    const bool has_emsdk = fs::is_regular_file(env_script);
    std::cout << (has_emsdk ? "[ok]   " : "[missing] ") << "Emscripten SDK";
    if (!has_emsdk) std::cout << " (run ps2ctl setup)";
    std::cout << '\n';
    return missing ? 1 : 0;
}

int run_command(int argc, char** argv)
{
    if (argc < 3)
    {
        std::cerr << "Usage: ps2ctl run <name> [runtime-options]\n";
        return 2;
    }
    const std::string name = argv[2];
    const fs::path game = g_root / "games" / name;
    fs::path runner = g_root / "build" / ("native-" + name) / "ps2run";
#ifdef _WIN32
    runner += ".exe";
#endif
    const auto elf = boot_elf(game);
    if (!fs::is_regular_file(runner) || !elf)
    {
        std::cerr << "This game has no native build yet. Run: ps2ctl port " << name << " <disc-image> --native-only\n";
        return 2;
    }
    std::vector<std::string> arguments{runner.string(), elf->string(), "--disc",
                                       (game / "disc.iso").string(), "--window", "--memcard",
                                       (game / (name + ".ps2")).string()};
    const fs::path patches = game / "patches.txt";
    if (fs::is_regular_file(patches))
    {
        arguments.emplace_back("--patches");
        arguments.push_back(patches.string());
    }
    auto extra = tail_arguments(argc, argv, 3);
    arguments.insert(arguments.end(), extra.begin(), extra.end());
    return run_process(arguments);
}

int main_impl(int argc, char** argv)
{
    if (argc < 2 || std::string_view(argv[1]) == "help" || std::string_view(argv[1]) == "--help" ||
        std::string_view(argv[1]) == "-h")
    {
        print_usage();
        return 0;
    }
    const std::string_view command(argv[1]);
    if (command == "games" || command == "list") return list_games();
    if (command == "doctor") return doctor();
    if (command == "port")
    {
        if (argc < 4)
        {
            std::cerr << "Usage: ps2ctl port <name> <disc-image> [port-options]\n";
            return 2;
        }
        std::vector<std::string> args{"bash", (g_root / "scripts" / "port.sh").string()};
        auto tail = tail_arguments(argc, argv, 2);
        args.insert(args.end(), tail.begin(), tail.end());
        return run_process(args);
    }
    if (command == "build")
    {
        if (argc != 3)
        {
            std::cerr << "Usage: ps2ctl build <name>\n";
            return 2;
        }
        return run_process({"bash", (g_root / "scripts" / "build_web.sh").string(), argv[2]});
    }
    if (command == "serve")
    {
        if (argc < 3 || argc > 4)
        {
            std::cerr << "Usage: ps2ctl serve <name> [port]\n";
            return 2;
        }
        const std::string name = argv[2];
        const fs::path build = g_root / "build" / ("web-" + name);
        const fs::path disc = g_root / "games" / name / "disc.iso";
        if (!fs::is_regular_file(build / "ps2web.html") || !fs::is_regular_file(disc))
        {
            std::cerr << "This game has no browser build or disc image yet. Run: ps2ctl port "
                      << name << " <disc-image>\n";
            return 2;
        }
        std::vector<std::string> args{"python3", (g_root / "scripts" / "serve.py").string(),
            build.string(), disc.string()};
        if (argc == 4) args.emplace_back(argv[3]);
        args.emplace_back("--game");
        args.push_back((g_root / "games" / name).string());
        return run_process(args);
    }
    if (command == "run" || command == "play") return run_command(argc, argv);
    if (command == "setup")
    {
        std::vector<std::string> args{"bash", (g_root / "scripts" / "setup.sh").string()};
        auto tail = tail_arguments(argc, argv, 2);
        args.insert(args.end(), tail.begin(), tail.end());
        return run_process(args);
    }
    std::cerr << "Unknown command: " << command << "\n\n";
    print_usage();
    return 2;
}

}

int main(int argc, char** argv)
{
    return main_impl(argc, argv);
}
