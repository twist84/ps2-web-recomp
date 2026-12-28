#include "controls.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <string_view>
#include <system_error>
#include <utility>

namespace fs = std::filesystem;

namespace controls
{

namespace
{

constexpr const char* k_file = "controls.txt";
// A trigger counts as pressed almost at once and passes on how far. A stick used as a button has to be pushed.
constexpr int k_trigger_pressed = 2000;
constexpr int k_stick_pressed = 16384;

struct s_name
{
    // In the file
    const char* m_id;
    const char* m_name;
};

constexpr std::array<s_name, k_controls> k_names{{
    {"select", "Select"}, {"l3", "L3"}, {"r3", "R3"}, {"start", "Start"},
    {"up", "D-pad up"}, {"right", "D-pad right"}, {"down", "D-pad down"}, {"left", "D-pad left"},
    {"l2", "L2"}, {"r2", "R2"}, {"l1", "L1"}, {"r1", "R1"},
    {"triangle", "Triangle"}, {"circle", "Circle"}, {"cross", "Cross"}, {"square", "Square"},
    {"left-stick-up", "L stick up"}, {"left-stick-down", "L stick down"},
    {"left-stick-left", "L stick left"}, {"left-stick-right", "L stick right"},
    {"right-stick-up", "R stick up"}, {"right-stick-down", "R stick down"},
    {"right-stick-left", "R stick left"}, {"right-stick-right", "R stick right"},
}};

bool is_trigger(int axis) { return axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER; }

std::string pad_id(const s_pad_input& input)
{
    if (!input.m_direction)
    {
        const char* name = SDL_GetGamepadStringForButton(static_cast<SDL_GamepadButton>(input.m_code));
        return name ? name : "";
    }
    const char* name = SDL_GetGamepadStringForAxis(static_cast<SDL_GamepadAxis>(input.m_code));
    if (!name) { return ""; }
    return is_trigger(input.m_code) ? name : (input.m_direction > 0 ? "+" : "-") + std::string(name);
}

bool parse_pad(const std::string& text, s_pad_input& input)
{
    const bool sign = text.starts_with('+') || text.starts_with('-');
    if (!sign)
    {
        const auto button = SDL_GetGamepadButtonFromString(text.c_str());
        input = {0, button};
        if (button != SDL_GAMEPAD_BUTTON_INVALID) { return true; }
    }
    const auto axis = SDL_GetGamepadAxisFromString(text.c_str());
    input = {text.starts_with('-') ? -1 : 1, axis};
    return axis != SDL_GAMEPAD_AXIS_INVALID && is_trigger(axis) != sign;
}

std::string pad_name(const s_pad_input& input, SDL_Gamepad* pad)
{
    if (input.m_direction)
    {
        const bool more = input.m_direction > 0;
        switch (input.m_code)
        {
        case SDL_GAMEPAD_AXIS_LEFTX: return more ? "L stick right" : "L stick left";
        case SDL_GAMEPAD_AXIS_LEFTY: return more ? "L stick down" : "L stick up";
        case SDL_GAMEPAD_AXIS_RIGHTX: return more ? "R stick right" : "R stick left";
        case SDL_GAMEPAD_AXIS_RIGHTY: return more ? "R stick down" : "R stick up";
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: return "L trigger";
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: return "R trigger";
        default: return "?";
        }
    }
    const auto button = static_cast<SDL_GamepadButton>(input.m_code);
    switch (pad ? SDL_GetGamepadButtonLabel(pad, button) : SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN)
    {
    case SDL_GAMEPAD_BUTTON_LABEL_A: return "A";
    case SDL_GAMEPAD_BUTTON_LABEL_B: return "B";
    case SDL_GAMEPAD_BUTTON_LABEL_X: return "X";
    case SDL_GAMEPAD_BUTTON_LABEL_Y: return "Y";
    case SDL_GAMEPAD_BUTTON_LABEL_CROSS: return "Cross";
    case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE: return "Circle";
    case SDL_GAMEPAD_BUTTON_LABEL_SQUARE: return "Square";
    case SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE: return "Triangle";
    default: break;
    }
    switch (button)
    {
    case SDL_GAMEPAD_BUTTON_SOUTH: return "A";
    case SDL_GAMEPAD_BUTTON_EAST: return "B";
    case SDL_GAMEPAD_BUTTON_WEST: return "X";
    case SDL_GAMEPAD_BUTTON_NORTH: return "Y";
    case SDL_GAMEPAD_BUTTON_BACK: return "Back";
    case SDL_GAMEPAD_BUTTON_GUIDE: return "Guide";
    case SDL_GAMEPAD_BUTTON_START: return "Start";
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return "L stick click";
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return "R stick click";
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return "L shoulder";
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return "R shoulder";
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return "D-pad up";
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return "D-pad down";
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return "D-pad left";
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return "D-pad right";
    default: return pad_id(input);
    }
}

void add_name(std::string& names, const std::string& name) { names += (names.empty() ? "" : " / ") + name; }

template <typename t_input>
void bind(s_controls& config, e_control control, const t_input& input, std::vector<t_input> s_binding::* list)
{
    auto& target = config[control].*list;
    auto replaced = std::exchange(target, {input});
    std::erase(replaced, input);
    for (std::size_t i = 0; i < k_controls; ++i)
    {
        if (i == static_cast<std::size_t>(control)) { continue; }
        auto& other = config.m_bindings[i].*list;
        if (std::erase(other, input) && other.empty()) { other = replaced; }
    }
}

// How far an input of a gamepad is pushed, up to 32768.
int pushed(SDL_Gamepad* pad, const s_pad_input& input)
{
    if (!input.m_direction)
    {
        return SDL_GetGamepadButton(pad, static_cast<SDL_GamepadButton>(input.m_code)) ? SDL_JOYSTICK_AXIS_MAX : 0;
    }
    return std::max(0, SDL_GetGamepadAxis(pad, static_cast<SDL_GamepadAxis>(input.m_code)) * input.m_direction);
}

int pushed(SDL_Gamepad* pad, const s_binding& binding)
{
    int most = 0;
    for (const auto& input : binding.m_pad) { most = std::max(most, pushed(pad, input)); }
    return most;
}

bool held(const bool* keys, const s_binding& binding)
{
    return keys && std::any_of(binding.m_keys.begin(), binding.m_keys.end(), [keys](SDL_Scancode key) { return keys[key]; });
}

// The two directions of a stick along one axis, as the PS2 reports it.
std::uint8_t along(int value, bool less, bool more)
{
    if (less != more) { return more ? 0xFF : 0x00; }
    return static_cast<std::uint8_t>((std::clamp(value, -32768, 32767) + 32768) >> 8);
}

}

s_controls defaults()
{
    s_controls config;
    const auto set = [&config](e_control control, std::vector<SDL_Scancode> keys, s_pad_input input)
    {
        config[control] = {std::move(keys), {input}};
    };
    set(e_control::up, {SDL_SCANCODE_UP}, {0, SDL_GAMEPAD_BUTTON_DPAD_UP});
    set(e_control::down, {SDL_SCANCODE_DOWN}, {0, SDL_GAMEPAD_BUTTON_DPAD_DOWN});
    set(e_control::left, {SDL_SCANCODE_LEFT}, {0, SDL_GAMEPAD_BUTTON_DPAD_LEFT});
    set(e_control::right, {SDL_SCANCODE_RIGHT}, {0, SDL_GAMEPAD_BUTTON_DPAD_RIGHT});
    set(e_control::cross, {SDL_SCANCODE_Z}, {0, SDL_GAMEPAD_BUTTON_SOUTH});
    set(e_control::circle, {SDL_SCANCODE_X}, {0, SDL_GAMEPAD_BUTTON_EAST});
    set(e_control::square, {SDL_SCANCODE_A}, {0, SDL_GAMEPAD_BUTTON_WEST});
    set(e_control::triangle, {SDL_SCANCODE_S}, {0, SDL_GAMEPAD_BUTTON_NORTH});
    set(e_control::l1, {SDL_SCANCODE_Q}, {0, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER});
    set(e_control::r1, {SDL_SCANCODE_W}, {0, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER});
    set(e_control::l2, {SDL_SCANCODE_1}, {1, SDL_GAMEPAD_AXIS_LEFT_TRIGGER});
    set(e_control::r2, {SDL_SCANCODE_2}, {1, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER});
    set(e_control::l3, {SDL_SCANCODE_E}, {0, SDL_GAMEPAD_BUTTON_LEFT_STICK});
    set(e_control::r3, {SDL_SCANCODE_R}, {0, SDL_GAMEPAD_BUTTON_RIGHT_STICK});
    set(e_control::start, {SDL_SCANCODE_RETURN}, {0, SDL_GAMEPAD_BUTTON_START});
    set(e_control::select, {SDL_SCANCODE_BACKSPACE}, {0, SDL_GAMEPAD_BUTTON_BACK});
    set(e_control::left_stick_up, {SDL_SCANCODE_I}, {-1, SDL_GAMEPAD_AXIS_LEFTY});
    set(e_control::left_stick_down, {SDL_SCANCODE_K}, {1, SDL_GAMEPAD_AXIS_LEFTY});
    set(e_control::left_stick_left, {SDL_SCANCODE_J}, {-1, SDL_GAMEPAD_AXIS_LEFTX});
    set(e_control::left_stick_right, {SDL_SCANCODE_L}, {1, SDL_GAMEPAD_AXIS_LEFTX});
    set(e_control::right_stick_up, {SDL_SCANCODE_8, SDL_SCANCODE_KP_8}, {-1, SDL_GAMEPAD_AXIS_RIGHTY});
    set(e_control::right_stick_down, {SDL_SCANCODE_5, SDL_SCANCODE_KP_5}, {1, SDL_GAMEPAD_AXIS_RIGHTY});
    set(e_control::right_stick_left, {SDL_SCANCODE_4, SDL_SCANCODE_KP_4}, {-1, SDL_GAMEPAD_AXIS_RIGHTX});
    set(e_control::right_stick_right, {SDL_SCANCODE_6, SDL_SCANCODE_KP_6}, {1, SDL_GAMEPAD_AXIS_RIGHTX});
    return config;
}

fs::path own_file(const fs::path& game) { return game / k_file; }

fs::path shared_file(const fs::path& game) { return game.parent_path() / k_file; }

s_controls for_game(const fs::path& game, std::vector<std::string>& problems)
{
    s_controls config = defaults();
    if (!game.empty() && !load(own_file(game), config, problems)) { load(shared_file(game), config, problems); }
    return config;
}

bool load(const fs::path& path, s_controls& config, std::vector<std::string>& problems)
{
    std::ifstream input(path);
    if (!input) { return false; }
    s_controls loaded;
    int number = 0;
    for (std::string line; std::getline(input, line);)
    {
        ++number;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) { line.pop_back(); }
        if (line.empty() || line.front() == '#') { continue; }
        const auto word = [&line]
        {
            const auto end = std::min(line.find(' '), line.size());
            const auto text = line.substr(0, end);
            line.erase(0, std::min(line.find_first_not_of(' ', end), line.size()));
            return text;
        };
        const auto kind = word();
        bool understood = false;
        if (kind == "deadzone")
        {
            const int percent = SDL_atoi(line.c_str());
            understood = !line.empty() && line.find_first_not_of("0123456789") == std::string::npos && percent <= k_most_deadzone;
            if (understood) { loaded.m_deadzone = percent; }
        }
        else if (kind == "key" || kind == "pad")
        {
            const auto id = word();
            const auto found = std::find_if(k_names.begin(), k_names.end(), [&id](const s_name& name) { return id == name.m_id; });
            // What is left is one name, spaces included.
            if (found != k_names.end())
            {
                auto& binding = loaded.m_bindings[static_cast<std::size_t>(found - k_names.begin())];
                s_pad_input pad;
                const auto key = SDL_GetScancodeFromName(line.c_str());
                understood = kind == "key" ? key != SDL_SCANCODE_UNKNOWN : parse_pad(line, pad);
                if (understood && kind == "key") { binding.m_keys.push_back(key); }
                else if (understood) { binding.m_pad.push_back(pad); }
            }
        }
        if (!understood) { problems.push_back("line " + std::to_string(number) + " is not understood"); }
    }
    config = std::move(loaded);
    return true;
}

