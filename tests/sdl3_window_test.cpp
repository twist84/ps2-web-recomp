#include "controls.hpp"
#include "game_menu.hpp"
#include "play_time.hpp"
#include "quick_saves.hpp"
#include "window.hpp"
#include "window_place.hpp"
#include "ps2/system.hpp"
#include "../runtime/src/iop/sio2.hpp"

#include <SDL3/SDL.h>
#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

namespace fs = std::filesystem;

// Poll the emulated digital controller, not merely SDL's open handle.
static bool check_cross_button(int port, bool pressed)
{
    namespace sio2 = ps2::iop::sio2;
    sio2::write(0x1F808268u, 0xCu);
    sio2::write(0x1F808200u, (5u << 18) | (5u << 8) | static_cast<unsigned>(port));
    for (unsigned byte : {1u, 0x42u, 0u, 0u, 0u})
    {
        sio2::write(0x1F808260u, byte);
    }
    const auto lead = sio2::read(0x1F808264u);
    const auto mode = sio2::read(0x1F808264u);
    const auto ack = sio2::read(0x1F808264u);
    (void)sio2::read(0x1F808264u);
    const auto buttons = sio2::read(0x1F808264u);
    return lead == 0xFFu && mode == 0x41u && ack == 0x5Au &&
           ((buttons & 0x40u) == 0u) == pressed;
}

static bool write(const fs::path& path, const std::string& text)
{
    return static_cast<bool>(std::ofstream(path, std::ios::binary) << text);
}

