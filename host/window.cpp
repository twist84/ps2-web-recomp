#include "window.hpp"

#include "ps2/state_request.hpp"
#include "ps2/system.hpp"
#include "ps2/video.hpp"
#ifdef PS2_SDL_GPU
#include "../runtime/src/gs/gpu/gpu.hpp"
#endif

#include <SDL3/SDL.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <SDL3/SDL_metal.h>
#include <mach/mach.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

enum Button : std::uint16_t {
    kSelect = 1u << 0, kL3 = 1u << 1, kR3 = 1u << 2, kStart = 1u << 3,
    kUp = 1u << 4, kRight = 1u << 5, kDown = 1u << 6, kLeft = 1u << 7,
    kL2 = 1u << 8, kR2 = 1u << 9, kL1 = 1u << 10, kR1 = 1u << 11,
    kTriangle = 1u << 12, kCircle = 1u << 13, kCross = 1u << 14, kSquare = 1u << 15,
};

struct KeyBinding {
    SDL_Scancode key;
    std::uint16_t button;
};

constexpr KeyBinding kKeys[] = {
    {SDL_SCANCODE_UP, kUp},         {SDL_SCANCODE_DOWN, kDown},     {SDL_SCANCODE_LEFT, kLeft},
    {SDL_SCANCODE_RIGHT, kRight},   {SDL_SCANCODE_Z, kCross},       {SDL_SCANCODE_X, kCircle},
    {SDL_SCANCODE_A, kSquare},      {SDL_SCANCODE_S, kTriangle},    {SDL_SCANCODE_Q, kL1},
    {SDL_SCANCODE_W, kR1},          {SDL_SCANCODE_1, kL2},          {SDL_SCANCODE_2, kR2},
    {SDL_SCANCODE_RETURN, kStart},  {SDL_SCANCODE_BACKSPACE, kSelect},
};

struct PadBinding {
    SDL_GamepadButton button;
    std::uint16_t mask;
};

constexpr PadBinding kPadButtons[] = {
    {SDL_GAMEPAD_BUTTON_SOUTH, kCross},          {SDL_GAMEPAD_BUTTON_EAST, kCircle},
    {SDL_GAMEPAD_BUTTON_WEST, kSquare},         {SDL_GAMEPAD_BUTTON_NORTH, kTriangle},
    {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, kL1},  {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, kR1},
    {SDL_GAMEPAD_BUTTON_LEFT_STICK, kL3},     {SDL_GAMEPAD_BUTTON_RIGHT_STICK, kR3},
    {SDL_GAMEPAD_BUTTON_BACK, kSelect},      {SDL_GAMEPAD_BUTTON_START, kStart},
    {SDL_GAMEPAD_BUTTON_DPAD_UP, kUp},       {SDL_GAMEPAD_BUTTON_DPAD_DOWN, kDown},
    {SDL_GAMEPAD_BUTTON_DPAD_LEFT, kLeft},   {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, kRight},
};

SDL_Window *g_window = nullptr;
SDL_Renderer *g_renderer = nullptr;
SDL_Texture *g_texture = nullptr;
SDL_AudioStream *g_audio = nullptr;
#ifdef __APPLE__
SDL_MetalView g_metal_view = nullptr;
#endif
// the keyboard drives the first controller port along with the first game controller, a second one is player 2
SDL_Gamepad *g_pads[2] = {};
std::uint32_t g_tex_w = 0, g_tex_h = 0;
std::uint64_t g_last = 0;
std::atomic<bool> g_audio_stalled{false};
std::vector<std::uint32_t> g_pixels;
bool g_gpu_present = false;

constexpr Uint64 kMessageMs = 2000;
constexpr const char *kHelp =
    "F1    Show or hide this list\n"
    "F3    Performance in the title bar\n"
    "F5    Quick save\n"
    "F9    Quick load\n"
    "F11   Fullscreen\n"
    "F12   Screenshot\n"
    "P     Pause\n"
    "Tab   Fast-forward while held\n"
    "- +   Volume\n"
    "M     Mute";

s_window_options g_window_options;
std::mutex g_message_mutex;
std::string g_message;
Uint64 g_message_until = 0;
std::string g_overlay_text;
bool g_help = false, g_stats = false, g_muted = false, g_redraw = false, g_unfocused_pause = false;
std::atomic<bool> g_reload_pads{false};
int g_volume = 100;
std::thread g_screenshot;
// How many frames a held game may still run. A save or load that was asked for happens between two.
std::atomic<int> g_steps{0};
std::atomic<bool> g_paused{false}, g_fast{false}, g_closing{false}, g_restart_stats{false};