bool save(const fs::path& path, const s_controls& config)
{
    auto temporary = path;
    temporary += ".tmp";
    std::ofstream output(temporary);
    output << "# Controls of the native player. A control can have several lines, or none.\n"
              "deadzone " << config.m_deadzone << '\n';
    for (std::size_t i = 0; i < k_controls; ++i)
    {
        const auto& binding = config.m_bindings[i];
        for (const auto key : binding.m_keys) { output << "key " << k_names[i].m_id << ' ' << SDL_GetScancodeName(key) << '\n'; }
        for (const auto& input : binding.m_pad) { output << "pad " << k_names[i].m_id << ' ' << pad_id(input) << '\n'; }
    }
    output.close();
    std::error_code ec;
    if (output.good()) { fs::rename(temporary, path, ec); }
    if (output.good() && !ec) { return true; }
    fs::remove(temporary, ec);
    return false;
}

void bind_key(s_controls& config, e_control control, SDL_Scancode key) { bind(config, control, key, &s_binding::m_keys); }

void bind_pad(s_controls& config, e_control control, const s_pad_input& input) { bind(config, control, input, &s_binding::m_pad); }

bool uses_key(const s_controls& config, SDL_Scancode key)
{
    return key != SDL_SCANCODE_UNKNOWN && std::any_of(config.m_bindings.begin(), config.m_bindings.end(), [key](const auto& binding)
    {
        return std::find(binding.m_keys.begin(), binding.m_keys.end(), key) != binding.m_keys.end();
    });
}