static std::string read(const fs::path& path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

// Quick saves only load into a build with the same code and patches.
static bool check_game_folder(const fs::path& folder)
{
    const auto disc = (folder / "disc.iso").string(), code = (folder / "code.elf").string();
    std::vector<ps2::Patch> patches{{1, 4, 0x100000u, 1u}};
    if (!write(code, "one")) { return false; }
    if (!player::find_game((folder / "other.iso").string(), code, patches).m_folder.empty()) { return false; }
    const auto game = player::find_game(disc, code, patches);
    if (game.m_folder != folder || game.m_name != folder.filename().string() || player::save_problem(game).empty()) { return false; }
    if (!write(player::unfinished_save(game), "state") || !player::keep_save(game) || !player::save_problem(game).empty() ||
        !read(player::quick_save(game)).starts_with("state") || fs::exists(player::unfinished_save(game)))
    {
        return false;
    }
    patches[0].value = 2;
    if (player::save_problem(player::find_game(disc, code, patches)).empty()) { return false; }
    patches[0].value = 1;
    if (!player::save_problem(player::find_game(disc, code, patches)).empty() || !write(code, "two") ||
        player::save_problem(player::find_game(disc, code, patches)).empty() || !write(player::quick_save(game), "cut") ||
        player::save_problem(game).empty())
    {
        return false;
    }
    // Each slot has its own state and picture, and a save without a picture does not keep the last one's.
    if (!write(code, "one") || player::save_problem(game, 2) != "Slot 2 is empty" || player::slot_text(game, 2) != "Slot 2: empty") { return false; }
    std::vector<std::uint32_t> view(640 * 448, 0xff00ff00u);
    player::write_save_picture(game, view, 640, 448, 4.0f / 3.0f);
    if (!write(player::unfinished_save(game), "second") || !player::keep_save(game, 2) || !player::save_problem(game, 2).empty() ||
        !read(player::quick_save(game, 2)).starts_with("second") || read(player::quick_save(game)) != "cut" ||
        player::slot_text(game, 2).size() < 20 || quick_saves::latest(folder) != 2 ||
        (!fs::exists(quick_saves::picture(folder, 2)) && !fs::exists(quick_saves::picture(folder, 2, false))) ||
        !write(player::unfinished_save(game), "again") || !player::keep_save(game, 2) ||
        fs::exists(quick_saves::picture(folder, 2)) || fs::exists(quick_saves::picture(folder, 2, false)))
    {
        return false;
    }
    // A copy of the state in memory ends up as the same kind of save.
    if (!player::write_unfinished(game, {'c', 'o', 'p', 'y'}) || !player::keep_save(game, 3) || !player::save_problem(game, 3).empty() ||
        !read(player::quick_save(game, 3)).starts_with("copy") || !quick_saves::erase(folder, 3))
    {
        return false;
    }
    // What a save replaces can be brought back, and the save itself after that. An empty slot replaces nothing.
    bool replaced = true;
    const auto undo = player::quick_save(game, quick_saves::k_undo);
    if (!write(player::unfinished_save(game), "older") || !player::replace_save(game, 4, replaced) || replaced || fs::exists(undo)) { return false; }
    player::write_save_picture(game, view, 640, 448, 4.0f / 3.0f);
    const auto pictures = [&folder](int slot) { return fs::exists(quick_saves::picture(folder, slot)) + fs::exists(quick_saves::picture(folder, slot, false)); };
    if (!write(player::unfinished_save(game), "newer") || !player::replace_save(game, 4, replaced) || !replaced ||
        !read(player::quick_save(game, 4)).starts_with("newer") || !read(undo).starts_with("older") || pictures(4) != 1 || pictures(quick_saves::k_undo) != 0 ||
        !quick_saves::exchange(folder, quick_saves::k_undo, 4) || !read(player::quick_save(game, 4)).starts_with("older") ||
        !read(undo).starts_with("newer") || pictures(4) != 0 || pictures(quick_saves::k_undo) != 1 || !player::save_problem(game, 4).empty())
    {
        return false;
    }
    write(player::unfinished_save(game), "left by a crash");
    player::forget_undo(game);
    if (fs::exists(undo) || fs::exists(player::unfinished_save(game)) || quick_saves::exchange(folder, quick_saves::k_undo, 4) || !quick_saves::erase(folder, 4)) { return false; }
    // The save from closing is not one of the slots.
    if (player::save_problem(game, quick_saves::k_continue).empty() || !write(player::unfinished_save(game), "closed") ||
        !player::keep_save(game, quick_saves::k_continue) || !player::save_problem(game, quick_saves::k_continue).empty() ||
        !fs::exists(folder / "quick-saves" / "continue.state") || quick_saves::latest(folder) == quick_saves::k_continue)
    {
        return false;
    }
    if (!quick_saves::erase(folder, 2) || fs::exists(player::quick_save(game, 2)) || !fs::exists(player::quick_save(game))) { return false; }
    if (player::read_volume(game) != 100) { return false; }
    player::write_volume(game, 30);
    if (player::read_volume(game) != 30) { return false; }
    std::vector<std::uint32_t> pixels(640 * 448, 0xff0000ffu);
    const auto first = player::write_screenshot(game, pixels, 640, 448, 4.0f / 3.0f);
    const auto second = player::write_screenshot(game, pixels, 512, 448, 4.0f / 3.0f);
    if (first.empty() || second.empty() || first == second || !fs::file_size(folder / "screenshots" / first)) { return false; }
#if SDL_VERSION_ATLEAST(3, 4, 0)
    SDL_Surface* wide = SDL_LoadPNG((folder / "screenshots" / first).string().c_str());
    SDL_Surface* narrow = SDL_LoadPNG((folder / "screenshots" / second).string().c_str());
    Uint8 red = 0, green = 0;
    const bool ok = wide && narrow && wide->w == 640 && wide->h == 480 && narrow->w == 597 && narrow->h == 448 &&
                    SDL_ReadSurfacePixel(wide, 320, 240, &red, &green, nullptr, nullptr) && red == 255 && green == 0;
    SDL_DestroySurface(wide);
    SDL_DestroySurface(narrow);
    if (!ok) { return false; }
#endif
    const auto overlay = player::draw_overlay("Paused\nI");
    return overlay.width > 40 && overlay.width <= 48 && overlay.height > 10 && overlay.height <= 18 &&
           player::draw_overlay("").height == 0;
}

// Files, and changes made in the launcher.
static bool check_controls_file(const fs::path& folder)
{
    using enum controls::e_control;
    const auto game = folder / "game";
    std::error_code ec;
    if (!fs::create_directories(game)) { return false; }
    std::vector<std::string> problems;
    if (controls::for_game(game, problems) != controls::defaults()) { return false; }
    auto shared = controls::defaults();
    shared.m_deadzone = 25;
    // Taking another control's only input swaps the two.
    controls::bind_pad(shared, cross, {0, SDL_GAMEPAD_BUTTON_EAST});
    if (shared[circle].m_pad != std::vector<controls::s_pad_input>{{0, SDL_GAMEPAD_BUTTON_SOUTH}}) { return false; }
    // One of several is just gone from the other.
    controls::bind_key(shared, cross, SDL_SCANCODE_KP_8);
    if (shared[right_stick_up].m_keys != std::vector{SDL_SCANCODE_8} || controls::uses_key(shared, SDL_SCANCODE_Z)) { return false; }
    controls::bind_pad(shared, l2, {-1, SDL_GAMEPAD_AXIS_RIGHTY});
    shared[select] = {};
    if (!controls::save(controls::shared_file(game), shared) || controls::for_game(game, problems) != shared) { return false; }
    auto own = shared;
    own.m_deadzone = 0;
    if (!controls::save(controls::own_file(game), own) || controls::for_game(game, problems) != own || !problems.empty()) { return false; }
    // Every key with a name comes back from it. Return2, which no keyboard has, shares Return's.
    for (int i = 1; i < SDL_SCANCODE_COUNT; ++i)
    {
        const auto key = static_cast<SDL_Scancode>(i);
        const std::string name = SDL_GetScancodeName(key);
        if (!name.empty() && key != SDL_SCANCODE_RETURN2 && SDL_GetScancodeFromName(name.c_str()) != key) { return false; }
    }
    if (!write(controls::own_file(game), "# mine\r\nkey cross Left Shift\r\nkey jump A\nkey circle Nothing\npad l1 +lefttrigger\n"
                                         "pad l1 leftx\npad r1 +leftx\ndeadzone 200\ndeadzone 7\n"))
    {
        return false;
    }
    const auto edited = controls::for_game(game, problems);
    const bool ok = problems.size() == 5 && edited.m_deadzone == 7 && edited[l1].m_pad.empty() && edited[r1].m_pad.size() == 1 &&
                    edited[cross].m_keys == std::vector{SDL_SCANCODE_LSHIFT};
    fs::remove(controls::shared_file(game), ec);
    return ok;
}

// What the controls make of a keyboard and a gamepad.
static bool check_controls_input(SDL_Gamepad* pad, SDL_Joystick* joystick)
{
    using enum controls::e_control;
    const auto bit = [](controls::e_control control) { return 1u << static_cast<unsigned>(control); };
    std::array<bool, SDL_SCANCODE_COUNT> keys{};
    auto set = controls::defaults();
    const auto axis = [&](SDL_GamepadAxis which, int value)
    {
        SDL_SetJoystickVirtualAxis(joystick, which, static_cast<Sint16>(value));
        SDL_UpdateGamepads();
    };
    // The keyboard and a gamepad at rest
    axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, -32768);
    axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, -32768);
    if (controls::read(set, keys.data(), pad) != controls::read(set, nullptr, nullptr)) { return false; }
    keys[SDL_SCANCODE_E] = keys[SDL_SCANCODE_KP_4] = keys[SDL_SCANCODE_I] = true;
    auto port = controls::read(set, keys.data(), nullptr);
    if (port.m_pressed != bit(l3) || port.m_sticks != std::array<std::uint8_t, 4>{0x00, 0x80, 0x80, 0x00}) { return false; }
    keys = {};
    // Drift within the deadzone is gone, and the ends stay where they were.
    axis(SDL_GAMEPAD_AXIS_LEFTX, 3000);
    if (controls::read(set, nullptr, pad).m_sticks[2] != 0x80) { return false; }
    set.m_deadzone = 0;
    if (controls::read(set, nullptr, pad).m_sticks[2] != (3000 + 32768) >> 8) { return false; }
    set.m_deadzone = 10;
    axis(SDL_GAMEPAD_AXIS_LEFTX, 32767);
    if (controls::read(set, nullptr, pad).m_sticks[2] != 0xFF) { return false; }
    axis(SDL_GAMEPAD_AXIS_LEFTX, -32768);
    if (controls::read(set, nullptr, pad).m_sticks[2] != 0x00) { return false; }
    // A stick can press a button, and a trigger passes its pressure on to whatever it drives.
    controls::bind_pad(set, up, {-1, SDL_GAMEPAD_AXIS_LEFTX});
    controls::bind_pad(set, cross, {1, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER});
    axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 0);
    port = controls::read(set, nullptr, pad);
    const auto pressure = port.m_pressure[static_cast<std::size_t>(cross)];
    axis(SDL_GAMEPAD_AXIS_LEFTX, 0);
    axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, -32768);
    return port.m_pressed == (bit(up) | bit(cross)) && port.m_sticks[2] == 0x80 && pressure > 100 && pressure < 150 &&
           controls::read(set, nullptr, pad).m_pressed == 0;
}

