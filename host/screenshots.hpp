#pragma once

#include "card_files.hpp"
#include "path_text.hpp"

#include <algorithm>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

// The pictures that F12 took of a game
namespace screenshots
{
namespace fs = std::filesystem;

struct s_shot
{
    fs::path m_path;
    // When it was taken, or the file's name when that does not tell
    std::string m_text;
};

inline fs::path folder_of(const fs::path& game) { return game / "screenshots"; }

// Newest first
inline std::vector<s_shot> list(const fs::path& game)
{
    std::vector<s_shot> found;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(folder_of(game), ec))
    {
        std::error_code entry_error;
        const auto kind = entry.path().extension();
        if ((kind != ".png" && kind != ".bmp" && kind != ".jpg") || !entry.is_regular_file(entry_error)) { continue; }
        const auto name = path_text(entry.path().stem());
        // Several can be from one minute.
        found.push_back({entry.path(), card_files::is_stamp(name) ? card_files::stamp_text(name) + ':' + name.substr(17, 2) : path_text(entry.path().filename())});
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.m_path > b.m_path; });
    return found;
}
}
