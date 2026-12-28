#pragma once

#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace game_files
{
namespace fs = std::filesystem;

inline bool is_link(const fs::path& path)
{
#ifdef _WIN32
    const auto attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES)
    {
        const auto code = GetLastError();
        if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND)
        {
            throw fs::filesystem_error("Cannot inspect path", path, std::error_code(code, std::system_category()));
        }
        return false;
    }
    return (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    return fs::is_symlink(path);
#endif
}

// Whether the file has another name elsewhere, like a disc image that was linked instead of copied on Windows
inline bool shares_data(const fs::path& path)
{
    std::error_code ec;
    const auto names = fs::hard_link_count(path, ec);
    return !ec && names > 1;
}

inline void require_plain(const fs::path& path)
{
    if (is_link(path))
    {
        throw std::runtime_error("Refusing to follow a nested link: " + path.string());
    }
}

inline bool contains(const fs::path& folder, fs::path path)
{
    for (;;)
    {
        if (fs::equivalent(folder, path)) { return true; }
        if (path == path.root_path()) { return false; }
        path = path.parent_path();
    }
}

inline fs::path data_directory(const fs::path& root, const std::string& id)
{
    if (id.empty() || id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != std::string::npos)
    {
        throw std::runtime_error("Invalid game ID");
    }
    const auto game = root / "games" / id;
    require_plain(game.parent_path());
    if (!fs::is_directory(game))
    {
        throw std::runtime_error("Game folder is missing or offline");
    }
    if (!is_link(game))
    {
        return game;
    }
    const auto target = fs::canonical(game);
    if (!fs::equivalent(target, target.parent_path() / id) || !fs::is_regular_file(target / "boot.txt"))
    {
        throw std::runtime_error("Unrecognised game junction");
    }
    if (contains(target, fs::canonical(root)))
    {
        throw std::runtime_error("Game location contains the workbench");
    }
    for (const auto* folder : {"games", "generated", "build", "backups"})
    {
        if (fs::exists(root / folder) && contains(root / folder, target))
        {
            throw std::runtime_error("Game location overlaps a shared folder");
        }
    }
    return target;
}

// port links a plain ISO as disc.iso instead of copying it where it can. Removing the folder
// removes that link and never the image behind it.
inline void check_tree(const fs::path& path)
{
    require_plain(path);
    if (!fs::is_directory(path))
    {
        throw std::runtime_error("Expected directory: " + path.string());
    }
    for (const auto& entry : fs::recursive_directory_iterator(path))
    {
        if (entry.path() == path / "disc.iso" && !fs::is_directory(entry.path())) { continue; }
        require_plain(entry.path());
    }
}

// A file name to compare with plain ones. string() throws on Windows for names
// that its code page cannot write.
inline std::string plain_name(const fs::path& path)
{
    const auto name = path.filename().u8string();
    return {name.begin(), name.end()};
}

// Removes the unfinished files that a cancelled ps2ctl left behind, some of them
// as large as a disc. False if some are still in use.
inline bool remove_unfinished(const fs::path& root, const std::string& id)
{
    std::vector<fs::path> found;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(root / "games" / id, ec))
    {
        const auto name = plain_name(entry.path());
        if (name == "disc.iso.partial" || name == ".patch-work" || name.starts_with(".disc-archive-")) { found.push_back(entry.path()); }
    }
    // <id>-20260131-235959.zip.partial, where another game's ID can begin with this one
    for (const auto& entry : fs::directory_iterator(root / "backups", ec))
    {
        const auto name = plain_name(entry.path());
        if (name.starts_with(id + "-") && name.ends_with(".zip.partial") &&
            name.find_first_not_of("0123456789-", id.size() + 1) == name.size() - std::string_view(".zip.partial").size())
        {
            found.push_back(entry.path());
        }
    }
    bool removed = true;
    for (const auto& path : found)
    {
        fs::remove_all(path, ec);
        removed = removed && !ec;
    }
    return removed;
}

// What the game was compiled into, for the browser and to play natively
inline std::vector<fs::path> build_folders(const fs::path& root, const std::string& id)
{
    std::vector<fs::path> folders{root / "build" / ("web-" + id)};
    // native-X-llvm can also be the non-Windows build of a game named X-llvm.
    if (!fs::exists(root / "games" / (id + "-llvm")))
    {
        folders.push_back(root / "build" / ("native-" + id + "-llvm"));
    }
    auto suffix = id.substr(id.size() > 5 ? id.size() - 5 : 0);
    for (auto& ch : suffix)
    {
        if (ch >= 'A' && ch <= 'Z') { ch = static_cast<char>(ch + ('a' - 'A')); }
    }
    if (suffix != "-llvm" || id.size() == 5 || !fs::exists(root / "games" / id.substr(0, id.size() - 5)))
    {
        folders.push_back(root / "build" / ("native-" + id));
    }
    return folders;
}

inline void erase(const fs::path& root, const std::string& id)
{
    const auto data = data_directory(root, id);
    const auto game = root / "games" / id;
    const auto build = root / "build";
    require_plain(build);
    require_plain(root / "generated");
    auto folders = build_folders(root, id);
    folders.push_back(root / "generated" / id);
    folders.push_back(data);
    // A second moved profile can point into the tree being removed.
    for (const auto& entry : fs::directory_iterator(game.parent_path()))
    {
        const auto& other = entry.path();
#ifdef _WIN32
        const bool current = _wcsicmp(other.filename().c_str(), game.filename().c_str()) == 0;
#else
        const bool current = other.filename() == game.filename();
#endif
        if (current || !is_link(other) || !fs::exists(other)) { continue; }
        const auto location = fs::canonical(other);
        for (const auto& folder : folders)
        {
            if (fs::exists(folder) && contains(folder, location))
            {
                throw std::runtime_error("Another profile is stored here: " + other.filename().string());
            }
        }
    }
    for (const auto& folder : folders)
    {
        require_plain(folder);
        if (fs::exists(folder)) { check_tree(folder); }
    }
    for (const auto& folder : folders)
    {
        fs::remove_all(folder);
    }
    if (data != game)
    {
#ifdef _WIN32
        if (!RemoveDirectoryW(game.c_str()))
        {
            throw std::runtime_error("Could not remove the old game junction");
        }
#else
        fs::remove(game);
#endif
    }
}
}