// Which buttons reach the game when Start and Select may be meant for the menu
static bool check_menu_buttons()
{
    using enum controls::e_control;
    using game_menu::bit;
    const auto begin = bit(start), choose = bit(select), jump = bit(cross);
    game_menu::c_buttons one;
    // Other buttons are never late. Start is, for a moment.
    if (one.filter(jump, 1000) != jump || one.filter(begin, 1016) || one.filter(begin, 1100) != begin || one.filter(0, 1116)) { return false; }
    // A short press still arrives.
    if (one.filter(begin, 2000) || one.filter(0, 2016) != begin || one.filter(0, 2060) != begin || one.filter(0, 2100) || one.opened()) { return false; }
    // One after the other, and the rest of the press stays hidden.
    if (one.filter(choose, 3000) || one.filter(game_menu::k_open, 3032) || !one.opened() || one.opened() || one.filter(begin, 3500) || one.filter(0, 3600)) { return false; }
    // With more buttons it belongs to the game.
    const auto restart = static_cast<std::uint16_t>(game_menu::k_open | bit(l1) | bit(r1));
    if (one.filter(restart, 4000) != restart || one.opened()) { return false; }
    one.filter(0, 4100);
    one.filter(jump, 4200);
    one.hide();
    if (one.filter(jump, 4300) || one.filter(0, 4400) || one.filter(jump, 4500) != jump) { return false; }

    // A held direction repeats after a while, and what is held at the start does nothing.
    using game_menu::e_move;
    game_menu::c_moves moves;
    const auto rest = controls::read(controls::defaults(), nullptr, nullptr);
    auto held = rest;
    held.m_sticks[3] = 0xFF;
    moves.reset(held);
    if (moves.next(held, 5000) != e_move::none || moves.next(rest, 5010) != e_move::none || moves.next(held, 5020) != e_move::down ||
        moves.next(held, 5400) != e_move::none || moves.next(held, 5420) != e_move::down || moves.next(held, 5440) != e_move::none)
    {
        return false;
    }
    held.m_pressed = jump;
    return moves.next(held, 5450) == e_move::confirm && moves.next(held, 5460) == e_move::none;
}

