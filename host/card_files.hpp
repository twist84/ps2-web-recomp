#pragma once

#include "path_text.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// A game's memory card and the dated copies of it that playing leaves in the
// game's folder. Copies are cards like any other and work elsewhere too.
namespace card_files
{
namespace fs = std::filesystem;

// 16384 pages of 512 bytes, each with 16 bytes of error correction
inline constexpr std::uintmax_t k_bytes = 16384u * 528u;
inline constexpr std::string_view k_format = "Sony PS2 Memory Card Format ";
// The latest copies stay, and of the days before them the last one each.
inline constexpr std::size_t k_latest = 5, k_most = 12;

struct s_copy
{
    fs::path m_path;
    // "2026-12-28_10-30-07", where the computer was
    std::string m_stamp;
};

inline fs::path card(const fs::path& folder, const std::string& id) { return folder / text_path(id + ".ps2"); }
inline fs::path copies_folder(const fs::path& folder) { return folder / "card-backups"; }

inline bool is_stamp(std::string_view text)
{
    constexpr std::string_view shape = "0000-00-00_00-00-00";
    if (text.size() < shape.size()) { return false; }
    for (std::size_t i = 0; i < shape.size(); ++i)
    {
        if (shape[i] == '0' ? text[i] < '0' || text[i] > '9' : text[i] != shape[i]) { return false; }
    }
    return true;
}

// "28 Dec 2026, 10:30"
inline std::string stamp_text(const std::string& stamp)
{
    constexpr std::array months{"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const auto month = static_cast<std::size_t>((stamp[5] - '0') * 10 + stamp[6] - '0');
    const auto day = stamp[8] == '0' ? stamp.substr(9, 1) : stamp.substr(8, 2);
    return day + ' ' + months[std::clamp<std::size_t>(month, 1, 12) - 1] + ' ' + stamp.substr(0, 4) + ", " + stamp.substr(11, 2) + ':' + stamp.substr(14, 2);
}

inline std::string stamp_of(std::time_t time)
{
    std::tm parts{};
#ifdef _WIN32
    localtime_s(&parts, &time);
#else
    localtime_r(&time, &parts);
#endif
    std::array<char, 32> text{};
    std::strftime(text.data(), text.size(), "%Y-%m-%d_%H-%M-%S", &parts);
    return text.data();
}

// Newest first
inline std::vector<s_copy> copies(const fs::path& folder)
{
    std::vector<s_copy> found;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(copies_folder(folder), ec))
    {
        auto name = path_text(entry.path().stem());
        if (entry.path().extension() == ".ps2" && is_stamp(name)) { found.push_back({entry.path(), std::move(name)}); }
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.m_stamp > b.m_stamp; });
    return found;
}

// Why the file is no memory card for a game here, or empty when it is one
inline std::string problem(const fs::path& path)
{
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) { return "The file cannot be read."; }
    std::string start(k_format.size(), '\0');
    std::ifstream(path, std::ios::binary).read(start.data(), static_cast<std::streamsize>(start.size()));
    if (start != k_format) { return "This is not a formatted PS2 memory card."; }
    if (size == k_bytes) { return {}; }
    return size == k_bytes / 528 * 512 ? "This card lacks its error correction data. Export it with that included, which makes a file of 8.25 MB." :
        "Only memory cards of 8 MB work here.";
}

inline bool same(const fs::path& a, const fs::path& b)
{
    std::ifstream first(a, std::ios::binary), second(b, std::ios::binary);
    std::vector<char> left(1u << 16), right(1u << 16);
    while (first && second)
    {
        first.read(left.data(), static_cast<std::streamsize>(left.size()));
        second.read(right.data(), static_cast<std::streamsize>(right.size()));
        if (first.gcount() != second.gcount() || !std::equal(left.begin(), left.begin() + first.gcount(), right.begin())) { return false; }
    }
    return first.eof() && second.eof();
}

// Copies the whole file or leaves what was there.
inline bool copy_whole(const fs::path& from, const fs::path& to)
{
    auto unfinished = to;
    unfinished += ".tmp";
    std::error_code ec;
    if (fs::copy_file(from, unfinished, fs::copy_options::overwrite_existing, ec) && !ec)
    {
        fs::permissions(unfinished, fs::perms::owner_write, fs::perm_options::add, ec);
        fs::rename(unfinished, to, ec);
        if (!ec) { return true; }
    }
    fs::remove(unfinished, ec);
    return false;
}

// The copies to give up for the others
inline std::vector<s_copy> surplus(const std::vector<s_copy>& found)
{
    std::vector<s_copy> result;
    std::string day;
    std::size_t kept = 0;
    for (std::size_t i = 0; i < found.size(); ++i)
    {
        const auto date = found[i].m_stamp.substr(0, 10);
        if (i < k_latest || (kept < k_most && date != day)) { ++kept; }
        else { result.push_back(found[i]); }
        day = date;
    }
    return result;
}

enum class e_kept { yes, unchanged, failed };

// Copies the card unless there is a copy that is the same. A card that is blank or
// damaged never takes the place of a good copy.
inline e_kept keep(const fs::path& folder, const std::string& id, std::time_t now = std::time(nullptr))
{
    const auto source = card(folder, id);
    if (!problem(source).empty()) { return e_kept::unchanged; }
    const auto before = copies(folder);
    if (std::any_of(before.begin(), before.end(), [&source](const auto& old) { return same(source, old.m_path); })) { return e_kept::unchanged; }
    std::error_code ec;
    fs::create_directories(copies_folder(folder), ec);
    auto stamp = stamp_of(now);
    // Two within a second, or a clock that was set back
    if (!before.empty() && stamp <= before.front().m_stamp) { stamp = before.front().m_stamp + 'b'; }
    if (!copy_whole(source, copies_folder(folder) / (stamp + ".ps2"))) { return e_kept::failed; }
    for (const auto& old : surplus(copies(folder))) { fs::remove(old.m_path, ec); }
    return e_kept::yes;
}

// Puts another card in the place of the game's, which is copied first. Gives the problem, if any.
inline std::string replace(const fs::path& folder, const std::string& id, const fs::path& source)
{
    if (auto text = problem(source); !text.empty()) { return text; }
    // Making room for the copy must not remove the one that is wanted.
    const auto wanted = card(folder, id).concat(".new");
    std::error_code ec;
    if (!copy_whole(source, wanted)) { return "The card could not be copied."; }
    if (keep(folder, id) == e_kept::failed)
    {
        fs::remove(wanted, ec);
        return "The current card could not be kept, so it stays in place.";
    }
    fs::rename(wanted, card(folder, id), ec);
    if (!ec) { return {}; }
    fs::remove(wanted, ec);
    return "The card could not be replaced. Close the game if it is running.";
}
}
