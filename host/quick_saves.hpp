#pragma once

#include <filesystem>
#include <string>
#include <system_error>

// Where the native window keeps its quick saves. The launcher shows them.
namespace quick_saves
{
namespace fs = std::filesystem;

inline constexpr int k_slots = 5;
// Written when the game is closed and every few minutes while it runs, next to the slots that the player chooses
inline constexpr int k_continue = 0;

// What the last save or load replaced, only while the game runs
inline constexpr int k_undo = -1;

inline fs::path folder_of(const fs::path& game) { return game / "quick-saves"; }
inline std::string slot_name(int slot) { return slot == k_continue ? "continue" : slot == k_undo ? "undo" : "slot-" + std::to_string(slot); }

inline fs::path state(const fs::path& game, int slot) { return folder_of(game) / (slot_name(slot) + ".state"); }
// SDL before 3.4 writes no PNG.
inline fs::path picture(const fs::path& game, int slot, bool png = true) { return folder_of(game) / (slot_name(slot) + (png ? ".png" : ".bmp")); }

// They used to be right in the game's folder, as quicksave.state and quicksave-2.state.
// A save that is already in the new place stays, and so does the old one then.
inline void move_old(const fs::path& game)
{
    for (int slot = 1; slot <= k_slots; ++slot)
    {
        const auto old = slot == 1 ? std::string("quicksave") : "quicksave-" + std::to_string(slot);
        std::error_code ec;
        if (!fs::is_regular_file(game / (old + ".state"), ec) || fs::exists(state(game, slot), ec)) { continue; }
        fs::create_directories(folder_of(game), ec);
        fs::rename(game / (old + ".state"), state(game, slot), ec);
        if (ec) { continue; }
        for (const bool png : {true, false}) { fs::rename(game / (old + (png ? ".png" : ".bmp")), picture(game, slot, png), ec); }
    }
}

// The slot that was written last, or the first one
inline int latest(const fs::path& game, bool with_continue = false)
{
    int found = 1;
    fs::file_time_type newest = fs::file_time_type::min();
    for (int slot = with_continue ? k_continue : 1; slot <= k_slots; ++slot)
    {
        std::error_code ec;
        const auto time = fs::last_write_time(state(game, slot), ec);
        if (ec || time <= newest) { continue; }
        newest = time;
        found = slot;
    }
    return found;
}

// Exchanges two saves with their pictures, where the second may be missing. Gives false if nothing changed.
inline bool exchange(const fs::path& game, int first, int second)
{
    const auto aside = folder_of(game) / "exchange.tmp";
    const auto turn = [&aside](const fs::path& a, const fs::path& b)
    {
        std::error_code ec;
        const bool have_a = fs::exists(a, ec), have_b = fs::exists(b, ec);
        if (have_a) { fs::rename(a, aside, ec); }
        if (ec) { return false; }
        if (have_b) { fs::rename(b, a, ec); }
        if (ec)
        {
            if (have_a) { fs::rename(aside, a, ec); }
            return false;
        }
        if (have_a) { fs::rename(aside, b, ec); }
        return true;
    };
    std::error_code ec;
    if (!fs::exists(state(game, first), ec) || !turn(state(game, first), state(game, second))) { return false; }
    for (const bool png : {true, false}) { turn(picture(game, first, png), picture(game, second, png)); }
    return true;
}

// Gives whether nothing is left of it.
inline bool erase(const fs::path& game, int slot)
{
    bool gone = true;
    for (const auto& path : {picture(game, slot), picture(game, slot, false), state(game, slot)})
    {
        std::error_code ec;
        fs::remove(path, ec);
        gone = gone && !ec;
    }
    return gone;
}
}
