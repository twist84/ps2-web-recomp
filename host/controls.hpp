#pragma once

#include <SDL3/SDL.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// Which keys and gamepad inputs drive the PS2 controller. The launcher edits this and the native
// window reads it.
namespace controls
{

// The buttons come in the order of the bits the PS2 reports them in.
enum class e_control
{
    select, l3, r3, start, up, right, down, left, l2, r2, l1, r1, triangle, circle, cross, square,
    left_stick_up, left_stick_down, left_stick_left, left_stick_right,
    right_stick_up, right_stick_down, right_stick_left, right_stick_right,
    count
};

constexpr std::size_t k_buttons = 16;
constexpr std::size_t k_controls = static_cast<std::size_t>(e_control::count);
constexpr int k_most_deadzone = 50;

// A gamepad button, or one direction of an axis.
struct s_pad_input
{
    // 0 for a button, else the direction: 1 or -1.
    int m_direction = 0;
    int m_code = 0;

    bool operator==(const s_pad_input&) const = default;
};

struct s_binding
{
    std::vector<SDL_Scancode> m_keys;
    std::vector<s_pad_input> m_pad;

    bool operator==(const s_binding&) const = default;
};

struct s_controls
{
    std::array<s_binding, k_controls> m_bindings;
    // How far a stick has to leave its center to count, in percent.
    int m_deadzone = 10;

    s_binding& operator[](e_control control) { return m_bindings[static_cast<std::size_t>(control)]; }
    const s_binding& operator[](e_control control) const { return m_bindings[static_cast<std::size_t>(control)]; }
    bool operator==(const s_controls&) const = default;
};

s_controls defaults();

// A game's own file comes before the one all games share, which lies next to their folders.
std::filesystem::path own_file(const std::filesystem::path& game);
std::filesystem::path shared_file(const std::filesystem::path& game);
// What a game uses. Lines that make no sense are described in problems.
s_controls for_game(const std::filesystem::path& game, std::vector<std::string>& problems);

// False when there is no such file.
bool load(const std::filesystem::path& path, s_controls& config, std::vector<std::string>& problems);
bool save(const std::filesystem::path& path, const s_controls& config);

// Makes an input the only one of a control. A control that loses its last input this way gets the ones replaced.
void bind_key(s_controls& config, e_control control, SDL_Scancode key);
void bind_pad(s_controls& config, e_control control, const s_pad_input& input);
bool uses_key(const s_controls& config, SDL_Scancode key);

// Keys the native window has a use of its own for.
bool is_player_key(SDL_Keycode key);

const char* control_name(e_control control);
std::string key_names(const s_binding& binding);
// With the names on the gamepad when one is given.
std::string pad_names(const s_binding& binding, SDL_Gamepad* pad);

struct s_port
{
    std::uint16_t m_pressed = 0;
    std::array<std::uint8_t, k_buttons> m_pressure;
    // Right x and y, then left x and y, the order the PS2 reports them in.
    std::array<std::uint8_t, 4> m_sticks;

    bool operator==(const s_port&) const = default;
};

// The state of an emulated controller. Either source can be missing.
s_port read(const s_controls& config, const bool* keys, SDL_Gamepad* pad);

}
