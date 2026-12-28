#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

// Replaces ps2ctl and the launcher while they run. Windows refuses to overwrite
// a running program but lets it be renamed, so the old ones make way for the new
// and come back if those cannot be built.
namespace self_update
{
namespace fs = std::filesystem;

#ifdef _WIN32
inline constexpr std::array<std::string_view, 2> k_programs{"ps2ctl.exe", "ps2launcher.exe"};
#else
inline constexpr std::array<std::string_view, 2> k_programs{"ps2ctl", "ps2launcher"};
#endif
inline constexpr std::string_view k_aside = ".old";

// Says how far an update that has not ended got: "source" while the new version
// arrives and "build" once the programs are being replaced. Gone when it is done.
inline fs::path marker(const fs::path& folder) { return folder / "update-pending.txt"; }

inline std::string stage(const fs::path& folder)
{
    std::ifstream input(marker(folder));
    std::string text;
    input >> text;
    return text;
}

inline bool mark(const fs::path& folder, std::string_view stage)
{
    std::ofstream output(marker(folder), std::ios::trunc);
    output << stage << '\n';
    output.close();
    return output.good();
}

// Programs that were set aside, with their numbers. The highest is the latest.
inline std::vector<std::pair<int, fs::path>> set_aside_before(const fs::path& folder, std::string_view program)
{
    std::vector<std::pair<int, fs::path>> found;
    const auto prefix = std::string(program) + std::string(k_aside);
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(folder, ec))
    {
        // Names that the code page cannot spell are none of ours.
        const auto name = entry.path().filename().u8string();
        const std::string text(name.begin(), name.end());
        if (!text.starts_with(prefix)) { continue; }
        int number = 0;
        const char* end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data() + prefix.size(), end, number);
        if (parsed.ec == std::errc{} && parsed.ptr == end) { found.emplace_back(number, entry.path()); }
    }
    std::sort(found.begin(), found.end());
    return found;
}

// Removes what earlier updates set aside, except for what still runs.
inline void clean(const fs::path& folder)
{
    for (const auto program : k_programs)
    {
        for (const auto& [number, path] : set_aside_before(folder, program))
        {
            std::error_code ec;
            fs::remove(path, ec);
        }
    }
}

inline void restore(const fs::path& folder)
{
    for (const auto program : k_programs)
    {
        const auto found = set_aside_before(folder, program);
        if (found.empty()) { continue; }
        std::error_code ec;
        // What is there now may be half a program.
        fs::remove(folder / program, ec);
        fs::rename(found.back().second, folder / program, ec);
    }
}

inline bool set_aside(const fs::path& folder)
{
    clean(folder);
    for (const auto program : k_programs)
    {
        std::error_code ec;
        if (!fs::exists(folder / program, ec)) { continue; }
        const auto left = set_aside_before(folder, program);
        const auto name = std::string(program) + std::string(k_aside) + std::to_string(left.empty() ? 1 : left.back().first + 1);
        fs::rename(folder / program, folder / name, ec);
        if (!ec) { continue; }
        restore(folder);
        return false;
    }
    return true;
}
}
