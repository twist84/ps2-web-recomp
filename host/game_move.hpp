#pragma once

#include "game_files.hpp"
#include "path_text.hpp"

#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <iterator>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#endif

// Moves and renames a game's folder. A game kept elsewhere leaves a link in
// games/: a directory junction on Windows, which needs no privileges, and a
// symbolic link on other systems.
namespace game_storage
{
namespace fs = std::filesystem;

inline bool present(const fs::path& path)
{
    std::error_code ec;
    return fs::exists(fs::symlink_status(path, ec));
}

inline bool same_letters(const std::string& a, const std::string& b)
{
    const auto lower = [](char ch) { return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch; };
    if (a.size() != b.size()) { return false; }
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        if (lower(a[i]) != lower(b[i])) { return false; }
    }
    return true;
}

#ifdef _WIN32
inline bool make_link(const fs::path& link, const fs::path& target)
{
    // Mount-point reparse data uses byte offsets relative to the first path.
    struct s_mount_point
    {
        DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
        WORD length{}, reserved{}, substitute_offset{}, substitute_size{}, print_offset{}, print_size{};
        wchar_t paths[4096]{};
    } data;
    const auto display = fs::path(target).make_preferred().wstring();
    const auto substitute = L"\\??\\" + display;
    const auto count = substitute.size() + display.size() + 2;
    if (count > std::size(data.paths) || !CreateDirectoryW(link.c_str(), nullptr))
    {
        return false;
    }
    data.length = static_cast<WORD>(8 + count * sizeof(wchar_t));
    data.substitute_size = static_cast<WORD>(substitute.size() * sizeof(wchar_t));
    data.print_offset = static_cast<WORD>(data.substitute_size + sizeof(wchar_t));
    data.print_size = static_cast<WORD>(display.size() * sizeof(wchar_t));
    substitute.copy(data.paths, substitute.size());
    display.copy(data.paths + substitute.size() + 1, display.size());
    HANDLE handle = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    bool ok = false;
    if (handle != INVALID_HANDLE_VALUE)
    {
        DWORD bytes{};
        ok = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, &data, 8u + data.length,
                             nullptr, 0, &bytes, nullptr) != FALSE;
        CloseHandle(handle);
    }
    if (!ok)
    {
        RemoveDirectoryW(link.c_str());
    }
    return ok;
}

// Removes the link itself and never what it points to.
inline bool remove_link(const fs::path& link)
{
    return RemoveDirectoryW(link.c_str()) != FALSE;
}

// Renames without replacing anything.
inline bool move(const fs::path& from, const fs::path& to, std::error_code& ec)
{
    ec.clear();
    if (MoveFileW(from.c_str(), to.c_str())) { return true; }
    ec.assign(static_cast<int>(GetLastError()), std::system_category());
    return false;
}

// Junctions reach local drives only.
inline bool can_link_to(const fs::path& directory)
{
    return directory.root_name().wstring().size() == 2 && GetDriveTypeW(directory.root_path().c_str()) != DRIVE_REMOTE;
}
#else
inline bool make_link(const fs::path& link, const fs::path& target)
{
    std::error_code ec;
    fs::create_directory_symlink(target, link, ec);
    return !ec;
}

inline bool remove_link(const fs::path& link)
{
    std::error_code ec;
    return fs::is_symlink(link) && fs::remove(link, ec);
}

inline bool move(const fs::path& from, const fs::path& to, std::error_code& ec)
{
    // rename() replaces files and empty folders. Only a new spelling of the
    // same name, where the file system ignores case, may find something there.
    const bool respelled = from != to && from.parent_path() == to.parent_path() &&
        same_letters(from.filename().string(), to.filename().string()) && present(to) && fs::equivalent(from, to, ec);
    if (!respelled && present(to))
    {
        ec = std::make_error_code(std::errc::file_exists);
        return false;
    }
    fs::rename(from, to, ec);
    return !ec;
}

inline bool can_link_to(const fs::path&)
{
    return true;
}
#endif

