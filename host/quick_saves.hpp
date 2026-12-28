#pragma once

#include <filesystem>
#include <string>
#include <system_error>

// Where the native window keeps its quick saves. The launcher shows them.
namespace quick_saves
{
namespace fs = std::filesystem;

inline constexpr int k_slots = 5;

// The first slot has the name from when there was only one.
inline std::string slot_name(int slot) { return slot == 1 ? "quicksave" : "quicksave-" + std::to_string(slot); }

inline fs::path state(const fs::path& folder, int slot) { return folder / (slot_name(slot) + ".state"); }
// SDL before 3.4 writes no PNG.
inline fs::path picture(const fs::path& folder, int slot, bool png = true) { return folder / (slot_name(slot) + (png ? ".png" : ".bmp")); }

// The slot that was written last, or the first one
inline int latest(const fs::path& folder)
{
    int found = 1;
    fs::file_time_type newest = fs::file_time_type::min();
    for (int slot = 1; slot <= k_slots; ++slot)
    {
        std::error_code ec;
        const auto time = fs::last_write_time(state(folder, slot), ec);
        if (ec || time <= newest) { continue; }
        newest = time;
        found = slot;
    }
    return found;
}

// Gives whether nothing is left of it.
inline bool erase(const fs::path& folder, int slot)
{
    bool gone = true;
    for (const auto& path : {picture(folder, slot), picture(folder, slot, false), state(folder, slot)})
    {
        std::error_code ec;
        fs::remove(path, ec);
        gone = gone && !ec;
    }
    return gone;
}
}