// From any thread.
void show_message(const std::string &text) {
    const std::lock_guard<std::mutex> lock(g_message_mutex);
    g_message = text;
    g_message_until = SDL_GetTicks() + kMessageMs;
}

// Brings the text on the picture up to date and tells whether it changed.
bool refresh_overlay() {
    std::string text;
    if (g_help) text = kHelp;
    else {
        const std::lock_guard<std::mutex> lock(g_message_mutex);
        if (SDL_GetTicks() < g_message_until) text = g_message;
        if (const char *state = g_paused ? "Paused" : g_fast ? "Fast-forward" : nullptr) text += (text.empty() ? "" : "\n") + std::string(state);
    }
    if (text == g_overlay_text) return false;
    g_overlay_text = text;
    if (g_gpu_present) ps2::set_overlay(player::draw_overlay(text));
    return true;
}

void pause_game(bool paused) {
    if (paused == g_paused) return;
    g_paused = paused;
    g_unfocused_pause = false;
    if (!paused) g_restart_stats = true;
}

// Keeps the emulation thread between two frames.
bool held() {
    if (!g_paused || g_closing) return false;
    if (g_steps == 0) return true;
    --g_steps;
    return false;
}

void quick_state(bool loading) {
    const player::s_game &game = g_window_options.m_game;
    if (game.m_folder.empty()) return show_message("Quick saves need a game folder");
    if (loading)
        if (const std::string problem = player::save_problem(game); !problem.empty()) return show_message(problem);
    static std::string path;
    static std::atomic<bool> busy{false};
    if (busy.exchange(true)) return;
    path = (loading ? player::quick_save(game) : player::unfinished_save(game)).string();
    const bool asked = ps2::request_state_operation(loading, path.c_str(), [](bool load, bool success) {
        if (!load) success = success && player::keep_save(g_window_options.m_game);
        // the snapshot brings back the buttons that were held when it was taken
        if (load) g_reload_pads = true;
        show_message(success ? (load ? "State loaded" : "State saved") : (load ? "Could not load the state" : "Could not save the state"));
        busy = false;
    });
    if (!asked) busy = false;
    // two frames after a load, as interlaced fields are shown in pairs
    else if (g_paused) g_steps = loading ? 2 : 1;
}

void set_volume(int volume, bool muted) {
    if (!g_audio) return show_message("No sound device");
    g_volume = std::clamp(volume, 0, 100);
    g_muted = muted;
    // squared, so that equal steps sound about equal
    const float level = static_cast<float>(g_volume) / 100.0f;
    SDL_SetAudioStreamGain(g_audio, g_muted ? 0.0f : level * level);
    show_message(g_muted ? "Muted" : "Volume " + std::to_string(g_volume) + "%");
}

void change_volume(int step) {
    set_volume(g_volume + step, false);
    if (g_audio) player::write_volume(g_window_options.m_game, g_volume);
}

void take_screenshot() {
    if (g_window_options.m_game.m_folder.empty()) return show_message("Screenshots need a game folder");
    std::vector<std::uint32_t> pixels;
    std::uint32_t width = 0, height = 0;
    if (g_gpu_present) {
        if (!ps2::capture_frame(pixels, width, height)) return show_message("Nothing to capture yet");
    } else {
        if (!g_texture || g_pixels.size() != static_cast<std::size_t>(g_tex_w) * g_tex_h) return show_message("Nothing to capture yet");
        pixels = g_pixels;
        width = g_tex_w;
        height = g_tex_h;
    }
    // Compressing takes several frames' time.
    if (g_screenshot.joinable()) g_screenshot.join();
    g_screenshot = std::thread([pixels = std::move(pixels), width, height]() mutable {
        const std::string name = player::write_screenshot(g_window_options.m_game, pixels, width, height, ps2::g_options.display_aspect());
        show_message(name.empty() ? "Could not save the screenshot" : "Screenshot saved");
    });
}

void name_window() {
    const std::string &name = g_window_options.m_game.m_name;
    SDL_SetWindowTitle(g_window, name.empty() ? "PS2 Web Recomp" : (name + " - PS2 Web Recomp").c_str());
}

