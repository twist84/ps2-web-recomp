#include "window.hpp"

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
    const std::uint16_t motors = ps2::pad_rumble(port);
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
        if (e.type == SDL_EVENT_QUIT) ps2::halt("window closed");
        if (e.type == SDL_EVENT_KEY_DOWN && e.key.scancode == SDL_SCANCODE_F11 && !e.key.repeat) {
            const bool full = SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN;
            if (!SDL_SetWindowFullscreen(g_window, !full))
            {
                std::fprintf(stderr, "SDL fullscreen: %s\n", SDL_GetError());
            }
        }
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
    poll_port(0);
    poll_port(1);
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
    SDL_RenderClear(g_renderer);
    SDL_RenderTexture(g_renderer, g_texture, nullptr, nullptr);
    SDL_RenderPresent(g_renderer);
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
    static std::uint64_t start = 0, frames = 0;
    static double cpu_start = 0.0, gpu_start = 0.0, emu_start = 0.0, vu_start = 0.0, gs_start = 0.0;
    static std::uint64_t interpreted_start = 0;
#ifdef PS2_SDL_GPU
    static double host_start_ms = -1.0;
#endif
    const auto emu_idle = [] { return ps2::thread_waited_ms(0) + g_paced_ms.load(); };
    const std::uint64_t now = SDL_GetPerformanceCounter();
    if (!start) {
        start = now;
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
    char title[320];
    char gpu_usage[32] = "n/a";
    if (gpu > 0.0 && gpu >= gpu_start)
    {
        std::snprintf(gpu_usage, sizeof gpu_usage, "%.0f%%", (gpu - gpu_start) / (seconds * 10.0));
    }
    const double queued = g_audio ? SDL_GetAudioStreamQueued(g_audio) / static_cast<double>(kAudioBytesPerMs) : 0.0;
    std::snprintf(title, sizeof title, "ps2-web-recomp  %.1f fps  CPU %.0f%%  GPU %s  idle emu %.0f%% vu %.0f%% gs %.0f%%  RAM %.0f MB  audio %.0f ms",
                  static_cast<double>(frames) / seconds, (cpu - cpu_start) / seconds * 100.0, gpu_usage,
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
    emu_start = emu;
    vu_start = vu;
    gs_start = gs;
    interpreted_start = interpreted;
    cpu_start = cpu;
    gpu_start = gpu;
}

void on_vblank() {
    show_speed();
    poll();
    present();
    pace();
}

void queue_audio(const std::int16_t *samples, std::size_t frames) {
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

bool open_window(bool fullscreen)
{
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
        ps2::post_present();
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
        if (ps2::render_pending(g_gpu_present, g_gpu_present ? none : copy, show_speed, 8.0) == ps2::Rendered::idle) ps2::wait_render_work(4);
    }
    emulation.join();
    close_window();
    std::fflush(nullptr);
    std::_Exit(result);
}
