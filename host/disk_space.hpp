#pragma once

#include "game_files.hpp"
#include "game_move.hpp"
#include "path_text.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// What games take up on the disk, and what games that are gone left behind
namespace disk_space
{
namespace fs = std::filesystem;

struct s_usage
{
    std::string m_id;
    std::uintmax_t m_data = 0, m_code = 0, m_builds = 0;

    std::uintmax_t total() const { return m_data + m_code + m_builds; }
};

struct s_report
{
    // Largest first
    std::vector<s_usage> m_games;
    // Relative to the workbench, such as "build/native-oldname"
    std::vector<std::string> m_leftovers;
    std::uintmax_t m_leftover_bytes = 0, m_tools = 0, m_backups = 0;
};

// "1.4 GB", counted like Windows does
inline std::string bytes_text(std::uintmax_t bytes)
{
    constexpr std::uintmax_t mega = 1024 * 1024, giga = 1024 * mega;
    if (!bytes) { return "-"; }
    if (bytes < mega) { return "< 1 MB"; }
    if (bytes < giga) { return std::to_string(bytes / mega) + " MB"; }
    const auto tenths = bytes / (giga / 10);
    return std::to_string(tenths / 10) + '.' + std::to_string(tenths % 10) + " GB";
}

// Leaves out what links point to, and a disc image that is still the user's own
// file as well. Deleting the game would not free either.
inline std::uintmax_t folder_bytes(const fs::path& folder, const std::atomic<bool>& stop)
{
    std::uintmax_t bytes = 0;
    std::error_code ec;
    if (!fs::is_directory(folder, ec)) { return 0; }
    fs::recursive_directory_iterator at(folder, fs::directory_options::skip_permission_denied, ec), end;
    for (; !ec && at != end && !stop; at.increment(ec))
    {
        std::error_code entry_error;
        if (at->is_symlink(entry_error) || !at->is_regular_file(entry_error)) { continue; }
        if (at.depth() == 0 && at->path().filename() == "disc.iso" && at->hard_link_count(entry_error) > 1) { continue; }
        const auto size = at->file_size(entry_error);
        if (!entry_error) { bytes += size; }
    }
    return bytes;
}

// Every entry of games/, also one on a drive that is not connected
inline std::vector<std::string> game_ids(const fs::path& root)
{
    std::vector<std::string> ids;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(root / "games", ec))
    {
        std::error_code entry_error;
        if (entry.is_directory(entry_error) || game_files::is_link(entry.path())) { ids.push_back(path_text(entry.path().filename())); }
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

// Builds and translated code whose game is not in games/ any more, as after a
// rename. Only what ps2ctl makes itself: other folders in build/ stay out of it.
inline std::vector<std::string> leftovers(const fs::path& root)
{
    std::error_code ec;
    // Without the folder nothing says which games there are.
    if (!fs::is_directory(root / "games", ec)) { return {}; }
    const auto ids = game_ids(root);
    // An unfinished move or rename: its folders are not up for removal.
    if (std::any_of(ids.begin(), ids.end(), [](const std::string& id) { return id.find('.') != std::string::npos; })) { return {}; }
    const auto owned = [&ids](const std::string& name, const std::vector<std::string_view>& prefixes, bool llvm)
    {
        return std::any_of(ids.begin(), ids.end(), [&](const std::string& id)
        {
            return std::any_of(prefixes.begin(), prefixes.end(), [&](std::string_view prefix)
            {
                const auto folder = std::string(prefix) + id;
                return game_storage::same_letters(name, folder) || (llvm && game_storage::same_letters(name, folder + "-llvm"));
            });
        });
    };
    std::vector<std::string> found;
    for (const auto& entry : fs::directory_iterator(root / "build", ec))
    {
        std::error_code entry_error;
        const auto name = path_text(entry.path().filename());
        if (!entry.is_directory(entry_error) || game_files::is_link(entry.path()) || !(name.starts_with("native-") || name.starts_with("web-")) ||
            !fs::is_regular_file(entry.path() / "CMakeCache.txt", entry_error))
        {
            continue;
        }
        if (!owned(name, {"native-", "web-"}, name.starts_with("native-"))) { found.push_back("build/" + name); }
    }
    for (const auto& entry : fs::directory_iterator(root / "generated", ec))
    {
        std::error_code entry_error;
        const auto name = path_text(entry.path().filename());
        if (!entry.is_directory(entry_error) || game_files::is_link(entry.path()) || owned(name, {""}, false)) { continue; }
        // The translated program itself, so that nothing else is taken for one
        if (fs::is_regular_file(entry.path() / "table.cpp", entry_error)) { found.push_back("generated/" + name); }
    }
    std::sort(found.begin(), found.end());
    return found;
}

inline s_report measure(const fs::path& root, const std::atomic<bool>& stop)
{
    s_report report;
    for (const auto& id : game_ids(root))
    {
        s_usage usage{id};
        // The path goes through a moved game's link.
        std::error_code ec;
        const auto data = fs::canonical(root / "games" / text_path(id), ec);
        if (!ec) { usage.m_data = folder_bytes(data, stop); }
        usage.m_code = folder_bytes(root / "generated" / text_path(id), stop);
        // Any other folder in games/ has no builds, and maybe a name that Windows cannot turn into a path.
        const bool plain = std::all_of(id.begin(), id.end(), [](char ch) { return ch > ' ' && ch <= '~'; });
        for (const auto& folder : plain ? game_files::build_folders(root, id) : std::vector<fs::path>()) { usage.m_builds += folder_bytes(folder, stop); }
        report.m_games.push_back(std::move(usage));
    }
    std::stable_sort(report.m_games.begin(), report.m_games.end(), [](const auto& a, const auto& b) { return a.total() > b.total(); });
    report.m_leftovers = leftovers(root);
    for (const auto& folder : report.m_leftovers) { report.m_leftover_bytes += folder_bytes(root / text_path(folder), stop); }
    for (const auto* folder : {"build/workbench", "build/sdl3-webgpu", "build/tools", "build/tools-llvm", "tools/emsdk"})
    {
        report.m_tools += folder_bytes(root / folder, stop);
    }
    report.m_backups = folder_bytes(root / "backups", stop);
    return report;
}

// Throws before it removes anything if a folder holds links to elsewhere.
inline void remove_folders(const std::vector<fs::path>& folders)
{
    for (const auto& folder : folders)
    {
        game_files::require_plain(folder.parent_path());
        if (fs::exists(folder)) { game_files::check_tree(folder); }
    }
    for (const auto& folder : folders) { fs::remove_all(folder); }
}
}