void press_hotkey(const SDL_KeyboardEvent &key) {
    if (key.mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)) return;
    if (key.key == SDLK_MINUS || key.key == SDLK_KP_MINUS) return change_volume(-10);
    if (key.key == SDLK_EQUALS || key.key == SDLK_PLUS || key.key == SDLK_KP_PLUS) return change_volume(10);
    if (key.repeat) return;
    switch (key.key) {
    case SDLK_F1: g_help = !g_help; break;
    case SDLK_F3:
        g_stats = !g_stats;
        g_restart_stats = true;
        if (!g_stats) name_window();
        show_message(g_stats ? "Performance in the title bar" : "Performance off");
        break;
    case SDLK_F5: quick_state(false); break;
    case SDLK_F9: quick_state(true); break;
    case SDLK_F11:
        if (!SDL_SetWindowFullscreen(g_window, !(SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN)))
            std::fprintf(stderr, "SDL fullscreen: %s\n", SDL_GetError());
        break;
    case SDLK_F12: take_screenshot(); break;
    case SDLK_P:
    case SDLK_PAUSE: pause_game(!g_paused); break;
    case SDLK_M: set_volume(g_volume, !g_muted); break;
    default: break;
    }
}

bool create_renderer() {
    g_renderer = SDL_CreateRenderer(g_window, nullptr);
    if (!g_renderer) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    return true;
}

bool attach_gpu() {
    if (std::getenv("PS2_SDL_RENDERER")) return false;
#ifdef PS2_SDL_GPU
    return ps2::gs::gpu::attach_sdl_window(g_window);
#else
    ps2::WindowTarget target;
    int w = 0, h = 0;
    if (!SDL_GetWindowSizeInPixels(g_window, &w, &h) || w <= 0 || h <= 0)
    {
        return false;
    }
    target.width = static_cast<std::uint32_t>(w);
    target.height = static_cast<std::uint32_t>(h);
#ifdef __APPLE__
    g_metal_view = SDL_Metal_CreateView(g_window);
    if (!g_metal_view) { return false; }
    target.kind = ps2::WindowTarget::Metal;
    target.surface = SDL_Metal_GetLayer(g_metal_view);
    if (target.surface && ps2::attach_window(target)) { return true; }
    SDL_Metal_DestroyView(g_metal_view);
    g_metal_view = nullptr;
    return false;
#else
    const auto props = SDL_GetWindowProperties(g_window);
#ifdef _WIN32
    target.kind = ps2::WindowTarget::Win32;
    target.display = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_INSTANCE_POINTER, nullptr);
    target.window = reinterpret_cast<std::uintptr_t>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    return target.display && target.window && ps2::attach_window(target);
#else
    target.display = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr);
    if (target.display)
    {
        target.kind = ps2::WindowTarget::Wayland;
        target.surface = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr);
        return target.surface && ps2::attach_window(target);
    }
    target.kind = ps2::WindowTarget::X11;
    target.display = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
    target.window = static_cast<std::uint64_t>(SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
    return target.display && target.window && ps2::attach_window(target);
#endif
#endif
#endif
}

std::uint8_t axis(SDL_Gamepad *pad, SDL_GamepadAxis a) {
    const int v = SDL_GetGamepadAxis(pad, a);
    return static_cast<std::uint8_t>(std::clamp((v + 32768) >> 8, 0, 255));
}

void rumble(int port) {
    static double last_strong[2] = {};
    static bool last_weak[2] = {};
    static Uint64 sent[2] = {};
    SDL_Gamepad *pad = g_pads[port];
    if (!pad) return;
    const std::uint16_t motors = g_paused ? std::uint16_t{0} : ps2::pad_rumble(port);
    const double strong = (motors >> 8) < 16 ? 0.0 : std::sqrt((motors >> 8) / 255.0);
    const bool weak = motors & 1u;
    const Uint64 now = SDL_GetTicks();
    if (std::fabs(strong - last_strong[port]) <= 0.08 && weak == last_weak[port] && (!(strong > 0.0 || weak) || now - sent[port] < 100)) return;
    last_strong[port] = strong;
    last_weak[port] = weak;
    sent[port] = now;
    SDL_RumbleGamepad(pad, static_cast<Uint16>(strong * 65535.0), weak ? 0xFFFF : 0, strong > 0.0 || weak ? 200 : 0);
}

// a new controller takes the first free port, the second one plugs in player 2
void open_pad(SDL_JoystickID id) {
    for (SDL_Gamepad *pad : g_pads)
        if (pad && SDL_GetGamepadID(pad) == id) return;
    for (int port = 0; port < 2; ++port)
        if (!g_pads[port]) {
            g_pads[port] = SDL_OpenGamepad(id);
            return;
        }
}

