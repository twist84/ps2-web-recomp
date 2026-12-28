#include "window.hpp"
#include "ps2/system.hpp"
#include "../runtime/src/iop/sio2.hpp"

#include <SDL3/SDL.h>
#include <cstdio>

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

int main()
{
    if (!open_window(false)) { return 1; }
    const int result = run_window([] {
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
        return 0;
    });
    return result || SDL_WasInit(0) != 0;
}
