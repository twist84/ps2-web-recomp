#pragma once

#include "quick_saves.hpp"
#include "screenshots.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <system_error>
#include <utility>
#include <vector>

// The picture that stands for a game in the launcher
namespace game_cover
{
namespace fs = std::filesystem;

// The first is where the launcher puts a cover. The others are for covers put there by hand.
inline constexpr std::array k_names{"cover.png", "cover.jpg", "cover.jpeg", "cover.bmp"};

// The covers that somebody chose
inline std::vector<fs::path> chosen(const fs::path& game)
{
    std::vector<fs::path> found;
    for (const char* name : k_names)
    {
        std::error_code ec;
        if (fs::is_regular_file(game / name, ec)) { found.push_back(game / name); }
    }
    return found;
}

// What can take the place of a missing cover, the best first: the newest screenshots, which were
// worth keeping to the player, and then the pictures of the saves.
inline std::vector<fs::path> stand_ins(const fs::path& game)
{
    // More than one, in case a file is damaged
    constexpr std::size_t most = 3;
    std::vector<fs::path> found;
    for (const auto& shot : screenshots::list(game))
    {
        if (found.size() == most) { break; }
        found.push_back(shot.m_path);
    }
    std::vector<std::pair<fs::file_time_type, fs::path>> saves;
    for (int slot = quick_saves::k_continue; slot <= quick_saves::k_slots; ++slot)
    {
        for (const bool png : {true, false})
        {
            const auto path = quick_saves::picture(game, slot, png);
            std::error_code ec;
            const auto time = fs::last_write_time(path, ec);
            if (!ec) { saves.emplace_back(time, path); }
        }
    }
    std::sort(saves.begin(), saves.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (auto& save : saves) { found.push_back(std::move(save.second)); }
    return found;
}
}