void fill_free_ports()
{
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    for (int i = 0; i < count && (!g_pads[0] || !g_pads[1]); ++i)
    {
        open_pad(ids[i]);
    }
    SDL_free(ids);
}

void poll_port(int port) {
    static bool plugged[2] = {};
    SDL_Gamepad *pad = g_pads[port];
    if (port > 0 && plugged[port] != (pad != nullptr)) {
        plugged[port] = pad != nullptr;
        ps2::set_pad_connected(port, plugged[port]);
    }
    std::uint16_t pressed = 0;
    std::uint8_t l2 = 0xFF, r2 = 0xFF;
    std::uint8_t lx = 0x80, ly = 0x80, rx = 0x80, ry = 0x80;
    if (port == 0) {
        const bool *keys = SDL_GetKeyboardState(nullptr);
        for (const KeyBinding &b : kKeys)
            if (keys[b.key]) pressed |= b.button;
        if (keys[SDL_SCANCODE_J]) lx = 0x00;
        if (keys[SDL_SCANCODE_L]) lx = 0xFF;
        if (keys[SDL_SCANCODE_I]) ly = 0x00;
        if (keys[SDL_SCANCODE_K]) ly = 0xFF;
        if (keys[SDL_SCANCODE_4] || keys[SDL_SCANCODE_KP_4]) rx = 0x00;
        if (keys[SDL_SCANCODE_6] || keys[SDL_SCANCODE_KP_6]) rx = 0xFF;
        if (keys[SDL_SCANCODE_8] || keys[SDL_SCANCODE_KP_8]) ry = 0x00;
        if (keys[SDL_SCANCODE_5] || keys[SDL_SCANCODE_KP_5]) ry = 0xFF;
    }
    if (pad) {
        for (const PadBinding &b : kPadButtons)
            if (SDL_GetGamepadButton(pad, b.button)) pressed |= b.mask;
        const auto trigger = [&](SDL_GamepadAxis a, std::uint16_t bit, std::uint8_t &pressure) {
            const int v = SDL_GetGamepadAxis(pad, a);
            if (v <= 2000 || (pressed & bit)) return;
            pressed |= bit;
            pressure = static_cast<std::uint8_t>(std::max(1, v * 255 / 32767));
        };
        trigger(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, kL2, l2);
        trigger(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, kR2, r2);
        if (lx == 0x80) lx = axis(pad, SDL_GAMEPAD_AXIS_LEFTX);
        if (ly == 0x80) ly = axis(pad, SDL_GAMEPAD_AXIS_LEFTY);
        if (rx == 0x80) rx = axis(pad, SDL_GAMEPAD_AXIS_RIGHTX);
        if (ry == 0x80) ry = axis(pad, SDL_GAMEPAD_AXIS_RIGHTY);
    }
    rumble(port);
    static std::uint64_t last[2] = {~0ull, ~0ull};
    if (port == 0 && g_reload_pads.exchange(false)) last[0] = last[1] = ~0ull;
    const std::uint64_t state = pressed | (static_cast<std::uint64_t>(rx) << 16) | (static_cast<std::uint64_t>(ry) << 24) | (static_cast<std::uint64_t>(lx) << 32) |
                                (static_cast<std::uint64_t>(ly) << 40) | (static_cast<std::uint64_t>(l2) << 48) | (static_cast<std::uint64_t>(r2) << 56);
    if (state == last[port]) return;
    last[port] = state;
    ps2::set_pad_pressure(8, l2, port);
    ps2::set_pad_pressure(9, r2, port);
    ps2::set_pad_buttons(pressed, port);
    ps2::set_pad_axis(0, rx, port);
    ps2::set_pad_axis(1, ry, port);
    ps2::set_pad_axis(2, lx, port);
    ps2::set_pad_axis(3, ly, port);
}

