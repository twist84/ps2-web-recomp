#undef NDEBUG
// Runs itself as the command, because no other program is the same everywhere.
#include "launcher_process.hpp"
#include "path_text.hpp"
#include "process_tree.hpp"

#include <SDL3/SDL.h>

#include <cassert>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string_view>
#include <thread>

namespace fs = std::filesystem;

namespace
{
int child(int argc, char** argv)
{
    const std::string_view mode(argv[1]);
    if (mode == "--print")
    {
        std::printf("out %s\n", argc > 2 ? argv[2] : "");
        std::fflush(stdout);
        std::fprintf(stderr, "error %s", SDL_getenv("PS2_TEST"));
        return 7;
    }
    if (mode == "--spelling")
    {
        int count = 0;
        char** entries = SDL_GetEnvironmentVariables(SDL_GetEnvironment());
        for (char** entry = entries; *entry; ++entry) { count += SDL_strncasecmp(*entry, "ps2_spelling=", 13) == 0; }
        SDL_free(entries);
        std::printf("%d %s", count, SDL_getenv("PS2_SPELLING"));
        return 0;
    }
    if (mode == "--many")
    {
        for (int i = 0; i < 50000; ++i) { std::printf("line %d\n", i); }
        return 0;
    }
    if (mode == "--tree" || mode == "--stubborn-tree")
    {
        // Like ps2ctl, which waits for a build tool. That one leaves a file if it lives on.
        const c_process_tree tree;
        const char* arguments[] = {argv[0], mode == "--tree" ? "--late" : "--stubborn-late", argv[2], nullptr};
        SDL_Process* late = SDL_CreateProcess(arguments, false);
        int code = 0;
        SDL_WaitProcess(late, true, &code);
        return code;
    }
    if (mode == "--late" || mode == "--stubborn-late")
    {
#ifndef _WIN32
        if (mode == "--stubborn-late") { std::signal(SIGTERM, SIG_IGN); }
#endif
        std::printf("waiting\n");
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::seconds(4));
        std::ofstream(argv[2]) << "late";
        return 0;
    }
#ifndef _WIN32
    if (mode == "--stubborn") { std::signal(SIGTERM, SIG_IGN); }
#endif
    std::printf("waiting\n");
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::seconds(30));
    return 0;
}

std::string read(const fs::path& path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}

c_launcher_process::s_result wait(c_launcher_process& process, std::string& text)
{
    for (int i = 0; i < 2000; ++i)
    {
        text += process.take();
        if (const auto result = process.finish())
        {
            text += process.take();
            return *result;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::fprintf(stderr, "The command did not end.\n");
    std::exit(1);
}
}

int main(int argc, char** argv)
{
    if (argc > 1) { return child(argc, argv); }
    const std::string self = path_text(fs::absolute(argv[0]));
    const auto log = fs::absolute("launcher-process-test.log");
    std::atomic<int> wakes = 0;
    const auto wake = [&wakes] { ++wakes; };
    c_launcher_process process;

    // Both streams, the environment, awkward arguments and the exit code.
    const std::string argument = "a \"quoted\" \xe6\x97\xa5\\";
    std::string text;
    assert(process.start({self, "--print", argument}, {{"PS2_TEST", "value"}}, log, wake).empty());
    assert(!process.start({self, "--print"}, {}, log, wake).empty());
    auto result = wait(process, text);
#ifdef _WIN32
    // main() gets its arguments in the ANSI code page there.
    assert(text.starts_with("out a \"quoted\" ") && text.ends_with("\\\nerror value"));
#else
    assert(text == "out " + argument + "\nerror value");
    assert(read(log) == text);
#endif
    assert(result.m_exit_code == 7 && !result.m_stopped && result.m_logged && wakes > 0);

    // Windows takes any spelling of a variable, as in its own Path, and there must only be one.
#ifdef _WIN32
    const char* spelling = "Ps2_Spelling";
#else
    const char* spelling = "PS2_SPELLING";
#endif
    SDL_SetEnvironmentVariable(SDL_GetEnvironment(), spelling, "old", true);
    SDL_setenv_unsafe(spelling, "old", true);
    assert(inherited_variable("PS2_SPELLING") == "old" && inherited_variable("PS2_NO_SUCH_VARIABLE").empty());
    assert(!inherited_variable("PATH").empty());
    text.clear();
    assert(process.start({self, "--spelling"}, {{"PS2_SPELLING", "new"}}, log, wake).empty());
    wait(process, text);
    assert(text == "1 new");

    // The log keeps everything, whatever the window drops.
    text.clear();
    assert(process.start({self, "--many"}, {}, log, wake).empty());
    result = wait(process, text);
    assert(result.m_exit_code == 0 && text.ends_with("line 49999\n"));
    const auto logged = read(log);
    assert(logged.starts_with("line 0") && logged.find("line 25000") != std::string::npos);

    // Stopping works long before the command would end by itself, whether or not
    // it agrees.
    for (const char* mode : {"--wait", "--stubborn"})
    {
        text.clear();
        assert(process.start({self, mode}, {}, log, wake).empty());
        for (int i = 0; i < 1000 && text.empty(); ++i)
        {
            text = process.take();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(text == "waiting\n");
        const auto asked = std::chrono::steady_clock::now();
        process.stop();
        assert(wait(process, text).m_stopped);
        assert(std::chrono::steady_clock::now() - asked < std::chrono::seconds(10));
    }

    // What the command started ends with it.
    const auto trace = fs::absolute("launcher-process-test.late");
    fs::remove(trace);
    const auto began = std::chrono::steady_clock::now();
    for (const char* mode : {"--tree", "--stubborn-tree"})
    {
        text.clear();
        assert(process.start({self, mode, path_text(trace)}, {}, log, wake).empty());
        for (int i = 0; i < 1000 && text.empty(); ++i)
        {
            text = process.take();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(text == "waiting\n");
        process.stop();
        assert(wait(process, text).m_stopped);
    }
    std::this_thread::sleep_until(began + std::chrono::seconds(8));
    assert(!fs::exists(trace));

    assert(!process.start({self + "-missing"}, {}, log, wake).empty() || wait(process, text).m_exit_code != 0);
    assert(!process.start({}, {}, log, wake).empty());

    // Leaving with a command running ends it.
    const auto before = std::chrono::steady_clock::now();
    {
        c_launcher_process abandoned;
        assert(abandoned.start({self, "--wait"}, {}, log, wake).empty());
    }
    assert(std::chrono::steady_clock::now() - before < std::chrono::seconds(10));
    fs::remove(log);
}
