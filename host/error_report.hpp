#pragma once

#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <vector>

// Picks what matters out of a failed command's output, for asking somebody else.
namespace error_report
{
// Ninja's "[120/283] Building ..."
inline bool is_step(std::string_view line)
{
    const auto slash = line.find('/'), end = line.find("] ");
    return line.starts_with('[') && slash != std::string_view::npos && end != std::string_view::npos && slash < end &&
        line.substr(1, slash - 1).find_first_not_of("0123456789") == std::string_view::npos;
}

// Takes any list of lines. Leaves out most of what went well.
template <typename t_lines>
std::string failing_part(const t_lines& lines)
{
    constexpr std::size_t blocks = 2, block = 60, cmake = 15, end = 15, whole = 60, width = 300;
    const std::size_t count = lines.size();
    std::set<std::size_t> chosen;
    std::size_t found = 0;
    for (std::size_t i = 0; i < count && found < blocks; ++i)
    {
        const std::string_view line = lines[i];
        const bool step = line.starts_with("FAILED: ");
        if (!step && !line.starts_with("CMake Error")) { continue; }
        ++found;
        const std::size_t last = std::min(count, i + (step ? block : cmake));
        for (chosen.insert(i++); i < last && !is_step(lines[i]) && !std::string_view(lines[i]).starts_with("ninja: "); ++i) { chosen.insert(i); }
        --i;
    }
    for (std::size_t i = count - std::min(count, found ? end : whole); i < count; ++i) { chosen.insert(i); }
    std::string text;
    std::size_t next = 0;
    for (const auto i : chosen)
    {
        if (i != next) { text += "...\n"; }
        next = i + 1;
        std::string line = lines[i];
        if (line.size() > width)
        {
            // Not in the middle of a letter
            std::size_t cut = width;
            while (cut && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80) { --cut; }
            line.resize(cut);
            line += " ...";
        }
        text += line + '\n';
    }
    return text;
}

// The home folder usually has its owner's name.
inline std::string without_home(std::string text, std::string home)
{
    while (home.ends_with('/') || home.ends_with('\\')) { home.pop_back(); }
    if (home.size() < 3) { return text; }
    auto other = home;
    std::replace(other.begin(), other.end(), '\\', '/');
    // Compilers quote paths with two backslashes at times.
    std::string escaped;
    for (const char ch : home) { escaped += ch == '\\' ? "\\\\" : std::string(1, ch); }
    for (const auto& spelling : {escaped, home, other})
    {
        for (std::size_t at = 0; (at = text.find(spelling, at)) != std::string::npos; ++at) { text.replace(at, spelling.size(), "~"); }
    }
    return text;
}
}
