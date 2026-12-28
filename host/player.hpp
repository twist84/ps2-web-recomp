#pragma once

#include "ps2/system.hpp"
#include "ps2/video.hpp"

#include <SDL3/SDL.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// What the native window keeps for a game: its quick save, screenshots and volume.
namespace player
{

struct s_game
{
    // Empty when the game was not started from a folder of its own. Nothing is kept then.
    std::filesystem::path m_folder;
    std::string m_name;
    // Names the translated executable and its patches. See fingerprint().
    std::uint64_t m_build = 0;
};

// The folder that holds disc.iso and what ps2ctl port wrote next to it.
s_game find_game(const std::string& disc, const std::string& executable, const std::vector<ps2::Patch>& patches);

// A save state holds the game's code and patched values, so it only fits a build made from the same ones.
std::uint64_t fingerprint(const std::string& executable, const std::vector<ps2::Patch>& patches);

std::filesystem::path quick_save(const s_game& game, int slot = 1);
// Makes the folder for it as well.
std::filesystem::path unfinished_save(const s_game& game);
// Writes a copy of the game's state there.
bool write_unfinished(const s_game& game, const std::vector<std::uint8_t>& state);
// Keeps a small picture for the save that is about to be made.
void write_save_picture(const s_game& game, std::vector<std::uint32_t>& pixels, std::uint32_t width, std::uint32_t height, float aspect);
// Marks the state written to unfinished_save() with the game's build and puts it and its picture in the slot.
bool keep_save(const s_game& game, int slot = 1);
// The same, but what was in the slot goes to quick_saves::k_undo. replaced tells whether there was something.
bool replace_save(const s_game& game, int slot, bool& replaced);
// Removes what can be undone and what a crash left unfinished.
void forget_undo(const s_game& game);
// Why the quick save cannot be loaded, empty when it can.
std::string save_problem(const s_game& game, int slot = 1);
// "Slot 2: 28 Dec 2026, 10:30"
std::string slot_text(const s_game& game, int slot);

int read_volume(const s_game& game);
void write_volume(const s_game& game, int volume);

// Writes a PNG with square pixels to the game's screenshots folder and gives its name, empty on failure.
std::string write_screenshot(const s_game& game, std::vector<std::uint32_t>& pixels, std::uint32_t width,
                             std::uint32_t height, float aspect);

// Lines of text in SDL's 8x8 font. What does not fit is cut off.
void draw_lines(SDL_Renderer* renderer, const std::string& text, float x, float y);
ps2::Overlay draw_overlay(const std::string& text);

}