void poll() {
    bool refresh_pads = false;
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_EVENT_QUIT) {
            ps2::halt("window closed");
            g_closing = true;
        }
        if (e.type == SDL_EVENT_KEY_DOWN) press_hotkey(e.key);
        if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST && g_window_options.m_pause_unfocused && !g_paused) {
            pause_game(true);
            g_unfocused_pause = true;
        }
        if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED && g_unfocused_pause) pause_game(false);
        if (e.type == SDL_EVENT_WINDOW_EXPOSED || e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) g_redraw = true;
        if (e.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN) { SDL_HideCursor(); }
        if (e.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN) { SDL_ShowCursor(); }
        if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED && g_gpu_present &&
            e.window.data1 > 0 && e.window.data2 > 0)
        {
            ps2::resize_window(static_cast<std::uint32_t>(e.window.data1), static_cast<std::uint32_t>(e.window.data2));
        }
        if (e.type == SDL_EVENT_GAMEPAD_ADDED) { refresh_pads = true; }
        if (e.type == SDL_EVENT_GAMEPAD_REMOVED)
            for (SDL_Gamepad *&pad : g_pads)
                if (pad && e.gdevice.which == SDL_GetGamepadID(pad)) {
                    SDL_CloseGamepad(pad);
                    pad = nullptr;
                    refresh_pads = true;
                }
    }
    if (refresh_pads) { fill_free_ports(); }
    const bool fast = SDL_GetKeyboardState(nullptr)[SDL_SCANCODE_TAB] && !(SDL_GetModState() & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI));
    if (fast != g_fast) g_fast = fast;
    poll_port(0);
    poll_port(1);
}

void draw_texture() {
    SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 255);
    SDL_RenderClear(g_renderer);
    SDL_RenderTexture(g_renderer, g_texture, nullptr, nullptr);
    if (!g_overlay_text.empty()) {
        // the box of the GPU presenter's shader, in the picture's own pixels
        const auto lines = static_cast<float>(1 + std::count(g_overlay_text.begin(), g_overlay_text.end(), '\n'));
        std::size_t columns = 0;
        for (std::size_t at = 0; at <= g_overlay_text.size();) {
            const std::size_t end = std::min(g_overlay_text.find('\n', at), g_overlay_text.size());
            columns = std::max(columns, end - at);
            at = end + 1;
        }
        const SDL_FRect box{8.0f, 8.0f, static_cast<float>(columns) * 8.0f + 10.0f, lines * 10.0f + 8.0f};
        SDL_SetRenderDrawBlendMode(g_renderer, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 192);
        SDL_RenderFillRect(g_renderer, &box);
        SDL_SetRenderDrawColor(g_renderer, 255, 255, 255, 255);
        player::draw_lines(g_renderer, g_overlay_text, 13.0f, 13.0f);
    }
    SDL_RenderPresent(g_renderer);
}

// While the game stands still: a message that came or went, or a window that needs painting.
void redraw() {
    if (!refresh_overlay() && !g_redraw) return;
    g_redraw = false;
    if (g_gpu_present) ps2::present_again();
    else if (g_texture) draw_texture();
}

void show_pixels(const std::uint32_t *rgba, std::uint32_t w, std::uint32_t h) {
    if (w != g_tex_w || h != g_tex_h) {
        if (g_texture) SDL_DestroyTexture(g_texture);
        g_texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, static_cast<int>(w), static_cast<int>(h));
        if (!g_texture) { g_tex_w = g_tex_h = 0; return; }
        SDL_SetTextureScaleMode(g_texture, SDL_SCALEMODE_LINEAR);
        SDL_SetRenderLogicalPresentation(g_renderer, static_cast<int>(w), static_cast<int>(static_cast<float>(w) / ps2::g_options.display_aspect() + 0.5f), SDL_LOGICAL_PRESENTATION_LETTERBOX);
        g_tex_w = w;
        g_tex_h = h;
    }
    SDL_UpdateTexture(g_texture, nullptr, rgba, static_cast<int>(w * 4));
    if (rgba != g_pixels.data()) g_pixels.assign(rgba, rgba + static_cast<std::size_t>(w) * h);
    draw_texture();
}

void present() {
    if (g_gpu_present) {
        ps2::present_frame();
        return;
    }
    std::uint32_t w = 0, h = 0;
    if (ps2::display_frame(g_pixels, w, h)) show_pixels(g_pixels.data(), w, h);
}

constexpr int kAudioBytesPerMs = 48 * 4;

std::atomic<double> g_paced_ms{0.0};

struct PaceTimer {
    std::uint64_t start = SDL_GetPerformanceCounter();
    ~PaceTimer() {
        const double ms = static_cast<double>(SDL_GetPerformanceCounter() - start) * 1000.0 / static_cast<double>(SDL_GetPerformanceFrequency());
        g_paced_ms.store(g_paced_ms.load() + ms);
    }
};

