#pragma once

#include "game_files.hpp"
#include "path_text.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// The ZIPs that ps2ctl backup makes, and bringing a game back from one
namespace game_backup
{
namespace fs = std::filesystem;

struct s_backup
{
    fs::path m_path;
    std::string m_id;
    // In the form of card_files::stamp_of()
    std::string m_stamp;
    std::uintmax_t m_bytes = 0;
};

inline fs::path folder_of(const fs::path& root) { return root / "backups"; }

// Splits <id>-20260131-235959.zip, which can have a number at the end. An empty ID when it is something else.
inline s_backup named(const fs::path& path)
{
    constexpr std::string_view shape = "-00000000-000000";
    const auto name = path_text(path.filename());
    if (!name.ends_with(".zip")) { return {}; }
    const std::string_view stem(name.data(), name.size() - 4);
    const auto fits = [&](std::size_t at)
    {
        for (std::size_t i = 0; i < shape.size(); ++i)
        {
            const char c = stem[at + i];
            if (shape[i] == '0' ? c < '0' || c > '9' : c != shape[i]) { return false; }
        }
        const auto rest = stem.substr(at + shape.size());
        return rest.empty() || (rest.size() > 1 && rest.front() == '-' && rest.find_first_not_of("0123456789", 1) == rest.npos);
    };
    for (std::size_t at = 1; at + shape.size() <= stem.size(); ++at)
    {
        if (!fits(at)) { continue; }
        const auto part = [&](std::size_t from, std::size_t count) { return std::string(stem.substr(at + from, count)); };
        return {path, std::string(stem.substr(0, at)),
                part(1, 4) + '-' + part(5, 2) + '-' + part(7, 2) + '_' + part(10, 2) + '-' + part(12, 2) + '-' + part(14, 2), 0};
    }
    return {};
}

// Newest first
inline std::vector<s_backup> list(const fs::path& root)
{
    std::vector<s_backup> found;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(folder_of(root), ec))
    {
        std::error_code entry_error;
        if (!entry.is_regular_file(entry_error)) { continue; }
        auto backup = named(entry.path());
        if (backup.m_id.empty()) { continue; }
        backup.m_bytes = entry.file_size(entry_error);
        if (entry_error) { backup.m_bytes = 0; }
        found.push_back(std::move(backup));
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b)
    {
        return a.m_stamp != b.m_stamp ? a.m_stamp > b.m_stamp : a.m_path > b.m_path;
    });
    return found;
}

// A backup is unpacked here first. A game that is replaced waits in "previous" until the other one is in its place.
inline fs::path work_folder(const fs::path& root) { return folder_of(root) / ".restoring"; }

// Ends a restore that was cut short. A game that had to make room comes back. False if that failed.
inline bool clear_unfinished(const fs::path& root)
{
    const auto work = work_folder(root), previous = work / "previous";
    std::error_code ec;
    if (!fs::exists(work, ec)) { return !ec; }
    std::vector<fs::path> games;
    for (const auto& entry : fs::directory_iterator(previous / "games", ec)) { games.push_back(entry.path()); }
    for (const auto& game : games)
    {
        const auto place = root / "games" / game.filename(), code = root / "generated" / game.filename(),
            old_code = previous / "generated" / game.filename();
        // The game's folder is the last to be moved in, so with it the restore was complete.
        if (fs::exists(place, ec)) { continue; }
        if (fs::exists(old_code, ec))
        {
            fs::remove_all(code, ec);
            if (ec) { return false; }
            fs::rename(old_code, code, ec);
            if (ec) { return false; }
        }
        fs::rename(game, place, ec);
        if (ec) { return false; }
    }
    // The translated code goes first, so it can be alone in there.
    for (const auto& entry : fs::directory_iterator(previous / "generated", ec))
    {
        const auto code = root / "generated" / entry.path().filename();
        if (!fs::exists(code) && fs::exists(root / "games" / entry.path().filename())) { fs::rename(entry.path(), code, ec); }
        if (ec) { return false; }
    }
    fs::remove_all(work, ec);
    return !ec;
}

// The only game in an unpacked backup
inline std::string unpacked_game(const fs::path& folder)
{
    const auto bad = [](const std::string& why) { return std::runtime_error("This is not a backup of a game: " + why); };
    std::string id;
    for (const auto& entry : fs::directory_iterator(folder))
    {
        const auto name = path_text(entry.path().filename());
        if (name != "games" && name != "generated") { throw bad("it has " + name + " in it"); }
        game_files::check_tree(entry.path());
        for (const auto& game : fs::directory_iterator(entry.path()))
        {
            const auto found = path_text(game.path().filename());
            if (!id.empty() && id != found) { throw bad("it has more than one in it"); }
            id = found;
        }
    }
    if (id.empty() || !fs::is_regular_file(folder / "games" / id / "boot.txt")) { throw bad("no game is in it"); }
    // Refuses names that are no ID, and links
    game_files::data_directory(folder, id);
    if (game_files::is_link(folder / "games" / id / "disc.iso")) { throw bad("its disc is a link"); }
    return id;
}

// Puts what was unpacked in the library. Builds were made from other files, so they go.
inline std::string put_in_place(const fs::path& root, const fs::path& unpacked, bool replace)
{
    const auto id = unpacked_game(unpacked);
    const auto game = root / "games" / id, code = root / "generated" / id;
    const auto previous = work_folder(root) / "previous";
    fs::create_directories(game.parent_path());
    fs::create_directories(code.parent_path());
    game_files::require_plain(game.parent_path());
    game_files::require_plain(code.parent_path());
    game_files::require_plain(code);
    if (game_files::is_link(game))
    {
        throw std::runtime_error(id + " was moved to another folder. Move it back to the games folder or delete it, then restore the backup.");
    }
    if (fs::exists(game))
    {
        if (!replace) { throw std::runtime_error(id + " is already in the library. Add --replace to put the backup in its place."); }
        game_files::check_tree(game);
    }
    fs::create_directories(previous / "games");
    fs::create_directories(previous / "generated");
    try
    {
        if (fs::exists(code)) { fs::rename(code, previous / "generated" / id); }
        if (fs::exists(game)) { fs::rename(game, previous / "games" / id); }
        if (fs::exists(unpacked / "generated" / id)) { fs::rename(unpacked / "generated" / id, code); }
        fs::rename(unpacked / "games" / id, game);
    }
    catch (const std::exception&)
    {
        if (!clear_unfinished(root)) { throw std::runtime_error("The game that was there is now in " + path_text(previous)); }
        throw std::runtime_error("Could not replace the files of " + id + ". Close all programs that use the game and try again.");
    }
    for (const auto& build : game_files::build_folders(root, id)) { fs::remove_all(build); }
    return id;
}
}