bool is_player_key(SDL_Keycode key)
{
    switch (key)
    {
    case SDLK_F1: case SDLK_F2: case SDLK_F3: case SDLK_F5: case SDLK_F6: case SDLK_F7: case SDLK_F9: case SDLK_F11: case SDLK_F12:
    case SDLK_P: case SDLK_PAUSE: case SDLK_TAB: case SDLK_M:
    case SDLK_ESCAPE: case SDLK_MINUS: case SDLK_KP_MINUS: case SDLK_EQUALS: case SDLK_PLUS: case SDLK_KP_PLUS:
        return true;
    default:
        return false;
    }
}

const char* control_name(e_control control) { return k_names[static_cast<std::size_t>(control)].m_name; }

std::string key_names(const s_binding& binding)
{
    std::string names;
    for (const auto key : binding.m_keys)
    {
        // A binding is a place on the keyboard. What is printed there depends on the layout.
        const std::string_view printed = SDL_GetKeyName(SDL_GetKeyFromScancode(key, SDL_KMOD_NONE, false));
        add_name(names, printed.empty() ? SDL_GetScancodeName(key) : std::string(printed));
    }
    return names;
}

std::string pad_names(const s_binding& binding, SDL_Gamepad* pad)
{
    std::string names;
    for (const auto& input : binding.m_pad) { add_name(names, pad_name(input, pad)); }
    return names;
}