void pace() {
    const PaceTimer timer;
    if (g_fast) {
        g_last = 0;
        return;
    }
    if (g_audio)
    {
        // A stalled device must not block the emulation thread during shutdown.
        constexpr int limit = 80 * kAudioBytesPerMs;
        int queued = SDL_GetAudioStreamQueued(g_audio);
        if (queued > limit && !g_audio_stalled)
        {
            const Uint64 start = SDL_GetTicks();
            for (; queued > limit && SDL_GetTicks() - start < 250; )
            {
                SDL_Delay(1);
                queued = SDL_GetAudioStreamQueued(g_audio);
            }
        }
        const bool stalled = queued < 0 || queued > limit;
        if (stalled != g_audio_stalled)
        {
            g_audio_stalled = stalled;
            g_last = 0;
            std::fprintf(stderr, "[window] pacing with %s\n", stalled ? "system clock" : "audio device");
        }
        if (!stalled) { return; }
    }
    const std::uint64_t frequency = SDL_GetPerformanceFrequency();
    const std::uint64_t period = frequency / (ps2::g_options.pal ? 50 : 60);
    const std::uint64_t now = SDL_GetPerformanceCounter();
    if (g_last && now - g_last < period) {
        SDL_Delay(static_cast<Uint32>((period - (now - g_last)) * 1000 / frequency));
        g_last += period;
    } else {
        g_last = now;
    }
}

double process_cpu_seconds() {
#ifdef _WIN32
    FILETIME creation{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user)) return 0.0;
    ULARGE_INTEGER kernel_ticks{}, user_ticks{};
    kernel_ticks.LowPart = kernel.dwLowDateTime;
    kernel_ticks.HighPart = kernel.dwHighDateTime;
    user_ticks.LowPart = user.dwLowDateTime;
    user_ticks.HighPart = user.dwHighDateTime;
    return static_cast<double>(kernel_ticks.QuadPart + user_ticks.QuadPart) / 10000000.0;
#else
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) + static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
#endif
}

double resident_mb() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS counters{};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, static_cast<DWORD>(sizeof(counters)))) return 0.0;
    return static_cast<double>(counters.WorkingSetSize) / (1024.0 * 1024.0);
#elif defined(__APPLE__)
    mach_task_basic_info_data_t task{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&task), &count) != KERN_SUCCESS) return 0.0;
    return static_cast<double>(task.resident_size) / (1024.0 * 1024.0);
#else
    long pages = 0, resident = 0;
    if (std::FILE *f = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(f, "%ld %ld", &pages, &resident) != 2) resident = 0;
        std::fclose(f);
    }
    return static_cast<double>(resident) * static_cast<double>(sysconf(_SC_PAGESIZE)) / (1024.0 * 1024.0);
#endif
}

