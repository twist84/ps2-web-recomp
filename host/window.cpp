#include "window.hpp"

#include "controls.hpp"
#include "game_menu.hpp"
#include "play_time.hpp"
#include "quick_saves.hpp"
#include "window_place.hpp"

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
#include <ctime>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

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
    "Esc   Menu, or Start and Select together\n"
    "F2    Frames per second\n"
    "F3    Performance in the title bar\n"
    "F5    Quick save\n"
    "F6 F7 Choose a quick save slot\n"
    "F9    Quick load\n"
    "F11   Fullscreen\n"
    "F12   Screenshot\n"
    "P     Pause\n"
    "Tab   Fast-forward while held\n"
    "- + M Volume and mute";

s_window_options g_window_options;
// The window outside of fullscreen, and what else comes back the next time
window_place::s_place g_place;
std::string g_fps_text;
controls::s_controls g_controls;
std::mutex g_message_mutex;
std::string g_message;
Uint64 g_message_until = 0;
std::string g_overlay_text;
bool g_help = false, g_stats = false, g_muted = false, g_redraw = false;
std::atomic<bool> g_reload_pads{false};
int g_volume = 100;
int g_slot = 1;
std::thread g_screenshot;
// How many frames a held game may still run. A save or load that was asked for happens between two.
std::atomic<int> g_steps{0};
std::atomic<bool> g_paused{false}, g_fast{false}, g_closing{false}, g_restart_stats{false};

// A pause that ends by itself when its reason is gone
enum class e_wait { none, focus, pad };
e_wait g_wait = e_wait::none;
// The gamepad is what the player last used in this port.
bool g_pad_used[2] = {};
bool g_pad_lost[2] = {};

// The menu over the game. Only the thread that handles events touches it.
enum class e_item { resume, save, load, slot, undo, volume, fullscreen, fps, screenshot, save_and_quit, quit };
bool g_menu = false, g_paused_before_menu = false;
e_item g_item = e_item::resume;
game_menu::c_buttons g_buttons[2];
game_menu::c_moves g_moves[2];
std::string menu_text();

// From any thread.
void show_message(const std::string &text, Uint64 ms = kMessageMs) {
    const std::lock_guard<std::mutex> lock(g_message_mutex);
    g_message = text;
    g_message_until = SDL_GetTicks() + ms;
}

// Brings the text on the picture up to date and tells whether it changed.
bool refresh_overlay() {
    std::string text;
    if (g_menu) text = menu_text();
    else if (g_help) text = kHelp;
    else {
        if (g_place.m_fps && !g_paused && !g_closing) text = g_fps_text;
        const std::lock_guard<std::mutex> lock(g_message_mutex);
        if (SDL_GetTicks() < g_message_until) text += (text.empty() ? "" : "\n") + g_message;
        if (const char *state = g_closing ? nullptr : g_wait == e_wait::pad ? "Gamepad disconnected\nConnect it again, or press P to go on" : g_paused ? "Paused" : g_fast ? "Fast-forward" : nullptr) text += (text.empty() ? "" : "\n") + std::string(state);
    }
    if (text == g_overlay_text) return false;
    g_overlay_text = text;
    if (g_gpu_present) ps2::set_overlay(player::draw_overlay(text));
    return true;
}

// Counts the game's frames, not the pictures on the screen. Fast-forward skips most of those.
void count_fps()
{
    static Uint64 start = 0;
    static std::uint64_t first = 0;
    if (!g_place.m_fps || g_paused)
    {
        start = 0;
        return;
    }
    const Uint64 now = SDL_GetTicks();
    const auto frames = ps2::frames_run();
    // Loading a save goes back in time.
    if (!start || frames < first)
    {
        start = now;
        first = frames;
    }
    if (now - start < 1000) { return; }
    g_fps_text = std::to_string(std::lround(static_cast<double>(frames - first) * 1000.0 / static_cast<double>(now - start))) + " fps";
    start = now;
    first = frames;
}

void toggle_fps()
{
    g_place.m_fps = !g_place.m_fps;
    g_fps_text.clear();
}

void pause_game(bool paused) {
    if (paused == g_paused) return;
    g_paused = paused;
    g_wait = e_wait::none;
    if (!paused) g_restart_stats = true;
}

// Keeps the emulation thread between two frames.
bool held() {
    if (!g_paused || g_closing) return false;
    if (g_steps == 0) return true;
    --g_steps;
    return false;
}