s_port read(const s_controls& config, const bool* keys, SDL_Gamepad* pad)
{
    s_port port;
    port.m_pressure.fill(0xFF);
    port.m_sticks.fill(0x80);
    for (std::size_t i = 0; i < k_buttons; ++i)
    {
        const auto& binding = config.m_bindings[i];
        int pressure = held(keys, binding) ? 0xFF : 0;
        for (const auto& input : binding.m_pad)
        {
            if (!pad) { break; }
            const int value = pushed(pad, input);
            if (input.m_direction && is_trigger(input.m_code))
            {
                if (value > k_trigger_pressed) { pressure = std::max(pressure, std::min(255, value * 255 / 32767)); }
            }
            else if (value >= k_stick_pressed) { pressure = 0xFF; }
        }
        if (!pressure) { continue; }
        port.m_pressed = static_cast<std::uint16_t>(port.m_pressed | 1u << i);
        port.m_pressure[i] = static_cast<std::uint8_t>(pressure);
    }
    const auto stick = [&](e_control up, e_control down, e_control left, e_control right, std::size_t place)
    {
        int x = pad ? pushed(pad, config[right]) - pushed(pad, config[left]) : 0;
        int y = pad ? pushed(pad, config[down]) - pushed(pad, config[up]) : 0;
        if (const double dead = config.m_deadzone * 327.67; dead > 0)
        {
            // Beyond the deadzone the stick starts from its center again, so that small movements stay possible.
            const double distance = std::hypot(x, y);
            const double factor = distance > dead ? (distance - dead) / (32767 - dead) * 32767 / distance : 0;
            x = static_cast<int>(std::lround(x * factor));
            y = static_cast<int>(std::lround(y * factor));
        }
        port.m_sticks[place] = along(x, held(keys, config[left]), held(keys, config[right]));
        port.m_sticks[place + 1] = along(y, held(keys, config[up]), held(keys, config[down]));
    };
    stick(e_control::right_stick_up, e_control::right_stick_down, e_control::right_stick_left, e_control::right_stick_right, 0);
    stick(e_control::left_stick_up, e_control::left_stick_down, e_control::left_stick_left, e_control::left_stick_right, 2);
    return port;
}

}