void show_speed() {
    static std::uint64_t start = 0, frames = 0, emulated_start = 0;
    static double cpu_start = 0.0, gpu_start = 0.0, emu_start = 0.0, vu_start = 0.0, gs_start = 0.0;
    static std::uint64_t interpreted_start = 0;
#ifdef PS2_SDL_GPU
    static double host_start_ms = -1.0;
#endif
    if (!g_stats) return;
    if (g_restart_stats.exchange(false)) start = frames = 0;
    const auto emu_idle = [] { return ps2::thread_waited_ms(0) + g_paced_ms.load(); };
    const std::uint64_t now = SDL_GetPerformanceCounter();
    const std::uint64_t emulated = ps2::frames_run();
    if (!start) {
        start = now;
        emulated_start = emulated;
        cpu_start = process_cpu_seconds();
        gpu_start = ps2::gpu_busy_ms();
#ifdef PS2_SDL_GPU
        host_start_ms = ps2::gs::gpu::host_api_ms();
#endif
        emu_start = emu_idle();
        vu_start = ps2::vu_thread_idle_ms();
        gs_start = ps2::thread_waited_ms(2);
        interpreted_start = ps2::vu1_interpreted_calls();
    }
    ++frames;
    const double seconds = static_cast<double>(now - start) / static_cast<double>(SDL_GetPerformanceFrequency());
    if (seconds < 1.0) return;
    const double cpu = process_cpu_seconds(), gpu = ps2::gpu_busy_ms(), emu = emu_idle(), vu = ps2::vu_thread_idle_ms(), gs = ps2::thread_waited_ms(2);
    const std::uint64_t interpreted = ps2::vu1_interpreted_calls();
    // Fast-forward draws only some of the frames, and loading a state goes back in time.
    const std::uint64_t ran = emulated > emulated_start ? emulated - emulated_start : 0;
    char title[320];
    char gpu_usage[32] = "n/a";
    if (gpu > 0.0 && gpu >= gpu_start)
    {
        std::snprintf(gpu_usage, sizeof gpu_usage, "%.0f%%", (gpu - gpu_start) / (seconds * 10.0));
    }
    const double queued = g_audio ? SDL_GetAudioStreamQueued(g_audio) / static_cast<double>(kAudioBytesPerMs) : 0.0;
    const std::string &name = g_window_options.m_game.m_name;
    std::snprintf(title, sizeof title, "%.64s  %.1f fps  CPU %.0f%%  GPU %s  idle emu %.0f%% vu %.0f%% gs %.0f%%  RAM %.0f MB  audio %.0f ms",
                  name.empty() ? "PS2 Web Recomp" : name.c_str(), static_cast<double>(ran) / seconds, (cpu - cpu_start) / seconds * 100.0, gpu_usage,
                  (emu - emu_start) / (seconds * 10.0), (vu - vu_start) / (seconds * 10.0), (gs - gs_start) / (seconds * 10.0), resident_mb(), queued);
    if (interpreted > interpreted_start) {
        const std::size_t used = std::strlen(title);
        std::snprintf(title + used, sizeof title - used, "  vu1 interpreted %.0f/s", static_cast<double>(interpreted - interpreted_start) / seconds);
    }
#ifdef PS2_SDL_GPU
    const double host_ms = ps2::gs::gpu::host_api_ms();
    if (host_start_ms >= 0.0 && host_ms >= host_start_ms)
    {
        const std::size_t used = std::strlen(title);
        std::snprintf(title + used, sizeof title - used, "  GPU host %.2f ms/frame",
                      (host_ms - host_start_ms) / static_cast<double>(frames));
    }
    host_start_ms = host_ms;
#endif
    SDL_SetWindowTitle(g_window, title);
    start = now;
    frames = 0;
    emulated_start = emulated;
    emu_start = emu;
    vu_start = vu;
    gs_start = gs;
    interpreted_start = interpreted;
    cpu_start = cpu;
    gpu_start = gpu;
}

void before_present() {
    show_speed();
    refresh_overlay();
}

void on_vblank() {
    poll();
    before_present();
    present();
    while (held()) {
        redraw();
        SDL_Delay(4);
        poll();
    }
    pace();
}

void queue_audio(const std::int16_t *samples, std::size_t frames) {
    // faster than the device plays, so it would only crackle
    if (g_fast) { return; }
    const int queued = SDL_GetAudioStreamQueued(g_audio);
    if (queued < 0 || queued > (g_audio_stalled ? 80 : 500) * kAudioBytesPerMs) { return; }
    SDL_PutAudioStreamData(g_audio, samples, static_cast<int>(frames * 4));
}

#ifdef PS2_SDL3_WINDOW_TEST
bool test_audio_queue_impl()
{
    // The dummy device is paused to make the queue assertions deterministic.
    if (!g_audio || !SDL_PauseAudioStreamDevice(g_audio) || !SDL_ClearAudioStream(g_audio))
    {
        return false;
    }
    const std::int16_t samples[96 * 2] = {};
    queue_audio(samples, 96);
    bool ok = SDL_GetAudioStreamQueued(g_audio) == sizeof(samples);
    // Verify the production queue's overload guard, without waiting for playback.
    std::vector<std::int16_t> backlog(501 * 48 * 2);
    ok = ok && SDL_PutAudioStreamData(g_audio, backlog.data(), static_cast<int>(backlog.size() * sizeof(std::int16_t)));
    const int queued = SDL_GetAudioStreamQueued(g_audio);
    queue_audio(samples, 96);
    ok = ok && queued > 500 * kAudioBytesPerMs && SDL_GetAudioStreamQueued(g_audio) == queued;
    const bool cleared = SDL_ClearAudioStream(g_audio);
    const bool resumed = SDL_ResumeAudioStreamDevice(g_audio);
    return ok && cleared && resumed;
}
#endif

void close_window()
{
    ps2::set_audio_sink({});
    if (g_screenshot.joinable()) { g_screenshot.join(); }
    if (g_audio) { SDL_DestroyAudioStream(g_audio); }
    g_audio = nullptr;
    g_audio_stalled = false;
    g_last = 0;
    for (auto *&pad : g_pads)
    {
        if (pad) { SDL_CloseGamepad(pad); }
        pad = nullptr;
    }
    if (g_texture) { SDL_DestroyTexture(g_texture); }
    if (g_renderer) { SDL_DestroyRenderer(g_renderer); }
    g_texture = nullptr;
    g_renderer = nullptr;
    g_tex_w = g_tex_h = 0;
#ifdef __APPLE__
    if (g_metal_view) { SDL_Metal_DestroyView(g_metal_view); }
    g_metal_view = nullptr;
#endif
#ifdef PS2_SDL_GPU
    ps2::gs::gpu::shutdown_sdl_gpu();
#endif
    SDL_DestroyWindow(g_window);
    SDL_Quit();
}

}