// What the game shows right now. False before its first picture.
bool current_picture(std::vector<std::uint32_t> &pixels, std::uint32_t &width, std::uint32_t &height) {
    if (g_gpu_present) return ps2::capture_frame(pixels, width, height);
    if (!g_texture || g_pixels.size() != static_cast<std::size_t>(g_tex_w) * g_tex_h) return false;
    pixels = g_pixels;
    width = g_tex_w;
    height = g_tex_h;
    return true;
}

void choose_slot(int step) {
    if (g_window_options.m_game.m_folder.empty()) return show_message("Quick saves need a game folder");
    g_slot = (g_slot - 1 + step + quick_saves::k_slots) % quick_saves::k_slots + 1;
    show_message(player::slot_text(g_window_options.m_game, g_slot));
}

// Saves or loads between two frames, and says how it went. One at a time.
std::atomic<bool> g_state_busy{false};
std::atomic<bool> g_resumed{false};

void take_save_picture() {
    std::vector<std::uint32_t> pixels;
    std::uint32_t width = 0, height = 0;
    if (current_picture(pixels, width, height)) player::write_save_picture(g_window_options.m_game, pixels, width, height, ps2::g_options.display_aspect());
}

// Asked for while the game was saving by itself, and done right after that
enum class e_state : std::uint8_t { none, save, load, undo };
e_state g_asked = e_state::none;
std::atomic<bool> g_autosaving{false};

// The last save or load. Undoing it twice brings it back.
// Four bytes, which every processor can read and write at once
struct alignas(4) s_undo {
    e_state m_what = e_state::none;
    std::uint8_t m_slot = 0;
    bool m_undone = false;
};
std::atomic<s_undo> g_undo{s_undo{}};

bool begin_state(e_state what) {
    if (g_closing) return false;
    if (!g_state_busy.exchange(true)) return true;
    if (g_autosaving) g_asked = what;
    return false;
}

void save_game() {
    const player::s_game &game = g_window_options.m_game;
    if (game.m_folder.empty()) return show_message("Quick saves need a game folder");
    static std::string path;
    static int slot;
    if (!begin_state(e_state::save)) return;
    slot = g_slot;
    path = player::unfinished_save(game).string();
    take_save_picture();
    const bool asked = ps2::request_state_operation(false, path.c_str(), [](bool, bool success) {
        bool replaced = false;
        success = success && player::replace_save(g_window_options.m_game, slot, replaced);
        if (success && replaced) g_undo = {e_state::save, static_cast<std::uint8_t>(slot), false};
        show_message((success ? "Saved in slot " : "Could not save in slot ") + std::to_string(slot));
        g_state_busy = false;
    });
    if (!asked) g_state_busy = false;
    else if (g_paused) g_steps = 1;
}

// Loads a slot, or goes back to before the last load.
void load_game(bool undo) {
    const player::s_game &game = g_window_options.m_game;
    if (game.m_folder.empty()) return show_message("Quick saves need a game folder");
    if (const std::string problem = player::save_problem(game, undo ? quick_saves::k_undo : g_slot); !problem.empty()) return show_message(undo ? "Nothing to undo" : problem);
    static std::string here, path, done;
    static s_undo next;
    static bool kept;
    if (!begin_state(undo ? e_state::undo : e_state::load)) return;
    next = undo ? g_undo.load() : s_undo{e_state::load, static_cast<std::uint8_t>(g_slot), true};
    next.m_undone = !next.m_undone;
    done = !undo ? "Loaded slot " + std::to_string(g_slot) : next.m_undone ? "Load undone" : "Loaded again";
    // Where the game is now can be gone back to.
    here = player::unfinished_save(game).string();
    path = player::quick_save(game, undo ? quick_saves::k_undo : g_slot).string();
    take_save_picture();
    const bool asked = ps2::request_state_operation(false, here.c_str(), [](bool, bool saved) {
        kept = saved;
        ps2::request_state_operation(true, path.c_str(), [](bool, bool success) {
            // the snapshot brings back the buttons that were held when it was taken
            g_reload_pads = true;
            if (success) {
                g_resumed = true;
                if (kept && player::keep_save(g_window_options.m_game, quick_saves::k_undo)) g_undo = next;
            }
            // two frames after a load, as interlaced fields are shown in pairs
            if (g_paused) g_steps = 2;
            show_message(success ? done : "Could not load");
            g_state_busy = false;
        });
        if (g_paused) g_steps = 1;
    });
    if (!asked) g_state_busy = false;
    else if (g_paused) g_steps = 1;
}

