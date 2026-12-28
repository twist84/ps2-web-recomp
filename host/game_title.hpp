#pragma once

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

// What a game is called on screen. The folder's name stays its ID in commands and builds.
namespace game_title
{
namespace fs = std::filesystem;

inline constexpr std::size_t k_longest = 100;

inline fs::path file(const fs::path& folder) { return folder / "title.txt"; }

// One line without spaces around it. Cuts a long one between two letters.
inline std::string clean(std::string_view text)
{
    std::string line;
    for (const char ch : text)
    {
        const auto byte = static_cast<unsigned char>(ch);
        line += byte < 0x20 || byte == 0x7f ? ' ' : ch;
    }
    auto end = std::min(line.size(), k_longest);
    while (end && end < line.size() && (static_cast<unsigned char>(line[end]) & 0xc0) == 0x80) { --end; }
    line.resize(end);
    const auto first = line.find_first_not_of(' ');
    return first == std::string::npos ? std::string() : line.substr(first, line.find_last_not_of(' ') - first + 1);
}

// Empty when the game has none
inline std::string read(const fs::path& folder)
{
    std::ifstream input(file(folder), std::ios::binary);
    std::string line;
    std::getline(input, line);
    // Some editors start the file with this mark.
    if (line.starts_with("\xef\xbb\xbf")) { line.erase(0, 3); }
    return clean(line);
}

inline bool write(const fs::path& folder, const std::string& title)
{
    std::error_code ec;
    if (title.empty())
    {
        fs::remove(file(folder), ec);
        return !ec;
    }
    std::ofstream output(file(folder), std::ios::binary);
    output << title << '\n';
    output.close();
    return output.good();
}
}