static bool check_window_place(const fs::path& folder)
{
    using namespace window_place;
    const std::vector<SDL_Rect> screens{{0, 0, 1920, 1040}, {-1280, 0, 1280, 1000}};
    const auto moved = [&screens](SDL_Rect window, SDL_Rect expected)
    {
        const auto place = fit(window, screens);
        return SDL_RectsEqual(&place, &expected);
    };
    // Partly outside or across both screens is fine, out of reach is not.
    if (!moved({-1200, 50, 800, 600}, {-1200, 50, 800, 600}) || !moved({1800, 900, 800, 600}, {1800, 900, 800, 600}) || !moved({-1200, 0, 3000, 900}, {-1200, 0, 3000, 900}) ||
        !moved({3000, 100, 800, 600}, {560, 220, 800, 600}) || !moved({100, -300, 800, 600}, {560, 220, 800, 600}) || !moved({0, 0, 5000, 3000}, {0, 20, 1920, 1000}))
    {
        return false;
    }
    write(folder, {{-1200, 50, 800, 600}, true, false, 133, true});
    const auto place = window_place::read(folder);
    const bool same = place.m_window.x == -1200 && place.m_window.y == 50 && place.m_window.w == 800 && place.m_window.h == 600;
    if (!same || !place.m_maximized || place.m_fullscreen || place.m_aspect != 133 || !place.m_fps) { return false; }
    ::write(file_of(folder), "size x 3\nsize -5 10\nnonsense\n");
    const bool ignored = window_place::read(folder).m_window.w == 0;
    fs::remove(file_of(folder));
    return ignored;
}

