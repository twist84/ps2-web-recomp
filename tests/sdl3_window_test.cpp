#include "window.hpp"
#include "ps2/system.hpp"

#include <SDL3/SDL.h>
#include <cstdio>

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
