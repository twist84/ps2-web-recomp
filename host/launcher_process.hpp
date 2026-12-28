#pragma once

#include "launcher_output.hpp"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

struct SDL_Process;

// A variable of the launcher's own environment, or nothing. Windows calls its
// search path Path and takes any spelling, but SDL only finds the exact one.
std::string inherited_variable(const std::string& name);

// Starts a program that goes on when the launcher ends. The text is empty on
// success and describes the problem otherwise.
std::string start_separately(const std::vector<std::string>& arguments);

// Runs one command at a time without a console window. A thread copies what the
// command prints, on either stream, to a log file and to take().
class c_launcher_process
{
public:
    struct s_result
    {
        int m_exit_code;
        // stop() ended it, so the exit code says nothing.
        bool m_stopped;
        // Everything the command printed reached the log file.
        bool m_logged;
    };

    c_launcher_process() = default;
    c_launcher_process(const c_launcher_process&) = delete;
    c_launcher_process& operator=(const c_launcher_process&) = delete;
    // Ends the command if it still runs.
    ~c_launcher_process();

    // wake is called on the reading thread when there is something new. The text
    // is empty on success and describes the problem otherwise.
    std::string start(const std::vector<std::string>& arguments,
                      const std::vector<std::pair<std::string, std::string>>& environment,
                      const std::filesystem::path& log, std::function<void()> wake);
    bool running() const { return m_reader.joinable(); }
    // Also ends what the command started, if it has a c_process_tree.
    void stop() { m_stop = true; }
    // Complete lines printed since the last call.
    std::string take() { return m_output.take(m_done); }
    // The result, once, after the command has ended.
    std::optional<s_result> finish();

private:
    void read(SDL_Process* process, std::FILE* log);

    std::function<void()> m_wake;
    std::thread m_reader;
    std::atomic<bool> m_stop = false;
    std::atomic<bool> m_done = false;
    s_result m_result{};
    c_launcher_output m_output;
};