static void press(SDL_Keycode key, SDL_Scancode place = SDL_SCANCODE_UNKNOWN)
{
    SDL_Event event{};
    event.type = SDL_EVENT_KEY_DOWN;
    event.key.key = key;
    event.key.scancode = place;
    event.key.down = true;
    SDL_PushEvent(&event);
}

// How long one emulated frame takes while something else happens after 200 ms.
static Uint64 frame_time(const std::function<void()>& later)
{
    std::thread other([&later]
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        later();
    });
    const Uint64 start = SDL_GetTicks();
    ps2::g_options.on_vblank();
    const Uint64 end = SDL_GetTicks();
    other.join();
    return end - start;
}

static bool check_hotkeys(const fs::path& folder)
{
    // A key the game was given does nothing else.
    press(SDLK_MINUS, SDL_SCANCODE_MINUS);
    ps2::g_options.on_vblank();
    if (read(folder / "volume.txt") != "30\n") { return false; }
    press(SDLK_MINUS, SDL_SCANCODE_KP_MINUS);
    ps2::g_options.on_vblank();
    if (read(folder / "volume.txt") != "20\n") { return false; }
    press(SDLK_P);
    if (frame_time([] { press(SDLK_P); }) < 190) { return false; }
    // The menu holds the game.
    press(SDLK_ESCAPE);
    if (frame_time([] { press(SDLK_DOWN); press(SDLK_UP); press(SDLK_KP_ENTER); }) < 190) { return false; }
    press(SDLK_ESCAPE);
    if (frame_time([] { press(SDLK_ESCAPE); }) < 190) { return false; }
    // Closing the window must not wait for the game to go on.
    press(SDLK_P);
    const auto closed = frame_time([]
    {
        SDL_Event event{};
        event.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&event);
    });
    return closed >= 190 && ps2::halted();
}