inline bool move(const fs::path& from, const fs::path& to)
{
    std::error_code ec;
    return move(from, to, ec);
}

// Only clean up files we copied. Never recursively delete a user-selected folder.
inline bool cleanup(const fs::path& base, const std::vector<fs::path>& copied)
{
    std::error_code ec;
    for (auto it = copied.rbegin(); it != copied.rend(); ++it)
    {
        fs::remove(base / *it, ec);
    }
    return fs::remove(base, ec);
}

// Copies the folder's contents to an existing empty one, listing what was made.
inline std::string copy_contents(const fs::path& source, const fs::path& staging, std::vector<fs::path>& copied)
{
    for (const auto& entry : fs::recursive_directory_iterator(source))
    {
        const auto relative = entry.path().lexically_relative(source);
        const auto output = staging / relative;
        if (game_files::is_link(entry.path()))
        {
            // The linked disc image stays where it is; only the link moves.
            if (relative != "disc.iso" || !fs::is_symlink(entry.path()) || fs::is_directory(entry.path()))
            {
                return "Cannot move nested links:\n" + path_text(entry.path());
            }
            const auto image = fs::read_symlink(entry.path());
            fs::create_symlink(image.is_absolute() ? image : entry.path().parent_path() / image, output);
            copied.push_back(relative);
            continue;
        }
        if (entry.is_directory())
        {
            fs::create_directory(output);
            copied.push_back(relative);
            continue;
        }
        copied.push_back(relative);
        fs::copy_file(entry.path(), output);
        if (fs::file_size(output) != entry.file_size())
        {
            return "Copy size mismatch:\n" + path_text(entry.path());
        }
        fs::last_write_time(output, entry.last_write_time());
    }
    return {};
}

// Moves the game behind link, games/<id>, to parent/<id>. Moving it back to
// games/ replaces the link. The text describes a problem, if there was one.
inline std::string relocate(const fs::path& link, const fs::path& parent)
{
    const auto source = fs::canonical(link);
    const auto directory = fs::canonical(parent);
    const auto destination = directory / link.filename();
    const bool linked = game_files::is_link(link);
    const bool restoring = linked && fs::equivalent(directory, link.parent_path());
    if (!can_link_to(directory) || game_files::contains(source, directory) ||
        (!restoring && game_files::contains(link.parent_path(), directory)) ||
        (linked && (!fs::equivalent(source, source.parent_path() / link.filename()) ||
                    !fs::is_regular_file(source / "boot.txt"))))
    {
        return "Choose a local folder outside the game and library folders. Only imported game folders can be relocated.";
    }
    if (!restoring && present(destination))
    {
        return "Destination already exists:\n" + path_text(destination);
    }

    const auto beside = [](fs::path path, const char* suffix) { return path += suffix; };
    const fs::path pending = beside(link, ".moving-link");
    const fs::path previous = beside(link, ".previous-link");
    const fs::path staging = beside(destination, ".moving-data");
    std::vector<fs::path> copied;
    if (!restoring && !make_link(pending, destination))
    {
        return "Could not create a link to the new folder in the library. Check permissions and the file system.";
    }
    if (linked && !move(link, previous))
    {
        if (!restoring) { remove_link(pending); }
        return "Could not detach the existing game link.";
    }

    bool staged = false;
    std::error_code ec;
    bool transferred = move(source, destination, ec);
    const bool cross_volume = !transferred && (ec == std::errc::cross_device_link ||
        source.root_name() != directory.root_name());
    std::string problem;
    if (cross_volume)
    {
        try
        {
            staged = fs::create_directory(staging);
            if (staged)
            {
                problem = copy_contents(source, staging, copied);
                transferred = problem.empty() && move(staging, destination);
            }
        }
        catch (const fs::filesystem_error& ex)
        {
            problem = "Copy failed at " + path_text(ex.path1()) + "\nError " + std::to_string(ex.code().value());
        }
    }
    // After a copy the original still stands where the link belongs. Keep it
    // beside the link until that is in place.
    const bool aside = transferred && cross_volume && !linked && move(link, previous);
    if (!transferred || (!restoring && !move(pending, link)))
    {
        if (transferred && !cross_volume && !move(destination, source))
        {
            problem = "Could not restore the original location. Your files are at:\n" + path_text(destination);
        }
        if (staged && !cleanup(transferred ? destination : staging, copied))
        {
            problem += "\nCheck for a remaining copy at " + path_text(transferred ? destination : staging);
        }
        if ((linked || aside) && !move(previous, link))
        {
            problem += "\nThe game's previous entry in the library remains at " + path_text(previous);
        }
        if (!restoring) { remove_link(pending); }
        return problem.empty() ? "Could not move the game to:\n" + path_text(destination) : problem;
    }
    if (linked && !remove_link(previous))
    {
        problem = "Moved. Old link remains at " + path_text(previous);
    }
    const auto& original = aside ? previous : source;
    if (cross_volume && !cleanup(original, copied))
    {
        problem += "\nMoved. Some original files remain at " + path_text(original);
    }
    return problem;
}