void undo_state() {
    if (g_undo.load().m_what == e_state::load) return load_game(true);
    if (g_undo.load().m_what != e_state::save) return show_message("Nothing to undo");
    if (!begin_state(e_state::undo)) return;
    s_undo undo = g_undo;
    const std::string save = "Save in slot " + std::to_string(undo.m_slot);
    if (quick_saves::exchange(g_window_options.m_game.m_folder, quick_saves::k_undo, undo.m_slot)) {
        undo.m_undone = !undo.m_undone;
        g_undo = undo;
        show_message(save + (undo.m_undone ? " undone" : " is back"));
    }
    else show_message("Could not undo the save");
    g_state_busy = false;
}

std::string undo_text() {
    const s_undo undo = g_undo;
    return (undo.m_undone ? "Redo " : "Undo ") + (undo.m_what == e_state::load ? std::string("load") : "save in slot " + std::to_string(undo.m_slot));
}

void change_state(e_state what) {
    switch (what) {
    case e_state::none: return;
    case e_state::save: return save_game();
    case e_state::load: return load_game(false);
    case e_state::undo: return undo_state();
    }
}

bool can_save() { return !g_window_options.m_game.m_folder.empty() && ps2::frame_count() != 0; }

// The save to continue from is also written while playing, for when the game or the computer
// crashes. Writing to the disk takes a while, so a thread does that and the game goes on.
constexpr Uint64 kAutosaveMs = 5 * 60 * 1000;
std::vector<std::uint8_t> g_autosave_state;
std::thread g_autosave;

void autosave() {
    static Uint64 last = 0, played = 0;
    const Uint64 now = SDL_GetTicks(), passed = now - last;
    last = now;
    if (!g_state_busy) change_state(std::exchange(g_asked, e_state::none));
    if (g_paused || g_closing || !g_window_options.m_save_on_close) return;
    // Not the time that the computer slept
    played += std::min<Uint64>(passed, 1000);
    if (played < kAutosaveMs || !can_save() || ps2::halted() || g_state_busy.exchange(true)) return;
    played = 0;
    g_autosaving = true;
    // Makes the folder for the picture too.
    player::unfinished_save(g_window_options.m_game);
    take_save_picture();
    const bool asked = ps2::request_state_copy(&g_autosave_state, [](bool success) {
        if (g_autosave.joinable()) g_autosave.join();
        g_autosave = std::thread([success] {
            const player::s_game &game = g_window_options.m_game;
            if (!success || !player::write_unfinished(game, g_autosave_state) || !player::keep_save(game, quick_saves::k_continue)) std::fprintf(stderr, "[window] Could not save the game by itself\n");
            g_state_busy = false;
            g_autosaving = false;
        });
    });
    if (!asked) g_autosaving = g_state_busy = false;
}

// A game that hangs never saves, and still has to close.
constexpr Uint64 kCloseMs = 10000;
Uint64 g_opened = 0, g_close_by = 0;
bool g_close_saving = false;

bool saves_on_close() {
    if (!g_window_options.m_save_on_close || !can_save()) return false;
    // A short look at the game from its start is no reason to lose the place to continue from.
    constexpr Uint64 look = 30000;
    std::error_code ec;
    return g_resumed || SDL_GetTicks() - g_opened >= look || !std::filesystem::exists(player::quick_save(g_window_options.m_game, quick_saves::k_continue), ec);
}

void close_game(bool save) {
    g_menu = false;
    // Asked again, so it may not take any longer.
    if (g_closing || !save) {
        g_closing = true;
        ps2::halt("window closed");
        return;
    }
    g_closing = true;
    g_close_by = SDL_GetTicks() + kCloseMs;
    show_message("Saving...", kCloseMs);
}