int main()
{
    std::error_code ec;
    const fs::path folder = fs::temp_directory_path() / ("ps2-window-test-" + std::to_string(SDL_GetPerformanceCounter()));
    if (!fs::create_directories(folder)) { return 1; }
    if (!check_game_folder(folder) || !check_window_place(folder))
    {
        std::fprintf(stderr, "Game folder check failed\n");
        fs::remove_all(folder, ec);
        return 1;
    }
    // The game's own controls, with cross and circle swapped and L1 on a key that also sets the volume
    auto swapped = controls::defaults();
    controls::bind_pad(swapped, controls::e_control::cross, {0, SDL_GAMEPAD_BUTTON_EAST});
    controls::bind_key(swapped, controls::e_control::l1, SDL_SCANCODE_MINUS);
    if (!check_controls_file(folder) || !controls::save(controls::own_file(folder), swapped))
    {
        std::fprintf(stderr, "Controls file check failed\n");
        fs::remove_all(folder, ec);
        return 1;
    }
    if (!open_window({false, false, {folder, "test", 0}, 0, {}, false, false})) { return 1; }
    const int result = run_window([&folder] {
        int count = 0;
        SDL_Window **windows = SDL_GetWindows(&count);
        SDL_Renderer *renderer = count == 1 ? SDL_GetRenderer(windows[0]) : nullptr;
        SDL_free(windows);
        if (!renderer)
        {
            std::fprintf(stderr, "Expected one SDL window with a fallback renderer\n");
            return 1;
        }
        if (!test_window_audio_queue())
        {
            std::fprintf(stderr, "SDL audio queue qualification failed: %s\n", SDL_GetError());
            return 1;
        }
        ps2::iop::sio2::reset();
        int pads = 0;
        SDL_free(SDL_GetGamepads(&pads));
        if (pads >= 2)
        {
            // Both emulated ports are occupied by physical controllers.
            ps2::g_options.on_vblank();
            return 0;
        }
        SDL_VirtualJoystickDesc desc{};
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        const auto id = SDL_AttachVirtualJoystick(&desc);
        if (!id)
        {
            std::fprintf(stderr, "Virtual gamepad unavailable: %s\n", SDL_GetError());
            return 1;
        }
        ps2::g_options.on_vblank();
        SDL_Gamepad *pad = SDL_GetGamepadFromID(id);
        SDL_Joystick *joystick = pad ? SDL_GetGamepadJoystick(pad) : nullptr;
        if (!joystick || !SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST, true))
        {
            std::fprintf(stderr, "Virtual gamepad button press failed: %s\n", SDL_GetError());
            return 1;
        }
        ps2::g_options.on_vblank();
        if (!check_cross_button(pads, true) ||
            !SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST, false))
        {
            std::fprintf(stderr, "Guest controller press failed\n");
            return 1;
        }
        ps2::g_options.on_vblank();
        if (!check_cross_button(pads, false))
        {
            std::fprintf(stderr, "Guest controller release failed\n");
            return 1;
        }
        // The pad opens the menu, and the button that closes it does not reach the game.
        const auto button = [joystick](SDL_GamepadButton which, bool down) { SDL_SetJoystickVirtualButton(joystick, which, down); };
        button(SDL_GAMEPAD_BUTTON_START, true);
        button(SDL_GAMEPAD_BUTTON_BACK, true);
        const auto held = frame_time([&button]
        {
            button(SDL_GAMEPAD_BUTTON_START, false);
            button(SDL_GAMEPAD_BUTTON_BACK, false);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            button(SDL_GAMEPAD_BUTTON_EAST, true);
        });
        ps2::g_options.on_vblank();
        const bool hidden = check_cross_button(pads, false);
        button(SDL_GAMEPAD_BUTTON_EAST, false);
        ps2::g_options.on_vblank();
        if (!check_menu_buttons() || held < 290 || !hidden)
        {
            std::fprintf(stderr, "Menu check failed\n");
            return 1;
        }
        if (!check_controls_input(pad, joystick))
        {
            std::fprintf(stderr, "Controls check failed\n");
            return 1;
        }
        // Occupy both ports and leave one controller waiting for a free slot.
        const auto second = pads == 0 ? SDL_AttachVirtualJoystick(&desc) : 0;
        const auto spare = SDL_AttachVirtualJoystick(&desc);
        ps2::g_options.on_vblank();
        if (!spare || (pads == 0 && (!second || !SDL_GetGamepadFromID(second))) ||
            SDL_GetGamepadFromID(spare) || !SDL_GetGamepadFromID(id) || !SDL_DetachVirtualJoystick(id))
        {
            std::fprintf(stderr, "Gamepad hotplug failed: %s\n", SDL_GetError());
            return 1;
        }
        ps2::g_options.on_vblank();
        if (SDL_GetGamepadFromID(id) || !SDL_GetGamepadFromID(spare) ||
            (second && !SDL_GetGamepadFromID(second)))
        {
            std::fprintf(stderr, "Waiting gamepad did not take the free port\n");
            return 1;
        }
        // A gamepad that nobody touched may go. One that plays holds the game until it is back.
        SDL_Joystick* playing = SDL_GetGamepadJoystick(SDL_GetGamepadFromID(spare));
        SDL_SetJoystickVirtualButton(playing, SDL_GAMEPAD_BUTTON_EAST, true);
        ps2::g_options.on_vblank();
        SDL_DetachVirtualJoystick(spare);
        SDL_JoystickID returned = 0;
        const auto away = frame_time([&] { returned = SDL_AttachVirtualJoystick(&desc); });
        SDL_DetachVirtualJoystick(returned);
        const auto refused = frame_time([] { press(SDLK_P); });
        if (away < 190 || refused < 190 || !returned)
        {
            std::fprintf(stderr, "A lost gamepad did not hold the game\n");
            return 1;
        }
        if (second) { SDL_DetachVirtualJoystick(second); }
        ps2::g_options.on_vblank();
        if (play_time::read(folder).m_last == 0)
        {
            std::fprintf(stderr, "Play time was not written\n");
            return 1;
        }
        if (!check_hotkeys(folder))
        {
            std::fprintf(stderr, "Hotkey check failed\n");
            return 1;
        }
        return 0;
    });
    const bool placed = window_place::read(folder).m_window.w > 0;
    if (!placed) { std::fprintf(stderr, "The window's place was not kept\n"); }
    fs::remove_all(folder, ec);
    return result || !placed || SDL_WasInit(0) != 0;
}
