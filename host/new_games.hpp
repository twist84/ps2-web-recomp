#pragma once

#include "game_backup.hpp"
#include "game_move.hpp"
#include "path_text.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// Several disc images at once, as a list of games to add
namespace new_games
{
namespace fs = std::filesystem;

struct s_game
{
    std::string m_id;
    fs::path m_disc;
};

struct s_games
{
    std::vector<s_game> m_new;
    // The IDs of games that the library already has
    std::vector<std::string> m_known;
};

// The file's extension in small letters
inline std::string extension(const fs::path& path)
{
    auto text = path_text(path.extension());
    std::transform(text.begin(), text.end(), text.begin(), [](char ch) { return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch; });
    return text;
}

inline bool is_disc(const fs::path& path)
{
    constexpr std::array<std::string_view, 7> kinds{".iso", ".bin", ".img", ".cue", ".chd", ".zip", ".7z"};
    return std::find(kinds.begin(), kinds.end(), extension(path)) != kinds.end() && game_backup::named(path).m_id.empty();
}

// A game ID made from a file name.
inline std::string suggested_id(const fs::path& image)
{
    std::string id;
    for (const char ch : path_text(image.stem()))
    {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) { id += ch; }
        else if (!id.empty() && id.back() != '_') { id += '_'; }
    }
    if (!id.empty() && id.back() == '_') { id.pop_back(); }
    return id;
}

// The disc images among files and folders, without the tracks that a cue sheet names
inline std::vector<fs::path> discs(const std::vector<fs::path>& paths)
{
    std::vector<fs::path> found;
    for (const auto& path : paths)
    {
        std::error_code ec;
        if (!fs::is_directory(path, ec))
        {
            if (is_disc(path)) { found.push_back(path); }
            continue;
        }
        std::vector<fs::path> inside;
        for (fs::directory_iterator at(path, ec), end; !ec && at != end; at.increment(ec))
        {
            std::error_code entry_error;
            if (at->is_regular_file(entry_error) && is_disc(at->path())) { inside.push_back(at->path()); }
        }
        std::sort(inside.begin(), inside.end());
        found.insert(found.end(), inside.begin(), inside.end());
    }
    std::vector<fs::path> tracks;
    for (const auto& path : found)
    {
        if (extension(path) != ".cue") { continue; }
        std::ifstream sheet(path);
        std::string line;
        // Anything else than a cue sheet would be larger.
        for (int count = 0; count < 1000 && std::getline(sheet, line); ++count)
        {
            const auto first = line.find('"'), last = line.rfind('"');
            if (line.find("FILE") == std::string::npos || first == last) { continue; }
            tracks.push_back(path.parent_path() / text_path(line.substr(first + 1, last - first - 1)).filename());
        }
    }
    std::erase_if(found, [&tracks](const fs::path& path) { return std::find(tracks.begin(), tracks.end(), path) != tracks.end(); });
    return found;
}

// The game that was made from this very file, whatever it is called now
inline std::string made_from(const fs::path& root, const fs::path& disc)
{
    std::error_code ec;
    const auto source = path_text(fs::absolute(disc, ec).lexically_normal());
    for (fs::directory_iterator at(root / "games", ec), end; !ec && at != end; at.increment(ec))
    {
        std::ifstream input(at->path() / "disc-source.txt");
        std::string line;
        if (std::getline(input, line) && line.substr(0, line.find('\t')) == source && fs::exists(at->path() / "boot.txt")) { return path_text(at->path().filename()); }
    }
    return {};
}

// Gives every disc a name of its own and leaves out games that are there already.
inline s_games plan(const fs::path& root, const std::vector<fs::path>& images)
{
    s_games games;
    for (const auto& disc : images)
    {
        std::error_code ec;
        const auto name = suggested_id(disc);
        const auto game = made_from(root, disc);
        if (!game.empty() || (!name.empty() && fs::exists(root / "games" / name / "boot.txt", ec)))
        {
            games.m_known.push_back(game.empty() ? name : game);
            continue;
        }
        const auto base = name.empty() ? std::string("Game") : name;
        auto id = base;
        const auto taken = [&]
        {
            return std::any_of(games.m_new.begin(), games.m_new.end(), [&id](const s_game& other) { return game_storage::same_letters(other.m_id, id); }) ||
                fs::exists(root / "games" / id / "boot.txt", ec);
        };
        for (int number = 2; taken(); ++number) { id = base + "_" + std::to_string(number); }
        games.m_new.push_back({id, disc});
    }
    return games;
}
}