// Each time events are looked at while the game closes
void continue_closing() {
    if (!g_closing || ps2::halted()) return;
    if (SDL_GetTicks() >= g_close_by) {
        std::fprintf(stderr, "[window] The game did not save in time\n");
        return ps2::halt("window closed");
    }
    // A quick save may still be under way.
    if (g_close_saving || g_state_busy.exchange(true)) return;
    static std::string path;
    // Makes the folder for the picture too.
    path = player::unfinished_save(g_window_options.m_game).string();
    take_save_picture();
    g_close_saving = ps2::request_state_operation(false, path.c_str(), [](bool, bool success) {
        if (!success || !player::keep_save(g_window_options.m_game, quick_saves::k_continue)) std::fprintf(stderr, "[window] Could not save the game to continue it\n");
        ps2::halt("window closed");
    });
    if (!g_close_saving) g_state_busy = false;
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
    if (!current_picture(pixels, width, height)) return show_message("Nothing to capture yet");
    // Compressing takes several frames' time.
    if (g_screenshot.joinable()) g_screenshot.join();
    g_screenshot = std::thread([pixels = std::move(pixels), width, height]() mutable {
        const std::string name = player::write_screenshot(g_window_options.m_game, pixels, width, height, ps2::g_options.display_aspect());
        show_message(name.empty() ? "Could not save the screenshot" : "Screenshot saved");
    });
}

// Asked for on the command line, which says nothing about the next time.
bool g_fullscreen_once = false;

// The window as it is, or as it was before it filled the screen.
void note_place(bool ending)
{
    static Uint64 due = 0;
    static SDL_Rect seen{};
    const Uint64 now = SDL_GetTicks();
    if (!ending && now < due) { return; }
    due = now + 500;
    const auto flags = SDL_GetWindowFlags(g_window);
    if (flags & SDL_WINDOW_MINIMIZED) { return; }
    if (flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED))
    {
        if (!(flags & SDL_WINDOW_FULLSCREEN)) { g_place.m_maximized = true; }
        seen = {};
        return;
    }
    SDL_Rect window{};
    if (!SDL_GetWindowPosition(g_window, &window.x, &window.y) || !SDL_GetWindowSize(g_window, &window.w, &window.h)) { return; }
    // The size can change a moment before the window counts as maximized or fullscreen.
    if (ending || SDL_RectsEqual(&window, &seen))
    {
        g_place.m_window = window;
        g_place.m_maximized = false;
    }
    seen = window;
}

void keep_place()
{
    if (g_window_options.m_game.m_folder.empty()) { return; }
    note_place(true);
    const bool fullscreen = SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN;
    if (!fullscreen || !g_fullscreen_once) { g_place.m_fullscreen = fullscreen; }
    window_place::write(g_window_options.m_game.m_folder, g_place);
}

int aspect_percent() { return static_cast<int>(std::lround(ps2::g_options.display_aspect() * 100.0f)); }

SDL_Window* create_window(SDL_WindowFlags flags)
{
    SDL_Rect window{0, 0, ps2::g_options.widescreen ? 1280 : 960, ps2::g_options.widescreen ? 1280 * 9 / ps2::g_options.wide_units : 720};
    g_place = g_window_options.m_game.m_folder.empty() ? window_place::s_place{} : window_place::read(g_window_options.m_game.m_folder);
    const bool known = g_place.m_window.w > 0;
    if (known)
    {
        window.x = g_place.m_window.x;
        window.y = g_place.m_window.y;
        if (g_place.m_aspect == aspect_percent())
        {
            window.w = g_place.m_window.w;
            window.h = g_place.m_window.h;
        }
        std::vector<SDL_Rect> screens;
        const auto add = [&screens](SDL_DisplayID id) { SDL_Rect screen; if (SDL_GetDisplayUsableBounds(id, &screen)) { screens.push_back(screen); } };
        const auto main = SDL_GetPrimaryDisplay();
        add(main);
        int count = 0;
        SDL_DisplayID* ids = SDL_GetDisplays(&count);
        for (int i = 0; i < count; ++i) { if (ids[i] != main) { add(ids[i]); } }
        SDL_free(ids);
        window = window_place::fit(window, screens);
    }
    g_place.m_window = known ? window : SDL_Rect{};
    g_place.m_aspect = aspect_percent();
    g_fullscreen_once = flags & SDL_WINDOW_FULLSCREEN;
    if (g_place.m_maximized) { flags |= SDL_WINDOW_MAXIMIZED; }
    if (g_place.m_fullscreen) { flags |= SDL_WINDOW_FULLSCREEN; }
    const auto properties = SDL_CreateProperties();
    SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, static_cast<Sint64>(flags));
    SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, window.w);
    SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, window.h);
    if (known)
    {
        SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_X_NUMBER, window.x);
        SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_Y_NUMBER, window.y);
    }
    SDL_Window* created = SDL_CreateWindowWithProperties(properties);
    SDL_DestroyProperties(properties);
    return created;
}