inline std::string rename_game(const fs::path& root, const std::string& old_id, const std::string& id)
{
    const auto link = root / "games" / text_path(old_id);
    const auto next = root / "games" / text_path(id);
    const bool linked = game_files::is_link(link);
    const auto source = linked ? fs::canonical(link) : link;
    const auto target = source.parent_path() / text_path(id);
    const auto generated = root / "generated" / text_path(old_id);
    const auto output = root / "generated" / text_path(id);
    const auto card = source / text_path(old_id + ".ps2");
    const auto new_card = source / text_path(id + ".ps2");
    if (linked && (!fs::equivalent(source, source.parent_path() / text_path(old_id)) ||
                   !fs::is_regular_file(source / "boot.txt")))
    {
        return "Cannot rename an unrelated folder link.";
    }
    // Where the file system ignores case, a new spelling finds the game itself.
    const bool case_only = same_letters(old_id, id) && fs::exists(next) && fs::equivalent(link, next);
    if (!case_only && (present(next) || present(target) || present(output) || present(new_card)))
    {
        return "That name is already in use by a game, generated folder or memory card.";
    }

    // move refuses to replace existing destinations. Undo in reverse order.
    std::vector<std::pair<fs::path, fs::path>> moves;
    if (fs::exists(card))
    {
        moves.emplace_back(card, new_card);
    }
    if (fs::exists(generated))
    {
        moves.emplace_back(generated, output);
    }
    // An earlier game with this ID may have left a runnable, stale binary.
    // CMake caches contain absolute paths, so never transplant them.
#ifdef _WIN32
    const auto runner = root / "build" / text_path("native-" + id + "-llvm") / "ps2run.exe";
#else
    const auto runner = root / "build" / text_path("native-" + id) / "ps2run";
#endif
    if (!case_only && fs::is_regular_file(runner))
    {
        auto backup = runner;
        for (unsigned suffix = 1; present(backup); ++suffix)
        {
            backup = runner;
            backup += ".previous-" + std::to_string(suffix);
        }
        moves.emplace_back(runner, backup);
    }
    moves.emplace_back(source, target);
    if (linked && case_only)
    {
        moves.emplace_back(link, next);
    }
    const bool replace_link = linked && !case_only;
    if (replace_link && !make_link(next, target))
    {
        return "Cannot create the new library link.";
    }
    std::size_t done = 0;
    while (done < moves.size() && move(moves[done].first, moves[done].second)) { ++done; }
    if (done == moves.size() && (!replace_link || remove_link(link)))
    {
        return {};
    }
    std::string message = "Rename failed. Check permissions and close any programs using the game.";
    for (; done > 0; --done)
    {
        const auto& [before, after] = moves[done - 1];
        if (!move(after, before))
        {
            message += "\nCould not restore " + path_text(before) + " from " + path_text(after);
        }
    }
    if (replace_link) { remove_link(next); }
    return message;
}
}
