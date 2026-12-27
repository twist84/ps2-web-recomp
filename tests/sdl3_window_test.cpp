#include "window.hpp"
#include "ps2/system.hpp"
#include "../runtime/src/iop/sio2.hpp"

#include <SDL3/SDL.h>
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

static void press(SDL_Keycode key)
{
    SDL_Event event{};
    event.type = SDL_EVENT_KEY_DOWN;
    event.key.key = key;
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
    press(SDLK_MINUS);
    ps2::g_options.on_vblank();
    if (read(folder / "volume.txt") != "20\n") { return false; }
    press(SDLK_P);
    if (frame_time([] { press(SDLK_P); }) < 190) { return false; }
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
    if (!check_game_folder(folder))
    {
        std::fprintf(stderr, "Game folder check failed\n");
        fs::remove_all(folder, ec);
        return 1;
    }
    if (!open_window({false, false, {folder, "test", 0}})) { return 1; }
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
        if (!joystick || !SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH, true))
        {
            std::fprintf(stderr, "Virtual gamepad button press failed: %s\n", SDL_GetError());
            return 1;
        }
        ps2::g_options.on_vblank();
        if (!check_cross_button(pads, true) ||
            !SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH, false))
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
        SDL_DetachVirtualJoystick(spare);
        if (second) { SDL_DetachVirtualJoystick(second); }
        ps2::g_options.on_vblank();
        if (!check_hotkeys(folder))
        {
            std::fprintf(stderr, "Hotkey check failed\n");
            return 1;
        }
        return 0;
    });
    fs::remove_all(folder, ec);
    return result || SDL_WasInit(0) != 0;
}