void name_window() {
    const std::string &name = g_window_options.m_game.m_name;
    SDL_SetWindowTitle(g_window, name.empty() ? "PS2 Web Recomp" : (name + " - PS2 Web Recomp").c_str());
}

void toggle_fullscreen() {
    if (!SDL_SetWindowFullscreen(g_window, !(SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN)))
        std::fprintf(stderr, "SDL fullscreen: %s\n", SDL_GetError());
}

std::vector<e_item> menu_items() {
    std::vector<e_item> items{e_item::resume};
    const bool kept = !g_window_options.m_game.m_folder.empty();
    if (kept) items.insert(items.end(), {e_item::save, e_item::load, e_item::slot});
    if (g_undo.load().m_what != e_state::none) items.push_back(e_item::undo);
    if (g_audio) items.push_back(e_item::volume);
    items.push_back(e_item::fullscreen);
    items.push_back(e_item::fps);
    if (kept) items.insert(items.end(), {e_item::screenshot, e_item::save_and_quit});
    items.push_back(e_item::quit);
    return items;
}

std::string item_text(e_item item) {
    switch (item) {
    case e_item::resume: return "Resume";
    case e_item::save: return "Save";
    case e_item::load: return "Load";
    case e_item::slot: return player::slot_text(g_window_options.m_game, g_slot);
    case e_item::undo: return undo_text();
    case e_item::volume: return g_muted ? "Volume: muted" : "Volume: " + std::to_string(g_volume) + "%";
    case e_item::fullscreen: return SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN ? "Leave fullscreen" : "Fullscreen";
    case e_item::fps: return g_place.m_fps ? "FPS counter: on" : "FPS counter: off";
    case e_item::screenshot: return "Screenshot";
    case e_item::save_and_quit: return "Save and quit";
    case e_item::quit: return "Quit without saving";
    }
    return {};
}

std::string menu_text() {
    std::string text;
    for (const e_item item : menu_items()) {
        const bool here = item == g_item;
        text += (text.empty() ? "" : "\n") + std::string(here ? "> " : "  ") + item_text(item);
        if (here && (item == e_item::slot || item == e_item::volume)) text += "  < >";
    }
    return text;
}

controls::s_port read_port(int port) { return controls::read(g_controls, port == 0 ? SDL_GetKeyboardState(nullptr) : nullptr, g_pads[port]); }

void open_menu() {
    if (g_menu || g_closing) return;
    g_menu = true;
    g_item = e_item::resume;
    g_paused_before_menu = g_paused && g_wait == e_wait::none;
    pause_game(true);
    g_wait = e_wait::none;
    for (int port = 0; port < 2; ++port) g_moves[port].reset(read_port(port));
}

void close_menu() {
    if (!g_menu) return;
    g_menu = false;
    pause_game(g_paused_before_menu);
    // The button that chose something is not meant for the game.
    for (auto &buttons : g_buttons) buttons.hide();
}

void choose_item() {
    switch (g_item) {
    case e_item::resume: return close_menu();
    case e_item::save: close_menu(); return save_game();
    case e_item::load: close_menu(); return load_game(false);
    case e_item::slot: return choose_slot(1);
    case e_item::undo: close_menu(); return undo_state();
    case e_item::volume: return set_volume(g_volume, !g_muted);
    case e_item::fullscreen: return toggle_fullscreen();
    case e_item::fps: return toggle_fps();
    case e_item::screenshot: close_menu(); return take_screenshot();
    case e_item::save_and_quit: return close_game(can_save());
    case e_item::quit: return close_game(false);
    }
}

void move_in_menu(game_menu::e_move move) {
    if (!g_menu) return;
    const auto items = menu_items();
    const auto count = items.size();
    const auto at = static_cast<std::size_t>(std::find(items.begin(), items.end(), g_item) - items.begin());
    const int side = move == game_menu::e_move::left ? -1 : 1;
    switch (move) {
    case game_menu::e_move::none: return;
    case game_menu::e_move::up: g_item = items[(at + count - 1) % count]; return;
    case game_menu::e_move::down: g_item = items[(at + 1) % count]; return;
    case game_menu::e_move::left:
    case game_menu::e_move::right:
        if (g_item == e_item::slot) choose_slot(side);
        if (g_item == e_item::volume) change_volume(side * 10);
        return;
    case game_menu::e_move::confirm: return choose_item();
    case game_menu::e_move::back: return close_menu();
    }
}