#ifdef PS2_SDL3_WINDOW_TEST
bool test_window_audio_queue()
{
    return test_audio_queue_impl();
}
#endif

bool open_window(const s_window_options &options)
{
    g_window_options = options;
    const bool fullscreen = options.m_fullscreen;
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD))
    {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (fullscreen) { flags |= SDL_WINDOW_FULLSCREEN; }
#if defined(__APPLE__) && !defined(PS2_SDL_GPU)
    if (!std::getenv("PS2_SDL_RENDERER")) { flags |= SDL_WINDOW_METAL; }
#endif
    g_window = SDL_CreateWindow("ps2-web-recomp", ps2::g_options.widescreen ? 1280 : 960, ps2::g_options.widescreen ? 1280 * 9 / ps2::g_options.wide_units : 720, flags);
    if (!g_window)
    {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        SDL_Quit();
        return false;
    }
    const SDL_AudioSpec want{SDL_AUDIO_S16, 2, 48000};
    if (SDL_InitSubSystem(SDL_INIT_AUDIO))
    {
        g_audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &want, nullptr, nullptr);
    }
    if (g_audio && SDL_ResumeAudioStreamDevice(g_audio))
    {
        ps2::set_audio_sink(queue_audio);
    }
    else
    {
        std::fprintf(stderr, "SDL audio unavailable: %s\n", SDL_GetError());
        if (g_audio) { SDL_DestroyAudioStream(g_audio); }
        g_audio = nullptr;
    }
    g_volume = player::read_volume(options.m_game);
    if (g_audio && g_volume != 100) { set_volume(g_volume, false); }
    name_window();
    fill_free_ports();
    if (fullscreen) { SDL_HideCursor(); }
    return true;
}

int run_window(const std::function<int()> &emulate) {
    ps2::init_graphics();
    g_gpu_present = attach_gpu();
    if (const char *aa = std::getenv("PS2_EDGE_AA"); aa && std::atoi(aa) != 0)
    {
        if (g_gpu_present)
        {
            ps2::set_video_options(ps2::video_options() | 1u);
            std::fprintf(stderr, "[window] Edge antialiasing enabled\n");
        }
        else
        {
            std::fprintf(stderr, "[window] Edge antialiasing requires direct GPU presentation\n");
        }
    }
    std::fprintf(stderr, "[window] %s\n", g_gpu_present ? "presenting through WebGPU" : "presenting through SDL");
    if (!g_gpu_present && !create_renderer()) { close_window(); return 1; }
    const bool threads = !std::getenv("PS2_ONE_THREAD") && !std::getenv("PS2_TIME") && ps2::g_options.frames_dir.empty();
    if (!threads) {
        ps2::g_options.on_vblank = on_vblank;
        const int result = emulate();
        close_window();
        return result;
    }
    ps2::g_options.on_vblank = [] {
        // Drawing every frame would hold fast-forward down to the screen's refresh rate.
        static Uint64 presented = 0;
        const Uint64 now = SDL_GetTicks();
        if (!g_fast || now - presented >= 20) {
            ps2::post_present();
            presented = now;
        }
        while (held()) SDL_Delay(4);
        pace();
    };
    ps2::start_render_thread();
    if (!std::getenv("PS2_NO_VU_THREAD")) {
        ps2::start_vu_thread();
        std::thread(ps2::run_vu_thread).detach();
    }
    std::atomic<bool> done{false};
    int result = 0;
    std::thread emulation([&] {
        result = emulate();
        done.store(true);
        ps2::wake_render_thread();
    });
    const std::function<void(const std::uint32_t *, std::uint32_t, std::uint32_t)> copy = show_pixels, none;
    while (!done.load()) {
        poll();
        if (ps2::render_pending(g_gpu_present, g_gpu_present ? none : copy, before_present, 8.0) == ps2::Rendered::idle) {
            if (g_paused) redraw();
            ps2::wait_render_work(4);
        }
    }
    emulation.join();
    close_window();
    std::fflush(nullptr);
    std::_Exit(result);
}