// Keys that also drive the controller already move the menu that way.
void press_menu_key(const SDL_KeyboardEvent &key) {
    switch (key.key) {
    case SDLK_UP: return move_in_menu(game_menu::e_move::up);
    case SDLK_DOWN: return move_in_menu(game_menu::e_move::down);
    case SDLK_LEFT: return move_in_menu(game_menu::e_move::left);
    case SDLK_RIGHT: return move_in_menu(game_menu::e_move::right);
    default: break;
    }
    if (key.repeat) return;
    switch (key.key) {
    case SDLK_RETURN:
    case SDLK_KP_ENTER: return move_in_menu(game_menu::e_move::confirm);
    case SDLK_ESCAPE: return move_in_menu(game_menu::e_move::back);
    case SDLK_F11: return toggle_fullscreen();
    default: break;
    }
}

void press_hotkey(const SDL_KeyboardEvent &key) {
    if (key.mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)) return;
    if (controls::uses_key(g_controls, key.scancode)) return;
    if (g_menu) return press_menu_key(key);
    if (key.key == SDLK_MINUS || key.key == SDLK_KP_MINUS) return change_volume(-10);
    if (key.key == SDLK_EQUALS || key.key == SDLK_PLUS || key.key == SDLK_KP_PLUS) return change_volume(10);
    if (key.repeat) return;
    switch (key.key) {
    case SDLK_F1: g_help = !g_help; break;
    case SDLK_F2:
        toggle_fps();
        if (!g_place.m_fps) show_message("FPS counter off");
        break;
    case SDLK_F3:
        g_stats = !g_stats;
        g_restart_stats = true;
        if (!g_stats) name_window();
        show_message(g_stats ? "Performance in the title bar" : "Performance off");
        break;
    case SDLK_F5: save_game(); break;
    case SDLK_F6: choose_slot(-1); break;
    case SDLK_F7: choose_slot(1); break;
    case SDLK_F9: load_game(false); break;
    case SDLK_ESCAPE: open_menu(); break;
    case SDLK_F11: toggle_fullscreen(); break;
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

// Holds the game while the gamepad that plays it is away.
void watch_pads(bool left)
{
    bool away = false;
    for (int port = 0; port < 2; ++port)
    {
        if (g_pad_lost[port] && g_pads[port])
        {
            g_pad_lost[port] = false;
            g_pad_used[port] = true;
        }
        away = away || g_pad_lost[port];
    }
    if (away)
    {
        if (!left || g_closing || (g_paused && g_wait != e_wait::focus)) { return; }
        pause_game(true);
        g_wait = e_wait::pad;
    }
    else if (g_wait == e_wait::pad)
    {
        const bool elsewhere = g_window_options.m_pause_unfocused && !(SDL_GetWindowFlags(g_window) & SDL_WINDOW_INPUT_FOCUS);
        if (elsewhere) { g_wait = e_wait::focus; }
        else { pause_game(false); }
    }
}

// Remembers whether the player uses the gamepad or the keyboard.
void note_use(int port)
{
    static const auto rest = controls::read(controls::defaults(), nullptr, nullptr);
    if (g_pads[port] && controls::read(g_controls, nullptr, g_pads[port]) != rest) { g_pad_used[port] = true; }
    else if (port == 0 && controls::read(g_controls, SDL_GetKeyboardState(nullptr), nullptr) != rest) { g_pad_used[port] = false; }
}

void poll_port(int port) {
    static bool plugged[2] = {};
    SDL_Gamepad *pad = g_pads[port];
    if (port > 0 && plugged[port] != (pad != nullptr)) {
        plugged[port] = pad != nullptr;
        ps2::set_pad_connected(port, plugged[port]);
    }
    note_use(port);
    auto state = read_port(port);
    const Uint64 now = SDL_GetTicks();
    state.m_pressed = g_buttons[port].filter(state.m_pressed, now);
    if (g_buttons[port].opened()) {
        if (g_menu) close_menu();
        else open_menu();
    }
    if (g_menu) {
        move_in_menu(g_moves[port].next(state, now));
        // To the game, nothing is touched while the menu is open.
        state = controls::read(g_controls, nullptr, nullptr);
    }
    rumble(port);
    static std::optional<controls::s_port> last[2];
    if (port == 0 && g_reload_pads.exchange(false)) last[0] = last[1] = std::nullopt;
    if (state == last[port]) return;
    last[port] = state;
    for (std::size_t i = 0; i < state.m_pressure.size(); ++i) ps2::set_pad_pressure(static_cast<int>(i), state.m_pressure[i], port);
    ps2::set_pad_buttons(state.m_pressed, port);
    for (std::size_t i = 0; i < state.m_sticks.size(); ++i) ps2::set_pad_axis(static_cast<int>(i), state.m_sticks[i], port);
}

// Adds the time since the last call to the game's play time, once a minute and at the end.
void count_play_time(bool ending)
{
    static Uint64 last = SDL_GetTicks();
    static Uint64 played = 0;
    // The first write is what the launcher calls last played.
    static Uint64 due = 0;
    const auto& folder = g_window_options.m_game.m_folder;
    if (folder.empty()) { return; }
    const Uint64 now = SDL_GetTicks();
    // A longer gap means that the computer slept.
    if (!g_paused) { played += std::min<Uint64>(now - last, 5000); }
    last = now;
    if (now < due && !ending) { return; }
    play_time::add(folder, played / 1000, std::time(nullptr));
    played %= 1000;
    due = now + 60000;
}

void poll() {
    count_play_time(false);
    note_place(false);
    count_fps();
    bool refresh_pads = false, pad_left = false;
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_EVENT_QUIT) close_game(saves_on_close());
        if (e.type == SDL_EVENT_KEY_DOWN) press_hotkey(e.key);
        if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST && g_window_options.m_pause_unfocused && !g_paused) {
            pause_game(true);
            g_wait = e_wait::focus;
        }
        if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED && g_wait == e_wait::focus) pause_game(false);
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
            for (int port = 0; port < 2; ++port)
                if (SDL_Gamepad *&pad = g_pads[port]; pad && e.gdevice.which == SDL_GetGamepadID(pad)) {
                    SDL_CloseGamepad(pad);
                    pad = nullptr;
                    refresh_pads = true;
                    g_pad_lost[port] = std::exchange(g_pad_used[port], false);
                    pad_left = pad_left || g_pad_lost[port];
                }
    }
    continue_closing();
    autosave();
    if (refresh_pads)
    {
        fill_free_ports();
        watch_pads(pad_left);
    }
    const bool fast = SDL_GetKeyboardState(nullptr)[SDL_SCANCODE_TAB] && !controls::uses_key(g_controls, SDL_SCANCODE_TAB) &&
                      !(SDL_GetModState() & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI));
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
    keep_place();
    ps2::set_audio_sink({});
    if (g_screenshot.joinable()) { g_screenshot.join(); }
    if (g_autosave.joinable()) { g_autosave.join(); }
    player::forget_undo(g_window_options.m_game);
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
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD))
    {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (options.m_fullscreen) { flags |= SDL_WINDOW_FULLSCREEN; }
#if defined(__APPLE__) && !defined(PS2_SDL_GPU)
    if (!std::getenv("PS2_SDL_RENDERER")) { flags |= SDL_WINDOW_METAL; }
#endif
    g_window = create_window(flags);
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
    std::vector<std::string> problems;
    g_controls = controls::for_game(options.m_game.m_folder, problems);
    for (const auto &problem : problems) std::fprintf(stderr, "[window] controls.txt: %s\n", problem.c_str());
    // Memory that is new costs the most time when it is first written, so do that before the game runs.
    if (options.m_save_on_close && !options.m_game.m_folder.empty()) { g_autosave_state.resize(48u << 20); }
    player::forget_undo(options.m_game);
    g_resumed = options.m_resumed;
    g_opened = SDL_GetTicks();
    g_slot = options.m_slot ? options.m_slot : quick_saves::latest(options.m_game.m_folder);
    if (!options.m_message.empty()) { show_message(options.m_message, 8000); }
    name_window();
    fill_free_ports();
    if (SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN) { SDL_HideCursor(); }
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
        count_play_time(true);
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
    count_play_time(true);
    close_window();
    std::fflush(nullptr);
    std::_Exit(result);
}
