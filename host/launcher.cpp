// A window around ps2ctl. Everything it does to a game runs as a ps2ctl command
// whose output it shows, apart from moving and renaming the game's folder.
#include "card_files.hpp"
#include "controls.hpp"
#include "desktop_shortcut.hpp"
#include "disk_space.hpp"
#include "game_cover.hpp"
#include "error_report.hpp"
#include "game_code.hpp"
#include "game_backup.hpp"
#include "game_files.hpp"
#include "game_move.hpp"
#include "game_title.hpp"
#include "launcher_image.hpp"
#include "launcher_notice.hpp"
#include "new_games.hpp"
#include "launcher_process.hpp"
#include "launcher_progress.hpp"
#include "patches.hpp"
#include "library_view.hpp"
#include "path_text.hpp"
#include "play_time.hpp"
#include "quick_saves.hpp"
#include "screenshots.hpp"
#include "self_update.hpp"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>
#include <imgui_stdlib.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace
{
namespace fs = std::filesystem;
using strings = std::vector<std::string>;

constexpr ImU32 k_background = IM_COL32(15, 19, 29, 255), k_panel = IM_COL32(24, 30, 44, 255);
constexpr ImU32 k_field = IM_COL32(35, 43, 61, 255), k_hover = IM_COL32(50, 61, 86, 255);
constexpr ImU32 k_chosen = IM_COL32(30, 68, 72, 255), k_ink = IM_COL32(241, 245, 255, 255);
constexpr ImU32 k_muted = IM_COL32(162, 178, 204, 255), k_mint = IM_COL32(98, 235, 204, 255);
constexpr ImU32 k_problem = IM_COL32(255, 141, 130, 255);

// Unscaled layout units. The window opens at this size and gets no smaller.
constexpr float k_width = 940, k_height = 624, k_margin = 26;
constexpr float k_normal = 16, k_title = 34, k_small = 14, k_mono = 14;
constexpr std::size_t k_log_lines = 20000;
constexpr Uint64 k_output_interval = 40;
// What takes less than this many seconds is not worth a notice.
constexpr double k_long_command = 10;
// How far a stick or trigger goes to be chosen, and to count as let go of.
constexpr int k_axis_pushed = 20000, k_axis_released = 10000;

// The place for a cover on the banner, and the most pixels a stored one gets.
constexpr float k_cover_width = 218, k_cover_height = 173;
constexpr int k_cover_pixels = 1200;
// The place for a quick save's picture
constexpr float k_slot_width = 200, k_slot_height = 150;
constexpr float k_shot_width = 428, k_shot_height = 232;
// A game in the cover view: a picture with a little room around it, and the title below
constexpr float k_card_width = 168, k_card_height = 170, k_card_picture = 134, k_card_edge = 4, k_card_gap = 12;

constexpr std::array k_graphics_names{"PS2_SCALE", "PS2_TEXTURE_UPSCALE", "PS2_SPRITE_CLAMP", "PS2_EDGE_AA", "PS2_NO_DEINTERLACE"};
// The first follows the game's patch, which ps2ctl knows.
constexpr std::array k_aspects{"Automatic", "4:3", "16:9", "21:9", "32:9"};

using e_control = controls::e_control;
constexpr std::array<std::array<e_control, 8>, 3> k_control_columns{{
    {e_control::up, e_control::down, e_control::left, e_control::right,
     e_control::cross, e_control::circle, e_control::square, e_control::triangle},
    {e_control::l1, e_control::r1, e_control::l2, e_control::r2,
     e_control::l3, e_control::r3, e_control::start, e_control::select},
    {e_control::left_stick_up, e_control::left_stick_down, e_control::left_stick_left, e_control::left_stick_right,
     e_control::right_stick_up, e_control::right_stick_down, e_control::right_stick_left, e_control::right_stick_right}}};

enum class e_page { library, add_game, settings, graphics, controls, patches, rename, saves, space, backups, screenshots };
enum class e_pick { disc, import_patch, patch, more_patches, compiler, destination, cover, card, export_card, backup };

struct s_graphics
{
    int m_scale = 1;
    int m_upscale = 0;
    int m_clamp = 0;
    // Pause the game while another window has the focus.
    int m_pause = 0;
    // One of k_aspects
    int m_aspect = 0;
    int m_smooth = 0;
    int m_deinterlace = 1;
    int m_fullscreen = 0;
};

// What a native dialog returned. m_game is the game it was opened for.
struct s_picked
{
    e_pick m_kind;
    std::string m_game;
    std::string m_path;
    std::string m_problem;
    // Where several can be chosen
    std::vector<std::string> m_paths;
};

// A picture in the cover view, and the file it was made from
struct s_thumbnail
{
    SDL_Texture* m_picture = nullptr;
    fs::path m_path;
    fs::file_time_type m_time{};
    // Whether that is still the right file
    bool m_checked = false;
};

// Sections of a PNACH file to choose from.
struct s_sections
{
    // Writes outside any section, which always apply.
    bool m_ungrouped = false;
    strings m_names;
    // One for each name
    std::vector<char> m_chosen;

    strings chosen() const
    {
        strings names;
        for (std::size_t i = 0; i < m_names.size(); ++i) { if (m_chosen[i]) { names.push_back(m_names[i]); } }
        return names;
    }
    std::string text() const
    {
        const auto names = chosen();
        if (names.empty()) { return m_ungrouped ? "Only the lines outside sections" : m_names.empty() ? "" : "Choose one or more"; }
        std::string text;
        for (const auto& name : names) { text += (text.empty() ? "" : ", ") + name; }
        return text;
    }
};

struct s_dialog
{
    std::string m_title;
    std::string m_text;
    // Without one there is nothing to decide and only an OK button.
    std::string m_confirm;
    std::function<void()> m_action;
    std::string m_dismiss = "Cancel";
};

// One command for several games, one after another
struct s_batch
{
    std::size_t m_total = 0;
    std::size_t m_started = 0;
    std::string m_command;
    strings m_failed;
};

// The input a control is about to be given.
struct s_capture
{
    e_control m_control;
    bool m_pad;
};

// Other threads wake the window through its event queue.
Uint32 g_wake_event = 0;
std::atomic<bool> g_wake_pending = false;
std::mutex g_picked_mutex;
std::vector<s_picked> g_picked;

void wake()
{
    if (g_wake_pending.exchange(true)) { return; }
    SDL_Event event{};
    event.type = g_wake_event;
    if (!SDL_PushEvent(&event)) { g_wake_pending = false; }
}

void SDLCALL dialog_closed(void* userdata, const char* const* files, int)
{
    const std::unique_ptr<s_picked> result(static_cast<s_picked*>(userdata));
    if (!files) { result->m_problem = SDL_GetError(); }
    else if (*files)
    {
        result->m_path = *files;
        for (; *files; ++files) { result->m_paths.push_back(*files); }
    }
    {
        const std::lock_guard lock(g_picked_mutex);
        g_picked.push_back(*result);
    }
    wake();
}

std::string first_line(const fs::path& path)
{
    std::ifstream input(path);
    std::string line;
    std::getline(input, line);
    if (!line.empty() && line.back() == '\r') { line.pop_back(); }
    return line;
}

bool valid_id(std::string_view id)
{
    return !id.empty() && id.find_first_not_of(
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") == std::string_view::npos;
}

using new_games::extension;
using new_games::suggested_id;

// Names below each other, as many as fit in a dialog
std::string listed(const strings& names)
{
    constexpr std::size_t most = 8;
    std::string text;
    for (std::size_t i = 0; i < names.size() && i < most; ++i) { text += "\n  -  " + names[i]; }
    if (names.size() > most) { text += "\n  and " + std::to_string(names.size() - most) + " more"; }
    return text;
}

std::string duration_text(std::uint64_t seconds)
{
    const auto minutes = seconds / 60, hours = minutes / 60;
    if (!minutes) { return "Under a minute"; }
    return hours ? std::to_string(hours) + " h " + std::to_string(minutes % 60) + " min" : std::to_string(minutes) + " min";
}

// The day in words, where the computer is
std::string day_text(std::int64_t seconds)
{
    const auto day = [](SDL_Time time, SDL_DateTime& date)
    {
        if (!SDL_TimeToDateTime(time, &date, true)) { return std::chrono::sys_days{}; }
        return std::chrono::sys_days{std::chrono::year_month_day{std::chrono::year{date.year},
            std::chrono::month{static_cast<unsigned>(date.month)}, std::chrono::day{static_cast<unsigned>(date.day)}}};
    };
    SDL_Time now = 0;
    SDL_DateTime date{}, today{};
    SDL_GetCurrentTime(&now);
    const auto days = (day(now, today) - day(SDL_SECONDS_TO_NS(seconds), date)).count();
    if (days == 0) { return "today"; }
    if (days == 1) { return "yesterday"; }
    if (days > 1 && days < 7) { return std::to_string(days) + " days ago"; }
    constexpr std::array months{"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    return std::to_string(date.day) + ' ' + months[static_cast<std::size_t>(std::clamp(date.month, 1, 12) - 1)] + ' ' + std::to_string(date.year);
}

double clock_now()
{
    return static_cast<double>(SDL_GetTicks()) / 1000;
}

std::string clock_text(double seconds)
{
    const auto total = static_cast<long>(seconds);
    const auto two = [](long value) { return (value < 10 ? "0" : "") + std::to_string(value); };
    return (total >= 3600 ? std::to_string(total / 3600) + ':' + two(total / 60 % 60) : std::to_string(total / 60)) + ':' + two(total % 60);
}

// Opens a file or folder with whatever the desktop uses for it.
bool open_path(const fs::path& path)
{
#ifdef _WIN32
    return SDL_OpenURL(path_text(path).c_str());
#else
    std::string url = "file://";
    for (const char ch : path_text(path))
    {
        const auto byte = static_cast<unsigned char>(ch);
        if (SDL_isalnum(byte) || std::string_view("/-_.~").find(ch) != std::string_view::npos) { url += ch; }
        else
        {
            constexpr std::string_view digits = "0123456789ABCDEF";
            url += {'%', digits[byte >> 4], digits[byte & 15]};
        }
    }
    return SDL_OpenURL(url.c_str());
#endif
}

class c_launcher
{
public:
    c_launcher(SDL_Window* window, SDL_Renderer* renderer);
    ~c_launcher();
    c_launcher(const c_launcher&) = delete;
    c_launcher& operator=(const c_launcher&) = delete;

    // Takes in what other threads finished: output, dialogs and moves.
    void update();
    void draw();
    void scale_changed();
    // False, with an explanation on screen, while something would be lost.
    bool can_close();
    // Whether the user chose to close it and the command in the way has ended.
    bool closed() const { return m_closed; }
    // Only plays this game, as a shortcut on the desktop asks for.
    void play_alone(const std::string& game);
    // A game that was started alone needs no window, unless it has to be built first or something went wrong.
    // Whether pictures are still to be loaded
    bool unfinished() const { return shows_covers() && m_thumbnails_wait; }
    bool wants_window() const;
    // Whether the command's progress is shown, with its clock and a way to cancel. A game that is played has none.
    bool measured() const;
    // The user is looking at the window.
    void seen() { m_notice.clear(); }
    // Takes the key or gamepad input that the Controls page waits for.
    bool capture(const SDL_Event& event);
    // Holds the gamepads while they are of use here, and lets go of them for a game and for other windows.
    void hold_pads();
    // Keeps the list of gamepads up to date. True for events that only concern gamepads.
    bool pad_event(const SDL_Event& event);
    // Whether a gamepad is being used right now
    bool pad_active() const;
    // Hands the gamepads' state to the interface, for the next frame.
    void feed_pads();
    // Files dropped on the window, all at once
    void dropped(const strings& paths);
    void add_games(const std::vector<fs::path>& discs);
    // Looks for a newer version. Only says so when there is one or when it was asked to.
    void look_for_update(bool asked);
    bool looks_for_updates() const { return m_auto_update == 0; }
    // This is the first start after an update.
    void updated();
    const ImVec4& clear_color() const { return m_clear_color; }

private:
    bool moving() const { return m_transfer.valid(); }
    bool busy() const { return m_process.running() || moving(); }
    float px(float value) const { return value * m_scale; }
    float right() const { return m_width - k_margin; }
    bool shows_covers() const { return m_page == e_page::library && m_cover_view; }
    // The covers take the place of the log, so the status moves down to the window's edge.
    float status_top() const { return shows_covers() ? m_height - 61 : 403; }

    void load_fonts();
    void report(std::string text, bool failed);
    void error(const std::string& message);
    void explain(std::string title, std::string text);

    void load_library();
    void select(const std::string& game);
    void load_cover();
    void set_cover(const std::string& game, const fs::path& source);
    void remove_cover();
    void remember(const std::string& game);
    void show(e_page page, const char* focus);
    // What the buttons at the top do
    void open(e_page page);
    // Pages by shoulder button, and back to the library
    void turn_page();
    void open_game_menu(ImVec2 position);
    void choose_disc(const std::string& path);
    void show_patches();
    void show_saves();
    void show_rename();
    void show_space();
    void measure_space();
    void remove_leftovers();
    // What the game is called on screen
    const std::string& title(const std::string& game) const;
    void show_slot(int slot);
    // Asks before it replaces the game's memory card.
    void replace_card(const std::string& game, const fs::path& source, const std::string& name);
    void load_sections(const strings& paths, s_sections& sections, const strings& active = {});
    void add_patch_file(const std::string& path);
    strings patch_files() const;
    bool append_section(strings& args, const s_sections& sections, const char* option);

    fs::path graphics_path(const std::string& game) const { return m_root / "games" / text_path(game) / "launcher-graphics.txt"; }
    s_graphics read_graphics(const std::string& game) const;
    bool save_graphics();

    // Without a selected game this still names the file all games share.
    fs::path controls_game() const { return m_root / "games" / (m_selected.empty() ? "none" : text_path(m_selected)); }
    void show_controls();
    void load_controls(const fs::path& path);
    bool save_controls();
    void wait_for(e_control control, bool pad);
    void stop_waiting();
    SDL_Gamepad* first_pad() const { return m_pads.empty() ? nullptr : m_pads.front(); }

    void start(const strings& args);
    void cancel();
    void cancelled();
    // Copies the progress to the taskbar.
    void show_progress();
    // Tells a user who is looking at another window how a long command ended.
    void notify(const std::string& text, bool failed);
    void finish(const c_launcher_process::s_result& result);
    void append_log(const std::string& text);
    void clear_log(const std::string& text);

    void pick(e_pick kind);
    void picked(const s_picked& result);
    void relocate(const std::string& game, const fs::path& parent);
    void finish_move();
    void play(bool fullscreen);
    // Starts the game from a quick save, or from where it was closed.
    void play_from(int slot);
    // Reads a picture at its size on screen, so that every pixel is sharp. Null when it cannot be read.
    SDL_Texture* load_picture(const fs::path& path, float w, float h);
    // Draws it in the middle of a box.
    void draw_picture(const SDL_Texture* picture, float x, float y, float w, float h);
    void show_screenshots();
    void show_shot(std::size_t index);
    void draw_screenshots();
    void make_shortcut();
    void show_backups();
    void draw_backups();
    void restore(const fs::path& path);
    void play_in_browser();
    // The games that have a native build
    strings built_games() const;
    void rebuild_all();
    void start_batch(std::deque<strings> commands);
    void finish_batch();
    void save_name();
    void delete_game();
    void import_game(bool confirmed);
    void apply_patch(bool then_play);
    void set_up(bool browser);
    void looked_for_update(const c_launcher_process::s_result& result);
    void update_launcher();
    // Asks ps2ctl for the version, and then copies what is worth telling about the last failure.
    void prepare_report();
    void copy_report(const std::string& version);
    void restart();
    // What the current command does, to begin a sentence with
    std::string task() const;

    void label(const std::string& text, float x, float y, float w, float h, float size, ImU32 color);
    bool button(const char* text, float x, float y, float w, float h, bool accent = false, bool enabled = true);
    bool input(const char* id, std::string& value, float x, float y, float w, bool enabled = true, const std::string& hint = {});
    bool combo(const char* id, int& choice, int count, const std::function<std::string(int)>& text,
               float x, float y, float w, bool enabled = true);
    bool row(const std::string& text, bool chosen, float height, float indent, ImGuiSelectableFlags flags);
    void section_combo(const char* id, s_sections& sections, float x, float y, float w);
    bool section_row(s_sections& sections, std::size_t index);

    void draw_header();
    void draw_library();
    void draw_games();
    void draw_covers();
    void draw_play_buttons(float y);
    void use_game(const std::string& game);
    void begin_choice(ImGuiMultiSelectFlags flags);
    void end_choice(const std::string& pressed);
    void take_choice(const ImGuiMultiSelectIO& io);
    bool several() const { return m_chosen.size() > 1; }
    strings chosen_games() const;
    void start_chosen(const strings& command);
    void delete_chosen();
    void check_thumbnail(const std::string& game, s_thumbnail& thumbnail);
    void forget_thumbnails();
    void draw_search();
    void draw_game_menu();
    void draw_banner();
    void draw_add_game();
    void draw_settings();
    void draw_graphics();
    void draw_controls();
    void draw_control(e_control control, float x, float y);
    void draw_patches();
    void draw_rename();
    void draw_saves();
    void draw_space();
    void draw_status();
    void draw_log();
    void draw_dialog();

    SDL_Window* m_window;
    SDL_Renderer* m_renderer;
    fs::path m_root;
    fs::path m_preferences;
    fs::path m_tool;
    std::string m_search_path;
    ImFont* m_font = nullptr;
    ImFont* m_mono = nullptr;
    ImVec4 m_clear_color;
    float m_scale = 0;
    float m_width = k_width;
    float m_height = k_height;

    e_page m_page = e_page::library;
    const char* m_focus = nullptr;
    std::vector<library_view::s_game> m_games;
    library_view::e_order m_order = library_view::e_order::name;
    bool m_cover_view = false;
    std::string m_search;
    // The game that is shown and played
    std::string m_selected;
    // What the menu works on: that game, and others chosen along with it
    std::set<std::string> m_chosen;
    // Something else than a click changed the selected game or the order, so Shift+click starts there.
    bool m_anchor_moved = true;
    std::string m_summary;
    // Empty until the game has been played with a player that keeps it
    std::string m_played, m_played_short;
    // Code found by playing that is not translated yet
    std::size_t m_new_code = 0;
    // Null without a cover and anything that could stand in for it
    SDL_Texture* m_cover = nullptr;
    bool m_cover_chosen = false;
    std::map<std::string, s_thumbnail> m_thumbnails;
    bool m_thumbnails_wait = false;
    bool m_reveal_selected = false;
    bool m_open_game_menu = false;
    ImVec2 m_menu_position;
    std::string m_status = "Ready";
    bool m_failed = false;
    std::optional<s_dialog> m_dialog;
    bool m_picking = false;

    std::string m_new_id;
    std::string m_disc;
    std::string m_import_patch;
    s_sections m_import_sections;
    std::string m_patch;
    // Used along with it
    strings m_more_patches;
    s_sections m_patch_sections;
    std::string m_active_patch;
    std::string m_llvm;
    std::string m_new_name, m_new_title;
    s_graphics m_graphics;

    // When the game's memory card was last written, in words, or empty without one
    std::string m_card_time;
    std::vector<card_files::s_copy> m_cards;
    // 0 is the card in use, the others are copies.
    std::size_t m_card = 0;
    // When each quick save was made, in words, or empty
    std::array<std::string, quick_saves::k_slots + 1> m_slots;
    std::vector<game_backup::s_backup> m_backups;
    std::size_t m_backup = 0;
    // There is a save from closing the selected game.
    bool m_can_continue = false;
    int m_slot = 1;
    SDL_Texture* m_slot_picture = nullptr;
    std::vector<screenshots::s_shot> m_shots;
    std::size_t m_shot = 0;
    SDL_Texture* m_shot_picture = nullptr;
    fs::path m_export;

    controls::s_controls m_controls;
    // Whether they are the selected game's own.
    int m_own_controls = 0;
    std::optional<s_capture> m_capture;
    // Open only while the window has the focus and no game runs, which then has them to itself.
    std::vector<SDL_Gamepad*> m_pads;
    // SDL only looks for gamepads while no game runs.
    bool m_pads_wanted = false;
    bool m_pads_started = false;
    bool m_pads_open = false;
    // Buttons still down from choosing an input must not press anything.
    bool m_pads_quiet = false;
    // A popup was open or a widget in use when the last frame ended, and what it closes should not close the page too.
    bool m_occupied = false;
    // Sticks and triggers that were already pushed when the wait began.
    std::set<std::pair<SDL_JoystickID, int>> m_pushed;

    c_launcher_process m_process;
    std::string m_command;
    std::string m_command_game;
    // Looks for updates next to whatever else is going on.
    c_launcher_process m_checker;
    std::string m_check_text;
    bool m_check_asked = false;
    // The failure of the last command, or empty after a success. Cancelling is none.
    std::string m_failure;
    std::string m_failure_game;
    // What matters of its output, because the next command of a batch replaces the log
    std::string m_failure_text;
    c_launcher_process m_reporter;
    std::string m_report_version;
    // What is new, or empty while there is no update
    std::string m_update;
    // 0 looks for updates at each start, 1 leaves it to the button.
    int m_auto_update = 0;
    bool m_browser_setup = false;
    c_launcher_progress m_progress;
    c_launcher_notice m_notice;
    bool m_cancelled = false;
    // The game itself runs, after what had to be built for it.
    bool m_playing = false;
    bool m_alone = false;
    // Close the window once the command has ended.
    bool m_closing = false;
    bool m_closed = false;
    // What the taskbar shows
    SDL_ProgressState m_bar_state = SDL_PROGRESS_STATE_NONE;
    float m_bar_value = -1;
    // Commands to run after this one, in order, as long as nothing goes wrong
    std::deque<strings> m_next;
    std::optional<s_batch> m_batch;

    // Looking at every file takes a while, so another thread does it.
    std::thread m_measurer;
    std::atomic<bool> m_measured = false, m_stop_measuring = false;
    // Something was removed since the thread began.
    bool m_measure_again = false;
    disk_space::s_report m_measuring;
    std::optional<disk_space::s_report> m_space;
    std::string m_space_game;
    std::future<std::string> m_transfer;

    fs::path m_log_path;
    std::deque<std::string> m_lines;
    // Number of the first line kept, so that lines keep their numbers.
    ImS64 m_first_line = 0;
    std::set<ImS64> m_marked;
    float m_longest_line = 0;
    bool m_following = true;
    bool m_to_latest = false;
};

c_launcher::c_launcher(SDL_Window* window, SDL_Renderer* renderer) : m_window(window), m_renderer(renderer)
{
    // Tests and moved checkouts name the workbench the way ps2ctl takes it.
    const char* root = SDL_getenv("PS2CTL_ROOT");
    m_root = root && *root ? fs::absolute(text_path(root)).lexically_normal() : text_path(PS2_SOURCE_DIR);
    m_preferences = m_root / "build" / "workbench";
    const char* base = SDL_GetBasePath();
    m_tool = text_path(base ? base : "") / "ps2ctl";
#ifdef _WIN32
    m_tool += ".exe";
    constexpr char separator = ';';
#else
    constexpr char separator = ':';
#endif
    // A start from the desktop may not have the same PATH as the build prompt.
    m_search_path = path_text(text_path(PS2_CMAKE_PATH).parent_path()) + separator +
        path_text(text_path(PS2_BUILD_TOOL).parent_path()) + separator + inherited_variable("PATH");
    m_clear_color = ImGui::ColorConvertU32ToFloat4(k_background);
    load_fonts();
    scale_changed();

    if (self_update::stage(m_tool.parent_path()).empty()) { self_update::clean(m_tool.parent_path()); }
    m_auto_update = first_line(m_preferences / "update-check.txt") == "off" ? 1 : 0;
    m_llvm = first_line(m_preferences / "llvm-root.txt");
    m_selected = first_line(m_preferences / "last-game.txt");
    m_order = library_view::order_from(first_line(m_preferences / "library-order.txt"));
    m_cover_view = first_line(m_preferences / "library-view.txt") == "covers";
    clear_log("Build and game output will appear here.");
    load_library();
    if (!m_selected.empty()) { show(e_page::library, "Play"); }
#ifdef _WIN32
    else if (m_llvm.empty()) { show(e_page::settings, "Browse..."); }
#endif
    else { show(e_page::add_game, "Browse..."); }
}

c_launcher::~c_launcher()
{
    m_stop_measuring = true;
    if (m_measurer.joinable()) { m_measurer.join(); }
    SDL_DestroyTexture(m_cover);
    forget_thumbnails();
    SDL_DestroyTexture(m_slot_picture);
    SDL_DestroyTexture(m_shot_picture);
    for (auto* pad : m_pads) { SDL_CloseGamepad(pad); }
}

void c_launcher::load_fonts()
{
    auto& fonts = *ImGui::GetIO().Fonts;
    const auto load = [&fonts](const fs::path& path, float size) -> ImFont*
    {
        std::error_code ec;
        return fs::is_regular_file(path, ec) ? fonts.AddFontFromFileTTF(path_text(path).c_str(), size) : nullptr;
    };
    // Disc images are often named in Japanese. The fonts above lack the letters,
    // so borrow them from the system. Only letters in use are ever drawn.
    const auto borrow = [&fonts]
    {
        for (const char* path : {
#if defined(_WIN32)
            "C:\\Windows\\Fonts\\YuGothM.ttc", "C:\\Windows\\Fonts\\msgothic.ttc", "C:\\Windows\\Fonts\\meiryo.ttc",
#elif defined(__APPLE__)
            "/System/Library/Fonts/ヒラギノ角ゴシック W4.ttc", "/System/Library/Fonts/Hiragino Sans GB.ttc",
            "/Library/Fonts/Arial Unicode.ttf",
#else
            "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
            "/usr/share/fonts/google-noto-sans-cjk-fonts/NotoSansCJK-Regular.ttc",
            "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf",
#endif
            })
        {
            std::error_code ec;
            if (!fs::is_regular_file(text_path(path), ec)) { continue; }
            ImFontConfig config;
            config.MergeMode = true;
            config.Flags |= ImFontFlags_NoLoadError;
            if (fonts.AddFontFromFileTTF(path, 0, &config)) { return; }
        }
    };
    const auto folder = text_path(PS2_LAUNCHER_FONTS);
    m_font = load(folder / "Roboto-Medium.ttf", k_normal);
    if (!m_font) { m_font = fonts.AddFontDefaultVector(); }
    borrow();
    m_mono = load(folder / "Cousine-Regular.ttf", k_mono);
    if (!m_mono) { m_mono = fonts.AddFontDefaultBitmap(); }
    borrow();
}

void c_launcher::scale_changed()
{
    // Pixels per window coordinate are the renderer's business. What remains is
    // how much larger the desktop wants its text, in window coordinates.
    const float density = SDL_GetWindowPixelDensity(m_window);
    const float display = SDL_GetWindowDisplayScale(m_window);
    float scale = density > 0 && display > 0 ? display / density : 1;
    // A small screen with large text still has to fit the whole window.
    constexpr float title_bar = 40;
    SDL_Rect usable;
    if (SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(m_window), &usable))
    {
        scale = std::min({scale, static_cast<float>(usable.w) / k_width, static_cast<float>(usable.h) / (k_height + title_bar)});
    }
    scale = std::clamp(scale, 0.5f, 6.0f);
    if (scale == m_scale) { return; }
    int w = static_cast<int>(k_width), h = static_cast<int>(k_height);
    float ratio = scale;
    const bool opening = m_scale == 0;
    if (!opening)
    {
        SDL_GetWindowSize(m_window, &w, &h);
        ratio = scale / m_scale;
    }
    m_scale = scale;
    SDL_SetWindowMinimumSize(m_window, static_cast<int>(px(k_width)), static_cast<int>(px(k_height)));
    SDL_SetWindowSize(m_window, static_cast<int>(std::lround(static_cast<float>(w) * ratio)),
                      static_cast<int>(std::lround(static_cast<float>(h) * ratio)));
    if (opening) { SDL_SetWindowPosition(m_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED); }

    ImGuiStyle style;
    ImGui::StyleColorsDark(&style);
    style.WindowPadding = {0, 0};
    style.WindowBorderSize = 0;
    style.FramePadding = {8, 6};
    style.PopupBorderSize = 1;
    style.PopupRounding = 3;
    style.FrameRounding = 2;
    style.DisabledAlpha = 0.45f;
    const std::pair<ImGuiCol, ImU32> colors[] = {
        {ImGuiCol_Text, k_ink}, {ImGuiCol_WindowBg, k_background}, {ImGuiCol_ChildBg, k_panel},
        {ImGuiCol_PopupBg, k_panel}, {ImGuiCol_Border, k_hover}, {ImGuiCol_FrameBg, k_field},
        {ImGuiCol_FrameBgHovered, k_hover}, {ImGuiCol_FrameBgActive, k_hover}, {ImGuiCol_Button, k_field},
        {ImGuiCol_ButtonHovered, k_hover}, {ImGuiCol_ButtonActive, k_muted}, {ImGuiCol_Header, k_chosen},
        {ImGuiCol_HeaderHovered, k_hover}, {ImGuiCol_HeaderActive, k_chosen}, {ImGuiCol_ScrollbarBg, k_panel},
        {ImGuiCol_ScrollbarGrab, k_hover}, {ImGuiCol_NavCursor, k_mint}, {ImGuiCol_TitleBg, k_field},
        {ImGuiCol_TitleBgActive, k_field}, {ImGuiCol_ModalWindowDimBg, IM_COL32(0, 0, 0, 120)},
        {ImGuiCol_InputTextCursor, k_ink}};
    for (const auto& [slot, color] : colors) { style.Colors[slot] = ImGui::ColorConvertU32ToFloat4(color); }
    style.ScaleAllSizes(m_scale);
    style.FontSizeBase = k_normal;
    style.FontScaleDpi = m_scale;
    ImGui::GetStyle() = style;
    if (!opening)
    {
        forget_thumbnails();
        load_cover();
    }
}

void c_launcher::report(std::string text, bool failed)
{
    m_status = std::move(text);
    m_failed = failed;
}

void c_launcher::error(const std::string& message)
{
    report(message, true);
    m_next.clear();
}

void c_launcher::explain(std::string title, std::string text)
{
    m_dialog = s_dialog{std::move(title), std::move(text), {}, {}, {}};
}

void c_launcher::show(e_page page, const char* focus)
{
    if (page != e_page::controls) { stop_waiting(); }
    m_page = page;
    m_focus = focus;
}

void c_launcher::load_library()
{
    m_games.clear();
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(m_root / "games", ec))
    {
        std::error_code entry_error;
        if (!entry.is_directory(entry_error)) { continue; }
        const auto name = path_text(entry.path().filename());
        // Left by a move that was cut short.
        if (name.ends_with(".moving-link") || name.ends_with(".previous-link") || name.ends_with(".moving-data"))
        {
            continue;
        }
        const auto shown = game_title::read(entry.path());
        const auto played = play_time::read(entry.path());
        m_games.push_back({name, shown.empty() ? name : shown, played.m_seconds, played.m_last});
    }
    library_view::sort(m_games, m_order);
    for (auto& [game, thumbnail] : m_thumbnails) { thumbnail.m_checked = false; }
    if (std::none_of(m_games.begin(), m_games.end(), [this](const auto& game) { return game.m_id == m_selected; }))
    {
        m_selected = m_games.empty() ? "" : m_games.front().m_id;
    }
    // A game that was just added or renamed must not be hidden.
    if (std::none_of(m_games.begin(), m_games.end(), [this](const auto& game) { return game.m_id == m_selected && library_view::matches(game, m_search); }))
    {
        m_search.clear();
    }
    auto chosen = std::move(m_chosen);
    select(m_selected);
    std::erase_if(chosen, [this](const auto& id) { return std::none_of(m_games.begin(), m_games.end(), [&id](const auto& game) { return game.m_id == id; }); });
    if (chosen.contains(m_selected)) { m_chosen = std::move(chosen); }
    m_reveal_selected = true;
}

const std::string& c_launcher::title(const std::string& game) const
{
    const auto found = std::find_if(m_games.begin(), m_games.end(), [&game](const auto& entry) { return entry.m_id == game; });
    return found == m_games.end() ? game : found->m_title;
}

void c_launcher::select(const std::string& game)
{
    m_selected = game;
    m_chosen = {game};
    m_anchor_moved = true;
    m_summary.clear();
    m_played.clear();
    m_played_short.clear();
    m_new_code = 0;
    m_can_continue = false;
    load_cover();
    if (game.empty()) { return; }
    std::error_code ec;
    m_can_continue = fs::is_regular_file(quick_saves::state(m_root / "games" / text_path(game), quick_saves::k_continue), ec);
    if (const auto played = play_time::read(m_root / "games" / text_path(game)); played.m_last)
    {
        m_played = duration_text(played.m_seconds) + " played    /    Last played " + day_text(played.m_last);
        m_played_short = duration_text(played.m_seconds) + "    /    " + day_text(played.m_last);
    }
    m_new_code = game_code::untranslated(m_root / "games" / text_path(game), m_root / "generated" / text_path(game)).value_or(0);
    int recordings = 0;
    for (const auto& entry : fs::directory_iterator(m_root / "games" / text_path(game) / "vu1", ec))
    {
        if (entry.path().extension() == ".bin") { ++recordings; }
    }
    std::ifstream table(m_root / "generated" / text_path(game) / "vu1_table.cpp");
    int programs = 0;
    for (std::string line; std::getline(table, line);)
    {
        if (line.starts_with("    {0x")) { ++programs; }
    }
    m_summary = std::to_string(recordings) + " VU1 recordings    /    " + std::to_string(programs) + " generated programs";
}

void c_launcher::load_cover()
{
    SDL_DestroyTexture(m_cover);
    m_cover = nullptr;
    m_cover_chosen = false;
    if (m_selected.empty()) { return; }
    if (const auto thumbnail = m_thumbnails.find(m_selected); thumbnail != m_thumbnails.end()) { thumbnail->second.m_checked = false; }
    const auto game = m_root / "games" / text_path(m_selected);
    const auto first = [this](const std::vector<fs::path>& pictures)
    {
        for (const auto& path : pictures)
        {
            m_cover = load_picture(path, k_cover_width, k_cover_height);
            if (m_cover) { return true; }
        }
        return false;
    };
    const auto chosen = game_cover::chosen(game);
    m_cover_chosen = !chosen.empty();
    if (!first(chosen)) { first(game_cover::stand_ins(game)); }
}

void c_launcher::set_cover(const std::string& game, const fs::path& source)
{
    const auto folder = m_root / "games" / text_path(game);
    const auto surface = picture::shrink(picture::load(source), k_cover_pixels, k_cover_pixels);
    if (!surface) { return error("Could not read that picture. Use a PNG, JPEG or BMP file."); }
    // The picture may be the very file that this replaces.
    const auto unfinished = folder / "cover.png.tmp";
    std::error_code ec;
    if (SDL_SavePNG(surface.get(), path_text(unfinished).c_str())) { fs::rename(unfinished, folder / game_cover::k_names[0], ec); }
    else { ec = std::make_error_code(std::errc::io_error); }
    if (ec)
    {
        std::error_code ignored;
        fs::remove(unfinished, ignored);
        return error("Could not save the cover for " + title(game));
    }
    load_cover();
    report("Cover saved for " + title(game), false);
}

void c_launcher::remove_cover()
{
    bool failed = false;
    for (const auto& path : game_cover::chosen(m_root / "games" / text_path(m_selected)))
    {
        std::error_code ec;
        fs::remove(path, ec);
        failed |= static_cast<bool>(ec);
    }
    load_cover();
    if (failed) { return error("Could not remove the cover of " + title(m_selected)); }
    report("Cover removed from " + title(m_selected), false);
}

void c_launcher::remember(const std::string& game)
{
    std::error_code ec;
    fs::create_directories(m_preferences, ec);
    std::ofstream(m_preferences / "last-game.txt") << game;
}

s_graphics c_launcher::read_graphics(const std::string& game) const
{
    s_graphics result;
    std::ifstream input(graphics_path(game));
    // Files from before an option end early.
    const auto next = [&input](int fallback, int most)
    {
        int value = 0;
        return input >> value && value >= 0 && value <= most ? value : fallback;
    };
    if (input)
    {
        result.m_scale = std::max(1, next(1, 3));
        result.m_upscale = next(0, 2) == 2 ? 2 : 0;
        result.m_clamp = next(0, 1);
        result.m_pause = next(0, 1);
        result.m_aspect = next(0, static_cast<int>(k_aspects.size()) - 1);
        result.m_smooth = next(0, 1);
        result.m_deinterlace = next(1, 1);
        result.m_fullscreen = next(0, 1);
        return result;
    }
    // Use the command prompt's settings until the first explicit save.
    const auto inherited = [](const char* name, int fallback)
    {
        const char* value = SDL_getenv(name);
        return value && value[0] && !value[1] ? value[0] - '0' : fallback;
    };
    result.m_scale = std::clamp(inherited(k_graphics_names[0], 1), 1, 3);
    result.m_upscale = inherited(k_graphics_names[1], 0) == 2 ? 2 : 0;
    result.m_clamp = inherited(k_graphics_names[2], 0) == 1 ? 1 : 0;
    result.m_smooth = inherited(k_graphics_names[3], 0) ? 1 : 0;
    result.m_deinterlace = inherited(k_graphics_names[4], 0) ? 0 : 1;
    return result;
}

bool c_launcher::save_graphics()
{
    const auto path = graphics_path(m_selected);
    auto temporary = path;
    temporary += ".tmp";
    std::ofstream output(temporary);
    output << m_graphics.m_scale << ' ' << m_graphics.m_upscale << ' ' << m_graphics.m_clamp << ' ' << m_graphics.m_pause
           << ' ' << m_graphics.m_aspect << ' ' << m_graphics.m_smooth << ' ' << m_graphics.m_deinterlace << ' '
           << m_graphics.m_fullscreen << '\n';
    output.close();
    if (!output.good()) { return false; }
    std::error_code ec;
    fs::rename(temporary, path, ec);
    return !ec;
}

void c_launcher::show_controls()
{
    std::error_code ec;
    m_own_controls = !m_selected.empty() && fs::is_regular_file(controls::own_file(controls_game()), ec);
    m_controls = controls::defaults();
    load_controls(m_own_controls ? controls::own_file(controls_game()) : controls::shared_file(controls_game()));
    if (m_page == e_page::controls) { return stop_waiting(); }
    show(e_page::controls, nullptr);
    if (!m_pads_started) { error("Gamepads are not available."); }
}

void c_launcher::load_controls(const fs::path& path)
{
    strings problems;
    const bool found = controls::load(path, m_controls, problems);
    if (!found || problems.empty()) { return report("Ready", false); }
    report(path_text(path.filename()) + ": " + problems.front(), true);
}

bool c_launcher::save_controls()
{
    const auto own = controls::own_file(controls_game());
    std::error_code ec;
    if (m_own_controls) { return controls::save(own, m_controls); }
    fs::create_directories(m_root / "games", ec);
    if (!controls::save(controls::shared_file(controls_game()), m_controls)) { return false; }
    // The game goes back to what the others use.
    if (!m_selected.empty()) { fs::remove(own, ec); }
    return !ec;
}

void c_launcher::wait_for(e_control control, bool pad)
{
    m_capture = s_capture{control, pad};
    m_pushed.clear();
    for (auto* gamepad : m_pads)
    {
        for (int axis = 0; axis < SDL_GAMEPAD_AXIS_COUNT; ++axis)
        {
            if (std::abs(SDL_GetGamepadAxis(gamepad, static_cast<SDL_GamepadAxis>(axis))) >= k_axis_released)
            {
                m_pushed.emplace(SDL_GetGamepadID(gamepad), axis);
            }
        }
    }
    report(std::string(pad ? "Press a gamepad button for " : "Press a key for ") + controls::control_name(control) +
           (pad && m_pads.empty() ? ". No gamepad found yet. Esc cancels." : ". Esc cancels."), false);
}

void c_launcher::stop_waiting()
{
    if (!m_capture) { return; }
    m_capture.reset();
    report("Ready", false);
}

bool c_launcher::capture(const SDL_Event& event)
{
    if (!m_capture) { return false; }
    if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_ESCAPE)
    {
        stop_waiting();
        return true;
    }
    if (m_capture->m_pad)
    {
        controls::s_pad_input input;
        if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) { input = {0, event.gbutton.button}; }
        else if (event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION)
        {
            const std::pair<SDL_JoystickID, int> axis{event.gaxis.which, event.gaxis.axis};
            const int value = event.gaxis.value;
            if (std::abs(value) < k_axis_released) { m_pushed.erase(axis); }
            if (std::abs(value) < k_axis_pushed || m_pushed.contains(axis)) { return false; }
            input = {value > 0 ? 1 : -1, event.gaxis.axis};
        }
        else { return false; }
        controls::bind_pad(m_controls, m_capture->m_control, input);
        stop_waiting();
        return true;
    }
    if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN)
    {
        // The way out for someone without the keyboard at hand
        stop_waiting();
        return true;
    }
    if (event.type != SDL_EVENT_KEY_DOWN) { return false; }
    // Enter may still be down from choosing the control.
    if (event.key.repeat) { return true; }
    if (controls::is_player_key(event.key.key))
    {
        report(std::string(SDL_GetKeyName(event.key.key)) + " already does something in the player. Press another key.", true);
    }
    else if (!*SDL_GetScancodeName(event.key.scancode)) { report("That key can't be used. Press another key.", true); }
    else
    {
        controls::bind_key(m_controls, m_capture->m_control, event.key.scancode);
        stop_waiting();
    }
    return true;
}

void c_launcher::hold_pads()
{
    if (const bool wanted = !m_process.running() || m_command != "run"; wanted != m_pads_wanted)
    {
        m_pads_wanted = wanted;
        // Quitting closes them.
        if (m_pads_started) { SDL_QuitSubSystem(SDL_INIT_GAMEPAD); }
        m_pads.clear();
        m_pads_open = false;
        m_pads_started = wanted && SDL_InitSubSystem(SDL_INIT_GAMEPAD);
        if (wanted && !m_pads_started) { SDL_Log("Gamepads: %s", SDL_GetError()); }
    }
    const bool open = m_pads_started && (SDL_GetWindowFlags(m_window) & SDL_WINDOW_INPUT_FOCUS);
    if (open == m_pads_open) { return; }
    m_pads_open = open;
    for (auto* pad : m_pads) { SDL_CloseGamepad(pad); }
    m_pads.clear();
    // Those that come later, or were not found yet, are announced.
    SDL_JoystickID* found = open ? SDL_GetGamepads(nullptr) : nullptr;
    for (const auto* id = found; id && *id; ++id)
    {
        if (auto* pad = SDL_OpenGamepad(*id)) { m_pads.push_back(pad); }
    }
    SDL_free(found);
    // What was pressed in the other window is not meant for this one.
    m_pads_quiet = true;
}

bool c_launcher::pad_event(const SDL_Event& event)
{
    const auto known = [this](SDL_JoystickID id)
    {
        return std::find_if(m_pads.begin(), m_pads.end(), [id](SDL_Gamepad* pad) { return SDL_GetGamepadID(pad) == id; });
    };
    if (event.type == SDL_EVENT_GAMEPAD_ADDED && m_pads_open && known(event.gdevice.which) == m_pads.end())
    {
        if (auto* pad = SDL_OpenGamepad(event.gdevice.which)) { m_pads.push_back(pad); }
        if (m_capture && m_capture->m_pad) { wait_for(m_capture->m_control, true); }
        return false;
    }
    if (event.type == SDL_EVENT_GAMEPAD_REMOVED)
    {
        if (const auto pad = known(event.gdevice.which); pad != m_pads.end())
        {
            SDL_CloseGamepad(*pad);
            m_pads.erase(pad);
        }
        return false;
    }
    return event.type >= SDL_EVENT_JOYSTICK_AXIS_MOTION && event.type < SDL_EVENT_FINGER_DOWN;
}

bool c_launcher::pad_active() const
{
    return std::any_of(m_pads.begin(), m_pads.end(), [](SDL_Gamepad* pad)
    {
        for (int button = 0; button < SDL_GAMEPAD_BUTTON_COUNT; ++button)
        {
            if (SDL_GetGamepadButton(pad, static_cast<SDL_GamepadButton>(button))) { return true; }
        }
        return std::max(std::abs(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX)),
                        std::abs(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY))) >= k_axis_released;
    });
}

void c_launcher::feed_pads()
{
    auto& io = ImGui::GetIO();
    if (m_pads.empty()) { io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad; }
    else
    {
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        // Where A is on the right, it is still the button that confirms.
        io.ConfigNavSwapGamepadButtons = SDL_GetGamepadButtonLabel(first_pad(), SDL_GAMEPAD_BUTTON_EAST) == SDL_GAMEPAD_BUTTON_LABEL_A;
    }
    if (m_capture) { m_pads_quiet = true; }
    else if (!pad_active()) { m_pads_quiet = false; }

    const auto down = [this](SDL_GamepadButton button)
    {
        return !m_pads_quiet && std::any_of(m_pads.begin(), m_pads.end(), [button](SDL_Gamepad* pad) { return SDL_GetGamepadButton(pad, button); });
    };
    // The left stick moves the selection too, one way at a time.
    int x = 0, y = 0;
    for (auto* pad : m_pads)
    {
        const int right = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX), below = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY);
        if (m_pads_quiet || std::max(std::abs(right), std::abs(below)) < k_axis_pushed) { continue; }
        if (std::abs(right) > std::abs(below)) { x = right; }
        else { y = below; }
    }
    io.AddKeyEvent(ImGuiKey_GamepadDpadLeft, down(SDL_GAMEPAD_BUTTON_DPAD_LEFT) || x < 0);
    io.AddKeyEvent(ImGuiKey_GamepadDpadRight, down(SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || x > 0);
    io.AddKeyEvent(ImGuiKey_GamepadDpadUp, down(SDL_GAMEPAD_BUTTON_DPAD_UP) || y < 0);
    io.AddKeyEvent(ImGuiKey_GamepadDpadDown, down(SDL_GAMEPAD_BUTTON_DPAD_DOWN) || y > 0);
    io.AddKeyEvent(ImGuiKey_GamepadFaceDown, down(SDL_GAMEPAD_BUTTON_SOUTH));
    io.AddKeyEvent(ImGuiKey_GamepadFaceRight, down(SDL_GAMEPAD_BUTTON_EAST));
    io.AddKeyEvent(ImGuiKey_GamepadFaceUp, down(SDL_GAMEPAD_BUTTON_NORTH));
    io.AddKeyEvent(ImGuiKey_GamepadL1, down(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER));
    io.AddKeyEvent(ImGuiKey_GamepadR1, down(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER));
}

void c_launcher::dropped(const strings& paths)
{
    if (paths.empty() || m_dialog) { return; }
    if (busy()) { return explain("PS2 Web Recomp", "Wait for the current command to finish, then drop the file again."); }
    std::vector<fs::path> files;
    for (const auto& path : paths) { files.push_back(text_path(path)); }
    // Without the tracks that a cue sheet names
    const auto discs = new_games::discs(files);
    if (discs.size() > 1)
    {
        stop_waiting();
        return add_games(discs);
    }
    const auto chosen = discs.empty() ? paths.front() : path_text(discs.front());
    const auto path = text_path(chosen);
    const auto kind = extension(path);
    const auto any = [&kind](std::initializer_list<std::string_view> kinds) { return std::find(kinds.begin(), kinds.end(), kind) != kinds.end(); };
    stop_waiting();
    // A disc can come in a ZIP too, so the name or the page tells.
    if (kind == ".zip" && (m_page == e_page::backups || !game_backup::named(path).m_id.empty()))
    {
        show_backups();
        restore(path);
    }
    else if (any({".iso", ".bin", ".img", ".cue", ".chd", ".zip", ".7z"}))
    {
        choose_disc(chosen);
        show(e_page::add_game, "Import and play");
        report("Ready to import " + path_text(path.filename()), false);
    }
    else if (any({".pnach"}))
    {
        if (m_page == e_page::add_game || m_selected.empty())
        {
            show(e_page::add_game, nullptr);
            m_import_patch = chosen;
            return load_sections({m_import_patch}, m_import_sections);
        }
        show_patches();
        m_patch = chosen;
        m_more_patches.clear();
        load_sections(patch_files(), m_patch_sections);
    }
    else if (any({".png", ".jpg", ".jpeg", ".bmp"}))
    {
        if (m_selected.empty()) { return error("Add a game first, then drop its cover here."); }
        show(e_page::library, nullptr);
        set_cover(m_selected, path);
    }
    else if (any({".ps2"}))
    {
        if (m_selected.empty()) { return error("Add a game first, then drop its memory card here."); }
        show_saves();
        replace_card(m_selected, path, path_text(path.filename()));
    }
    else { error("Drop a disc image, a PNACH file, a memory card or a cover picture here."); }
}

void c_launcher::start(const strings& args)
{
    if (busy() || args.empty()) { return; }
    const auto& command = args.front();
    std::vector<std::pair<std::string, std::string>> environment{{"PATH", m_search_path}};
    // The server opens the user's browser, which must outlive it.
    if (command != "serve") { environment.emplace_back("PS2CTL_PROCESS_TREE", "1"); }
    strings line{path_text(m_tool)};
    line.insert(line.end(), args.begin(), args.end());
    if (command == "run" && args.size() > 1)
    {
        const auto config = read_graphics(args[1]);
        const int values[] = {config.m_scale, config.m_upscale, config.m_clamp, config.m_smooth, config.m_deinterlace ? 0 : 1};
        for (std::size_t i = 0; i < k_graphics_names.size(); ++i)
        {
            environment.emplace_back(k_graphics_names[i], std::to_string(values[i]));
        }
        if (config.m_pause) { line.emplace_back("--pause-unfocused"); }
        // This one comes after the patch's, which ps2ctl puts first.
        if (config.m_aspect) { line.insert(line.end(), {"--aspect", k_aspects[static_cast<std::size_t>(config.m_aspect)]}); }
        if (config.m_fullscreen && std::find(args.begin(), args.end(), "--fullscreen") == args.end())
        {
            line.emplace_back("--fullscreen");
        }
    }
    std::error_code ec;
    fs::create_directories(m_preferences, ec);
    // The command inherits the folder. A file dialog can have changed ours.
    fs::current_path(m_root, ec);
    m_log_path = m_preferences / ("launcher-" + command + ".log");
    if (const auto problem = m_process.start(line, environment, m_log_path, wake); !problem.empty())
    {
        return error(problem);
    }
    m_command = command;
    m_cancelled = false;
    m_playing = false;
    if (m_batch) { ++m_batch->m_started; }
    else { m_failure.clear(); }
    m_progress.start(clock_now());
    m_command_game = args.size() < 2 || args[1].starts_with("--") ? "" : command == "restore" ? game_backup::named(text_path(args[1])).m_id : args[1];
    m_browser_setup = command == "setup" && std::find(args.begin(), args.end(), "--native-only") == args.end();
    clear_log("");
    report(command == "serve" ? "Browser server    /    " + title(m_command_game) :
           command == "run" ? "Native session    /    " + title(m_command_game) :
           command == "backup" ? "Backing up " + title(m_command_game) :
           command == "restore" ? "Restoring " + (m_command_game.empty() ? "a game" : title(m_command_game)) :
           command == "delete" ? "Deleting " + title(m_command_game) :
           command == "port" ? "Importing " + title(m_command_game) :
           command == "improve" ? "Improving " + title(m_command_game) :
           command == "update" ? "Updating the launcher" :
           command == "space" ? "Freeing disk space" :
           m_browser_setup ? "Preparing native and browser tools" :
           command == "setup" ? "Preparing native tools" : "Building " + title(m_command_game), false);
}

void c_launcher::update()
{
    if (m_process.running())
    {
        append_log(m_process.take());
        if (const auto result = m_process.finish())
        {
            append_log(m_process.take());
            finish(*result);
        }
    }
    if (m_checker.running())
    {
        m_check_text += m_checker.take();
        if (const auto result = m_checker.finish())
        {
            m_check_text += m_checker.take();
            looked_for_update(*result);
        }
    }
    if (m_reporter.running())
    {
        m_report_version += m_reporter.take();
        if (m_reporter.finish()) { copy_report(m_report_version + m_reporter.take()); }
    }
    if (m_measured.exchange(false))
    {
        m_measurer.join();
        m_space = std::move(m_measuring);
        if (std::exchange(m_measure_again, false)) { measure_space(); }
    }
    std::vector<s_picked> results;
    {
        const std::lock_guard lock(g_picked_mutex);
        results.swap(g_picked);
    }
    for (const auto& result : results) { picked(result); }
    show_progress();
    if (moving() && m_transfer.wait_for(std::chrono::seconds(0)) == std::future_status::ready) { finish_move(); }
}

bool c_launcher::measured() const
{
    // Half a deletion helps nobody, so it cannot be cancelled either.
    return m_process.running() && m_command != "serve" && m_command != "delete" &&
        (m_command != "run" || (!m_playing && (m_progress.total() || !m_progress.stage().empty())));
}

void c_launcher::cancel()
{
    m_cancelled = true;
    m_process.stop();
}

std::string c_launcher::task() const
{
    return m_command == "setup" ? "The setup" : m_command == "update" ? "The update" :
        m_command == "backup" ? "The backup of " + title(m_command_game) : m_command == "restore" ? "Restoring the backup" : "Building " + title(m_command_game);
}

void c_launcher::cancelled()
{
    m_next.clear();
    m_batch.reset();
    if (const auto folder = m_tool.parent_path(); m_command == "update" && self_update::stage(folder) == "build")
    {
        self_update::restore(folder);
        self_update::mark(folder, "source");
    }
    // Windows can take a moment to let go of an ended program's files.
    for (int i = 0; !m_command_game.empty() && i < 20 && !game_files::remove_unfinished(m_root, m_command_game); ++i) { SDL_Delay(50); }
    for (int i = 0; m_command == "restore" && i < 20 && !game_backup::clear_unfinished(m_root); ++i) { SDL_Delay(50); }
    load_library();
    if (m_page == e_page::patches && !m_selected.empty()) { show_patches(); }
    report(m_command == "backup" ? "Backup cancelled" :
           m_command == "restore" ? "Restore cancelled. The library stays as it was." :
           m_command == "setup" ? "Setup cancelled. Start it again to continue." :
           m_command == "update" ? "Update cancelled. The launcher stays as it was." :
           m_command == "port" ? "Import cancelled. Import again to continue." :
           "Build cancelled. The next one continues from here.", false);
    m_closed = m_closing;
}

void c_launcher::show_progress()
{
    const auto state = !measured() ? SDL_PROGRESS_STATE_NONE :
        m_progress.total() ? SDL_PROGRESS_STATE_NORMAL : SDL_PROGRESS_STATE_INDETERMINATE;
    if (state != m_bar_state) { SDL_SetWindowProgressState(m_window, m_bar_state = state); }
    const float value = std::floor(m_progress.fraction() * 100) / 100;
    if (state == SDL_PROGRESS_STATE_NORMAL && value != m_bar_value) { SDL_SetWindowProgressValue(m_window, m_bar_value = value); }
}

void c_launcher::notify(const std::string& text, bool failed)
{
    if (m_command == "run" || m_command == "serve" || m_command == "delete" || m_command == "space" || m_progress.elapsed(clock_now()) < k_long_command ||
        (SDL_GetWindowFlags(m_window) & SDL_WINDOW_INPUT_FOCUS))
    {
        return;
    }
    m_notice.show(m_window, failed ? "Something went wrong" : "All done", text, failed);
}

void c_launcher::finish(const c_launcher_process::s_result& result)
{
    if (std::exchange(m_alone, false) && !m_cancelled && (!result.m_exit_code || result.m_stopped))
    {
        m_closed = true;
        return;
    }
    if (!result.m_logged) { explain("Output capture", "The activity log may be incomplete."); }
    if (m_cancelled) { return cancelled(); }
    if (result.m_exit_code && !result.m_stopped)
    {
        // A game that crashed was still played, and may have a new place in the list.
        if (m_command == "run") { load_library(); }
        if (m_failure.empty())
        {
            m_failure = "ps2ctl " + m_command + (m_command_game.empty() ? "" : " " + m_command_game) + " failed (" + std::to_string(result.m_exit_code) + ")";
            m_failure_game = m_command_game;
            m_failure_text = error_report::failing_part(m_lines);
        }
        if (m_batch)
        {
            // One game that does not build is no reason to leave out the others.
            m_batch->m_failed.push_back(m_command_game);
            return finish_batch();
        }
        notify(task() + " failed. The activity log says why.", true);
        return error("Command failed (" + std::to_string(result.m_exit_code) + "). See the activity log.");
    }
    if (m_batch) { return finish_batch(); }
    if (!m_next.empty())
    {
        const auto next = std::move(m_next.front());
        m_next.pop_front();
        notify(title(m_command_game) + (next.front() == "run" ? " is ready and starts now." : " is ready. Its page opens in the browser."), false);
        if (next.front() == "run")
        {
            m_selected = next[1];
            remember(m_selected);
            show(e_page::library, "Play");
            load_library();
        }
        return start(next);
    }
    report("Ready", false);
    if (m_command == "update") { return restart(); }
    if (m_command == "setup")
    {
        report(m_browser_setup ? "Native and browser tools ready" : "Native tools ready", false);
    }
    else if (m_command == "backup")
    {
        report("Verified backup saved in backups", false);
    }
    else if (m_command == "restore")
    {
        // Its display name came along with it.
        load_library();
        if (!m_command_game.empty()) { select(m_command_game); }
        report((m_command_game.empty() ? "The game" : title(m_command_game)) + " is back in the library", false);
    }
    else if (m_command == "delete")
    {
        std::error_code ec;
        const auto recent = m_preferences / "last-game.txt";
        if (first_line(recent) == m_command_game) { fs::remove(recent, ec); }
        report("Deleted " + title(m_command_game), false);
    }
    else if (m_command == "improve")
    {
        report(title(m_command_game) + " has all the code found so far", false);
    }
    else if (m_command == "space")
    {
        report(m_command_game.empty() ? "Leftovers removed" : "Builds removed. The next play compiles " + title(m_command_game) + " again.", false);
    }
    notify(m_command == "setup" ? m_status + "." : m_command == "backup" ? "The backup of " + title(m_command_game) + " is saved." : m_command == "restore" ? m_status + "." :
           title(m_command_game) + " is ready.", false);
    load_library();
    if (m_page == e_page::patches && !m_selected.empty()) { show_patches(); }
    if (m_page == e_page::saves && !m_selected.empty()) { show_saves(); }
    if (m_page == e_page::space) { measure_space(); }
    if (m_page == e_page::backups) { show_backups(); }
}

void c_launcher::clear_log(const std::string& text)
{
    m_lines.clear();
    m_marked.clear();
    m_first_line = 0;
    m_longest_line = 0;
    append_log(text);
}

void c_launcher::append_log(const std::string& text)
{
    if (text.empty()) { return; }
    for (std::size_t start = 0; start < text.size();)
    {
        const auto end = std::min(text.find('\n', start), text.size());
        auto line = text.substr(start, end - start);
        // Nothing a game prints may be taken for a build.
        if (m_command == "run" && line == "Starting " + m_command_game + "...") { m_playing = true; }
        if (!m_playing) { m_progress.line(line, clock_now()); }
        const bool percent = c_launcher_progress::is_percent(line);
        // The font has no picture for a tab, and columns should line up.
        for (std::size_t tab; (tab = line.find('\t')) != std::string::npos;) { line.replace(tab, 1, 8 - tab % 8, ' '); }
        m_longest_line = std::max(m_longest_line,
            m_mono->CalcTextSizeA(k_mono, FLT_MAX, 0, line.data(), line.data() + line.size()).x);
        if (percent && !m_lines.empty() && c_launcher_progress::is_percent(m_lines.back())) { m_lines.back() = std::move(line); }
        else { m_lines.push_back(std::move(line)); }
        start = end + 1;
    }
    while (m_lines.size() > k_log_lines)
    {
        m_lines.pop_front();
        m_marked.erase(m_first_line++);
    }
    if (m_following) { m_to_latest = true; }
}

void c_launcher::load_sections(const strings& paths, s_sections& sections, const strings& active)
{
    sections = {};
    std::vector<fs::path> files;
    for (const auto& path : paths) { if (!path.empty()) { files.push_back(text_path(path)); } }
    if (files.empty()) { return; }
    try
    {
        auto parsed = ps2ctl::read_pnach(files, {});
        sections.m_ungrouped = !parsed.m_patches.empty();
        sections.m_names = std::move(parsed.m_sections);
        for (const auto& name : sections.m_names) { sections.m_chosen.push_back(std::find(active.begin(), active.end(), name) != active.end()); }
        if (sections.m_names.size() == 1 && !sections.m_ungrouped) { sections.m_chosen[0] = true; }
        if (sections.m_names.empty() && !sections.m_ungrouped) { return error("No patches for the PS2's main processor in this file."); }
        report(!sections.m_ungrouped && sections.chosen().empty() ? "Choose one or more patch sections." : "Ready", false);
    }
    catch (const std::exception& ex)
    {
        error(ex.what());
    }
}

strings c_launcher::patch_files() const
{
    strings files{m_patch};
    files.insert(files.end(), m_more_patches.begin(), m_more_patches.end());
    return files;
}

void c_launcher::add_patch_file(const std::string& path)
{
    const auto chosen = m_patch_sections.chosen();
    if (m_patch.empty())
    {
        m_patch = path;
        return load_sections(patch_files(), m_patch_sections);
    }
    s_sections added;
    load_sections({path}, added);
    if (added.m_names.empty() && !added.m_ungrouped) { return; }
    // Two sections with one name could not be told apart.
    for (const auto& name : added.m_names)
    {
        if (std::find(m_patch_sections.m_names.begin(), m_patch_sections.m_names.end(), name) != m_patch_sections.m_names.end())
        {
            return error("There is already a section named " + name + ". Use Browse to replace the file.");
        }
    }
    m_more_patches.push_back(path);
    load_sections(patch_files(), m_patch_sections, chosen);
}

bool c_launcher::append_section(strings& args, const s_sections& sections, const char* option)
{
    const auto chosen = sections.chosen();
    if (chosen.empty() && !sections.m_ungrouped)
    {
        error("Choose a supported PNACH section first.");
        return false;
    }
    for (const auto& name : chosen) { args.insert(args.end(), {option, name}); }
    return true;
}

void c_launcher::show_patches()
{
    show(e_page::patches, nullptr);
    const auto game = m_root / "games" / text_path(m_selected);
    const auto source = game / "patch-source.pnach";
    std::error_code ec;
    m_patch = fs::is_regular_file(source, ec) ? path_text(source) : "";
    std::ifstream selection(game / "patch-selection.txt");
    std::string aspect;
    std::getline(selection, aspect);
    strings active;
    std::string names;
    for (std::string section; std::getline(selection, section);)
    {
        if (section.empty()) { continue; }
        names += (names.empty() ? "" : ", ") + section;
        active.push_back(std::move(section));
    }
    m_active_patch = fs::exists(game / "patch-pending", ec) ? "Rebuild incomplete" :
        !fs::exists(game / "patches.txt", ec) ? "Off" : names.empty() ? "Custom writes" : names;
    m_more_patches.clear();
    load_sections(patch_files(), m_patch_sections, active);
}

void c_launcher::show_space()
{
    show(e_page::space, nullptr);
    report("Ready", false);
    m_space.reset();
    m_space_game = m_selected;
    measure_space();
}

void c_launcher::measure_space()
{
    if (m_measurer.joinable())
    {
        m_measure_again = true;
        return;
    }
    m_measurer = std::thread([this]
    {
        try { m_measuring = disk_space::measure(m_root, m_stop_measuring); }
        catch (const std::exception&) { m_measuring = {}; }
        m_measured = true;
        wake();
    });
}

void c_launcher::remove_leftovers()
{
    constexpr std::size_t most = 12;
    std::string names;
    const auto& found = m_space->m_leftovers;
    for (std::size_t i = 0; i < std::min(found.size(), most); ++i) { names += "\n  -  " + found[i]; }
    if (found.size() > most) { names += "\n  and " + std::to_string(found.size() - most) + " more"; }
    m_dialog = s_dialog{"Disk space", "Remove these builds and translated code? Their games are not in the library any more.\n" + names +
        "\n\nThis frees " + disk_space::bytes_text(m_space->m_leftover_bytes) + ". No game files, saves or backups are removed.", "Remove",
        [this] { start({"space", "--remove-leftovers", "--yes"}); }};
}

void c_launcher::show_rename()
{
    m_new_name = m_selected;
    m_new_title = game_title::read(m_root / "games" / text_path(m_selected));
    show(e_page::rename, "##title");
}

void c_launcher::show_saves()
{
    show(e_page::saves, nullptr);
    report("Ready", false);
    const auto folder = m_root / "games" / text_path(m_selected);
    const auto card = card_files::card(folder, m_selected);
    const auto written = [](const fs::path& path) -> std::string
    {
        SDL_PathInfo info{};
        if (!SDL_GetPathInfo(path_text(path).c_str(), &info)) { return {}; }
        return card_files::stamp_text(card_files::stamp_of(static_cast<std::time_t>(SDL_NS_TO_SECONDS(info.modify_time))));
    };
    m_card_time = card_files::problem(card).empty() ? written(card) : "";
    quick_saves::move_old(folder);
    for (int slot = 0; slot <= quick_saves::k_slots; ++slot) { m_slots[static_cast<std::size_t>(slot)] = written(quick_saves::state(folder, slot)); }
    show_slot(quick_saves::latest(folder, true));
    m_cards = card_files::copies(folder);
    m_card = 0;
}

void c_launcher::show_slot(int slot)
{
    m_slot = slot;
    SDL_DestroyTexture(m_slot_picture);
    m_slot_picture = nullptr;
    for (const bool png : {true, false})
    {
        if (!m_slot_picture) { m_slot_picture = load_picture(quick_saves::picture(m_root / "games" / text_path(m_selected), slot, png), k_slot_width, k_slot_height); }
    }
}

SDL_Texture* c_launcher::load_picture(const fs::path& path, float w, float h)
{
    const float pixels = m_scale * SDL_GetWindowPixelDensity(m_window);
    const auto surface = picture::shrink(picture::load(path), static_cast<int>(w * pixels), static_cast<int>(h * pixels));
    return surface ? SDL_CreateTextureFromSurface(m_renderer, surface.get()) : nullptr;
}

void c_launcher::draw_picture(const SDL_Texture* picture, float x, float y, float w, float h)
{
    const auto origin = ImGui::GetWindowPos();
    const auto at = [&](float left, float top) { return ImVec2{origin.x + px(left), origin.y + px(top)}; };
    ImGui::GetWindowDrawList()->AddRectFilled(at(x, y), at(x + w, y + h), k_panel);
    if (!picture) { return; }
    const float density = m_scale * SDL_GetWindowPixelDensity(m_window);
    const float width = static_cast<float>(picture->w) / density, height = static_cast<float>(picture->h) / density;
    const float left = x + (w - width) / 2, top = y + (h - height) / 2;
    ImGui::GetWindowDrawList()->AddImage(static_cast<ImTextureID>(reinterpret_cast<std::intptr_t>(picture)), at(left, top), at(left + width, top + height));
}

void c_launcher::show_screenshots()
{
    m_shots = screenshots::list(m_root / "games" / text_path(m_selected));
    show_shot(0);
    if (m_page == e_page::screenshots) { return; }
    show(e_page::screenshots, nullptr);
    report("Ready", false);
}

void c_launcher::show_shot(std::size_t index)
{
    m_shot = index;
    SDL_DestroyTexture(m_shot_picture);
    m_shot_picture = index < m_shots.size() ? load_picture(m_shots[index].m_path, k_shot_width, k_shot_height) : nullptr;
}

#ifdef _WIN32
// Makes an icon with the picture in the middle, for a shortcut.
static bool save_icon(const fs::path& source, const fs::path& target)
{
    constexpr int side = 256;
    const auto image = picture::shrink(picture::load(source), side, side);
    const picture::t_surface square(SDL_CreateSurface(side, side, SDL_PIXELFORMAT_RGBA32));
    if (!image || !square) { return false; }
    const SDL_Rect place{(side - image->w) / 2, (side - image->h) / 2, image->w, image->h};
    SDL_SetSurfaceBlendMode(image.get(), SDL_BLENDMODE_NONE);
    SDL_IOStream* stream = SDL_IOFromDynamicMem();
    std::string png;
    if (stream && SDL_BlitSurface(image.get(), nullptr, square.get(), &place) && SDL_SavePNG_IO(square.get(), stream, false))
    {
        png.resize(static_cast<std::size_t>(std::max<Sint64>(SDL_TellIO(stream), 0)));
        SDL_SeekIO(stream, 0, SDL_IO_SEEK_SET);
        png.resize(SDL_ReadIO(stream, png.data(), png.size()));
    }
    if (stream) { SDL_CloseIO(stream); }
    return !png.empty() && std::ofstream(target, std::ios::binary) << desktop_shortcut::icon_text(png);
}
#endif

// Puts a picture on the clipboard, as the two kinds that programs paste.
static bool copy_picture(const fs::path& path)
{
    const auto surface = picture::load(path);
    if (!surface) { return false; }
    using t_data = std::array<std::vector<char>, 2>;
    static constexpr const char* k_kinds[] = {"image/png", "image/bmp"};
    auto data = std::make_unique<t_data>();
    const picture::t_surface plain(SDL_ConvertSurface(surface.get(), SDL_PIXELFORMAT_BGR24));
    for (std::size_t i = 0; plain && i < data->size(); ++i)
    {
        SDL_IOStream* stream = SDL_IOFromDynamicMem();
        if (!stream) { return false; }
        if (i ? SDL_SaveBMP_IO(plain.get(), stream, false) : SDL_SavePNG_IO(plain.get(), stream, false))
        {
            (*data)[i].resize(static_cast<std::size_t>(std::max<Sint64>(SDL_TellIO(stream), 0)));
            SDL_SeekIO(stream, 0, SDL_IO_SEEK_SET);
            (*data)[i].resize(SDL_ReadIO(stream, (*data)[i].data(), (*data)[i].size()));
        }
        SDL_CloseIO(stream);
        if ((*data)[i].empty()) { return false; }
    }
    if (!plain) { return false; }
    // SDL asks for the data while this program has the clipboard, and frees it afterwards, also when this fails.
    return SDL_SetClipboardData([](void* user, const char* kind, std::size_t* size) -> const void*
    {
        const auto& parts = *static_cast<const t_data*>(user);
        *size = 0;
        if (!kind) { return nullptr; }
        const auto& part = parts[std::string_view(kind) == k_kinds[0] ? 0 : 1];
        *size = part.size();
        return part.data();
    }, [](void* user) { delete static_cast<t_data*>(user); }, data.release(), const_cast<const char**>(k_kinds), 2);
}

void c_launcher::draw_screenshots()
{
    const float edge = right(), x = edge - 180, left = 278;
    label("Screenshots    /    " + title(m_selected), 26, 72, edge - 26, 46, k_title, k_ink);
    ImGui::SetCursorPos({px(k_margin), px(126)});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{0, 0});
    ImGui::BeginChild("screenshots", {px(240), px(k_shot_height)}, ImGuiChildFlags_NavFlattened);
    for (std::size_t i = 0; i < m_shots.size(); ++i)
    {
        ImGui::PushID(static_cast<int>(i));
        if (row(m_shots[i].m_text, i == m_shot, px(29), 8, ImGuiSelectableFlags_SelectOnNav) && i != m_shot) { show_shot(i); }
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    if (m_shots.empty()) { label("None yet", 34, 128, 200, 28, k_normal, k_muted); }
    draw_picture(m_shot_picture, left, 126, k_shot_width, k_shot_height);
    const auto folder = m_root / "games" / text_path(m_selected);
    const bool any = m_shot < m_shots.size();
    const auto path = any ? m_shots[m_shot].m_path : fs::path();
    if (button("Copy", x, 126, 180, 40, any, any))
    {
        if (copy_picture(path)) { report("Copied. Paste it anywhere.", false); }
        else { error("Could not copy the screenshot"); }
    }
    if (button("Use as cover", x, 174, 180, 40, false, any)) { set_cover(m_selected, path); }
    if (button("Open", x, 222, 180, 40, false, any) && !open_path(path)) { error(std::string("Could not open the screenshot: ") + SDL_GetError()); }
    if (button("Folder", x, 270, 180, 40, false, any) && !open_path(screenshots::folder_of(folder))) { error(std::string("Could not open the folder: ") + SDL_GetError()); }
    if (button("Delete...", x, 318, 180, 40, false, any))
    {
        m_dialog = s_dialog{"Screenshot", "Delete the screenshot from " + m_shots[m_shot].m_text + "?\n\nThis cannot be undone.", "Delete",
            [this, path, at = m_shot]
            {
                std::error_code ec;
                const bool gone = fs::remove(path, ec);
                show_screenshots();
                // The next older one, to go through them
                if (!m_shots.empty()) { show_shot(std::min(at, m_shots.size() - 1)); }
                // It may have been the one that stands in for a cover.
                load_cover();
                if (!gone) { return error("Could not delete the screenshot"); }
                report("Screenshot deleted", false);
            }};
    }
    label("F12 takes one while you play, and so does the menu that Esc or Start and Select open.", 27, 364, edge - 27, 24, k_small, k_muted);
}

void c_launcher::replace_card(const std::string& game, const fs::path& source, const std::string& name)
{
    if (const auto problem = card_files::problem(source); !problem.empty()) { return explain("Memory card", name + "\n\n" + problem); }
    m_dialog = s_dialog{"Memory card", "Use " + name + " as the memory card of " + title(game) + "?\n\n"
        "The game then has the saves on that card. The current card stays in the list, so you can go back to it.", "Use this card",
        [this, game, source]
        {
            const auto problem = card_files::replace(m_root / "games" / text_path(game), game, source);
            if (m_page == e_page::saves) { show_saves(); }
            if (!problem.empty()) { return explain("Memory card", problem); }
            report("Memory card replaced for " + title(game), false);
        }};
}

void c_launcher::pick(e_pick kind)
{
    if (m_picking) { return; }
    static constexpr SDL_DialogFileFilter k_discs[] = {
        {"Disc images and archives", "iso;bin;img;cue;chd;zip;7z"}, {"All files", "*"}};
    static constexpr SDL_DialogFileFilter k_patches[] = {{"PCSX2 patches", "pnach"}, {"All files", "*"}};
    static constexpr SDL_DialogFileFilter k_pictures[] = {{"Pictures", "png;jpg;jpeg;bmp"}, {"All files", "*"}};
    static constexpr SDL_DialogFileFilter k_cards[] = {{"PS2 memory cards", "ps2"}, {"All files", "*"}};
    static constexpr SDL_DialogFileFilter k_backups[] = {{"Backups", "zip"}, {"All files", "*"}};
    static constexpr SDL_DialogFileFilter k_compilers[] = {{"LLVM compiler", "exe"}};
    m_picking = true;
    auto* request = new s_picked{kind, m_selected, {}, {}, {}};
    switch (kind)
    {
    case e_pick::disc:
        SDL_ShowOpenFileDialog(dialog_closed, request, m_window, k_discs, 2, nullptr, true);
        break;
    case e_pick::import_patch:
    case e_pick::patch:
    case e_pick::more_patches:
        SDL_ShowOpenFileDialog(dialog_closed, request, m_window, k_patches, 2, nullptr, false);
        break;
    case e_pick::compiler:
        SDL_ShowOpenFileDialog(dialog_closed, request, m_window, k_compilers, 1, nullptr, false);
        break;
    case e_pick::cover:
        SDL_ShowOpenFileDialog(dialog_closed, request, m_window, k_pictures, 2, nullptr, false);
        break;
    case e_pick::card:
        SDL_ShowOpenFileDialog(dialog_closed, request, m_window, k_cards, 2, nullptr, false);
        break;
    case e_pick::backup:
        SDL_ShowOpenFileDialog(dialog_closed, request, m_window, k_backups, 2, path_text(game_backup::folder_of(m_root)).c_str(), false);
        break;
    case e_pick::export_card:
        SDL_ShowSaveFileDialog(dialog_closed, request, m_window, k_cards, 1, (m_selected + ".ps2").c_str());
        break;
    case e_pick::destination:
        SDL_ShowOpenFolderDialog(dialog_closed, request, m_window, nullptr, false);
        break;
    }
}

void c_launcher::picked(const s_picked& result)
{
    m_picking = false;
    if (!result.m_problem.empty())
    {
#ifdef __linux__
        SDL_Log("File dialog: %s", result.m_problem.c_str());
        return error(result.m_kind == e_pick::destination ? "No file dialog found. Install zenity to choose a folder." :
                     result.m_kind == e_pick::card ? "No file dialog found. Install zenity, or drop the card on this window." :
                     result.m_kind == e_pick::export_card ? "No file dialog found. Install zenity, or copy the card from the game's folder." :
                     result.m_kind == e_pick::cover ? "No file dialog found. Install zenity, or drop the picture on this window." :
                     result.m_kind == e_pick::backup ? "No file dialog found. Install zenity, or drop the backup on this window." :
                     "No file dialog found. Install zenity, or enter the path.");
#else
        return error("Could not open the file dialog: " + result.m_problem);
#endif
    }
    if (result.m_path.empty()) { return; }
    const auto path = text_path(result.m_path);
    switch (result.m_kind)
    {
    case e_pick::disc:
        if (result.m_paths.size() > 1) { return dropped(result.m_paths); }
        choose_disc(result.m_path);
        break;
    case e_pick::cover:
        set_cover(result.m_game, path);
        break;
    case e_pick::import_patch:
        m_import_patch = result.m_path;
        load_sections({m_import_patch}, m_import_sections);
        break;
    case e_pick::patch:
        m_patch = result.m_path;
        m_more_patches.clear();
        load_sections(patch_files(), m_patch_sections);
        break;
    case e_pick::more_patches:
        add_patch_file(result.m_path);
        break;
    case e_pick::compiler:
        m_llvm = path_text(path.parent_path().parent_path());
        break;
    case e_pick::card:
        replace_card(result.m_game, path, path_text(path.filename()));
        break;
    case e_pick::backup:
        restore(path);
        break;
    case e_pick::export_card:
    {
        auto target = path;
        if (!target.has_extension()) { target += ".ps2"; }
        if (!card_files::copy_whole(m_export, target)) { return error("Could not write " + path_text(target)); }
        report("Memory card saved as " + path_text(target.filename()), false);
        break;
    }
    case e_pick::destination:
        m_dialog = s_dialog{"Move game", "Move the disc, saves, patches and recordings to\n" +
            path_text(path / text_path(result.m_game)) + "?\n\nGenerated code and builds stay here. "
            "Close any other programs using this game first.", "Move",
            [this, game = result.m_game, path] { relocate(game, path); }};
        break;
    }
}

void c_launcher::choose_disc(const std::string& path)
{
    // A name the user typed stays.
    if (m_new_id.empty() || m_new_id == suggested_id(text_path(m_disc))) { m_new_id = suggested_id(text_path(path)); }
    m_disc = path;
}

void c_launcher::add_games(const std::vector<fs::path>& discs)
{
    const auto games = new_games::plan(m_root, discs);
    strings known, names;
    for (const auto& id : games.m_known) { known.push_back(title(id)); }
    for (const auto& game : games.m_new) { names.push_back(game.m_id); }
    const auto there = known.empty() ? std::string() : "Already in the library:\n" + listed(known);
    if (names.empty()) { return explain("Add games", there); }
    m_dialog = s_dialog{"Add games", (names.size() == 1 ? std::string("Add this game?") : "Add these " + std::to_string(names.size()) + " games, one after another?") +
        " Each one takes a few minutes. You can rename them later.\n" + listed(names) + (there.empty() ? "" : "\n\n" + there), "Add",
        [this, games]
        {
            std::deque<strings> commands;
            for (const auto& game : games.m_new) { commands.push_back({"port", game.m_id, path_text(game.m_disc), "--native-only"}); }
            show(e_page::library, nullptr);
            start_batch(std::move(commands));
        }};
}

void c_launcher::relocate(const std::string& game, const fs::path& parent)
{
    if (busy()) { return error("Wait for the current command to finish before moving a game."); }
    try
    {
        m_transfer = std::async(std::launch::async, [link = m_root / "games" / text_path(game), parent]
        {
            std::string problem;
            try { problem = game_storage::relocate(link, parent); }
            catch (const std::exception& ex) { problem = ex.what(); }
            wake();
            return problem;
        });
        report("Moving " + title(game) + " to " + path_text(parent), false);
    }
    catch (const std::system_error&)
    {
        error("Could not start the move.");
    }
}

void c_launcher::finish_move()
{
    const auto problem = m_transfer.get();
    if (problem.empty()) { report("Moved " + title(m_selected), false); }
    else
    {
        report("Check game location", true);
        explain("Move game", problem);
    }
    load_library();
}

void c_launcher::play(bool fullscreen)
{
    if (m_selected.empty() || busy()) { return; }
    remember(m_selected);
    strings args{"run", m_selected};
    if (fullscreen) { args.emplace_back("--fullscreen"); }
    start(args);
}

void c_launcher::play_from(int slot)
{
    if (m_selected.empty() || busy()) { return; }
    remember(m_selected);
    if (slot == quick_saves::k_continue) { return start({"run", m_selected, "--continue"}); }
    start({"run", m_selected, "--quick-load", std::to_string(slot)});
}

void c_launcher::play_alone(const std::string& game)
{
    if (std::none_of(m_games.begin(), m_games.end(), [&game](const auto& known) { return known.m_id == game; }))
    {
        return error("The game " + game + " is not in the library any more.");
    }
    if (game != m_selected) { select(game); }
    m_alone = true;
    play(false);
}

bool c_launcher::wants_window() const
{
    // Checking that a build is up to date is over before a window would be of use.
    constexpr double brief = 1.5;
    return !m_alone || !m_process.running() || (measured() && m_progress.elapsed(clock_now()) > brief);
}

void c_launcher::make_shortcut()
{
    const char* desktop = SDL_GetUserFolder(SDL_FOLDER_DESKTOP);
    std::error_code ec;
    if (!desktop || !fs::is_directory(text_path(desktop), ec)) { return error("No desktop folder found"); }
    const auto game = m_root / "games" / text_path(m_selected);
    desktop_shortcut::s_shortcut shortcut{m_tool.parent_path() / self_update::k_programs[1], m_root, m_selected, title(m_selected), {}};
    auto pictures = game_cover::chosen(game);
    const auto others = game_cover::stand_ins(game);
    pictures.insert(pictures.end(), others.begin(), others.end());
    for (const auto& picture : pictures)
    {
        // A copy, because a screenshot or a save can be deleted
#ifdef _WIN32
        const auto icon = game / "shortcut.ico";
        const bool made = save_icon(picture, icon);
#else
        const auto icon = game / ("shortcut" + path_text(picture.extension()));
        const bool made = fs::copy_file(picture, icon, fs::copy_options::overwrite_existing, ec);
#endif
        if (!made) { continue; }
        shortcut.m_icon = fs::absolute(icon);
        break;
    }
    const auto path = desktop_shortcut::place(text_path(desktop), shortcut);
    if (!desktop_shortcut::write(path, shortcut)) { return error("Could not write " + path_text(path)); }
    report("Shortcut on the desktop: " + path_text(path.stem()), false);
}

void c_launcher::play_in_browser()
{
    m_next = {{"serve", m_selected}};
    start({"build", m_selected});
}

void c_launcher::updated()
{
    report("The launcher is up to date", false);
    const auto count = built_games().size();
    if (!count) { return; }
    m_dialog = s_dialog{"Update", "The launcher is up to date. Your games are rebuilt when you play them next, or all of them now, one after another.\n\n"
        "You can cancel at any time and continue later.", count == 1 ? "Rebuild now" : "Rebuild all", [this] { rebuild_all(); }, "Later"};
}

strings c_launcher::built_games() const
{
#ifdef _WIN32
    constexpr std::string_view suffix = "-llvm";
#else
    constexpr std::string_view suffix = "";
#endif
    strings found;
    for (const auto& entry : m_games)
    {
        const auto& game = entry.m_id;
        std::error_code ec;
        if (fs::is_regular_file(m_root / "build" / text_path("native-" + game + std::string(suffix)) / "CMakeCache.txt", ec) &&
            fs::is_directory(m_root / "generated" / text_path(game), ec))
        {
            found.push_back(game);
        }
    }
    return found;
}

void c_launcher::rebuild_all()
{
    if (busy()) { return; }
    const auto games = built_games();
    if (games.empty()) { return error("No game has a native build yet."); }
    std::deque<strings> commands;
    for (const auto& game : games) { commands.push_back({"build", game, "--native"}); }
    start_batch(std::move(commands));
}

void c_launcher::start_batch(std::deque<strings> commands)
{
    m_next = std::move(commands);
    m_failure.clear();
    m_batch = s_batch{m_next.size(), 0, m_next.front().front(), {}};
    const auto first = std::move(m_next.front());
    m_next.pop_front();
    start(first);
    if (!m_process.running()) { m_batch.reset(); }
}

void c_launcher::finish_batch()
{
    if (!m_next.empty())
    {
        const auto next = std::move(m_next.front());
        m_next.pop_front();
        // The list shows every game that was added or is gone.
        if (m_batch->m_command == "port" || m_batch->m_command == "delete") { load_library(); }
        start(next);
        if (m_process.running()) { return; }
    }
    const auto batch = *std::exchange(m_batch, std::nullopt);
    const auto count = [](std::size_t games) { return std::to_string(games) + (games == 1 ? " game" : " games"); };
    const std::string done = batch.m_command == "port" ? "added" : batch.m_command == "improve" ? "improved" :
        batch.m_command == "backup" ? "backed up" : batch.m_command == "delete" ? "deleted" : "rebuilt";
    std::string text = count(batch.m_started - batch.m_failed.size()) + ' ' + done;
    if (!batch.m_failed.empty()) { text += ", " + count(batch.m_failed.size()) + " failed"; }
    load_library();
    report(text, !batch.m_failed.empty());
    // The clock only covers the last game, but all of them together are worth a word.
    if (!(SDL_GetWindowFlags(m_window) & SDL_WINDOW_INPUT_FOCUS)) { m_notice.show(m_window, batch.m_failed.empty() ? "All done" : "Something went wrong", text + '.', !batch.m_failed.empty()); }
    if (batch.m_failed.empty()) { return; }
    std::string names;
    for (const auto& game : batch.m_failed) { names += "\n  -  " + title(game); }
    explain(count(batch.m_failed.size()) + " failed", "These games could not be " + done + ":\n" + names + "\n\nCopy report has the output of the first one.");
}

void c_launcher::save_name()
{
    if (!valid_id(m_new_name)) { return error("The game ID can have letters, numbers, underscores and hyphens only."); }
    const auto shown = game_title::clean(m_new_title);
    if (!game_title::write(m_root / "games" / text_path(m_selected), shown == m_new_name ? "" : shown)) { return error("Could not save the title"); }
    if (m_new_name != m_selected)
    {
        try
        {
            const auto problem = game_storage::rename_game(m_root, m_selected, m_new_name);
            if (!problem.empty()) { return explain("Rename game", problem); }
        }
        catch (const std::exception& ex)
        {
            return error(ex.what());
        }
        m_selected = m_new_name;
        remember(m_selected);
    }
    report("Ready", false);
    show(e_page::library, "Play");
    load_library();
}

void c_launcher::delete_chosen()
{
    const auto games = chosen_games();
    strings names;
    for (const auto& game : games) { names.push_back(title(game)); }
    m_dialog = s_dialog{"Delete games", "Permanently delete these " + std::to_string(games.size()) + " games?\n" + listed(names) +
        "\n\nThis removes their imported discs, memory cards, patches, recordings, generated code and "
        "builds. Existing backups are kept, and so are disc images that are only linked here.\n\n"
        "This cannot be undone. Close any other programs using the games first.", "Delete",
        [this, games]
        {
            std::deque<strings> commands;
            for (const auto& game : games) { commands.push_back({"delete", game, "--yes"}); }
            start_batch(std::move(commands));
        }};
}

void c_launcher::delete_game()
{
    try
    {
        const auto data = game_files::data_directory(m_root, m_selected);
        m_dialog = s_dialog{"Delete game", "Permanently delete " + title(m_selected) + "?\n\n" + path_text(data) +
            "\n\nThis removes the imported disc, memory cards, patches, recordings, generated code and this "
            "game's builds. Existing backups are kept, and so is a disc image that is only linked here.\n\n"
            "This cannot be undone. Close any other programs using the game first.", "Delete",
            [this, game = m_selected] { start({"delete", game, "--yes"}); }};
    }
    catch (const std::exception& ex)
    {
        error(ex.what());
    }
}

void c_launcher::import_game(bool confirmed)
{
    if (!valid_id(m_new_id)) { return error("Choose a valid profile name."); }
    if (m_disc.empty()) { return error("Choose a disc image first."); }
    strings args{"port", m_new_id, m_disc, "--native-only"};
    if (!m_import_patch.empty())
    {
        args.insert(args.end(), {"--pnach", m_import_patch});
        if (!append_section(args, m_import_sections, "--pnach-section")) { return; }
    }
    std::error_code ec;
    if (!confirmed && fs::exists(m_root / "games" / text_path(m_new_id) / "boot.txt", ec))
    {
        m_dialog = s_dialog{"Confirm import", "Reimport the existing profile " + m_new_id +
            "? Its disc and patches may be replaced.", "Reimport", [this] { import_game(true); }};
        return;
    }
    m_next = {{"run", m_new_id}};
    start(args);
}

void c_launcher::apply_patch(bool then_play)
{
    if (m_patch.empty()) { return error("Choose a PNACH file first."); }
    strings args{"patches", m_selected, "apply"};
    std::vector<fs::path> files;
    for (const auto& file : patch_files())
    {
        args.push_back(file);
        files.push_back(text_path(file));
    }
    if (!append_section(args, m_patch_sections, "--section")) { return; }
    try
    {
        if (const auto conflict = ps2ctl::section_conflict(ps2ctl::read_pnach(files, m_patch_sections.chosen())); !conflict.empty())
        {
            return explain("Patches", conflict);
        }
    }
    catch (const std::exception& ex)
    {
        return explain("Patches", ex.what());
    }
    if (then_play) { m_next = {{"run", m_selected}}; }
    start(args);
}

void c_launcher::look_for_update(bool asked)
{
    if (m_checker.running() || m_command == "update") { return; }
    std::error_code ec;
    fs::create_directories(m_preferences, ec);
    m_check_text.clear();
    m_check_asked = asked;
    const auto problem = m_checker.start({path_text(m_tool), "update", "--check"}, {{"PATH", m_search_path}, {"PS2CTL_PROCESS_TREE", "1"}},
                                         m_preferences / "launcher-update-check.log", wake);
    if (!asked) { return; }
    if (!problem.empty()) { return error(problem); }
    report("Checking for updates...", false);
}

void c_launcher::looked_for_update(const c_launcher_process::s_result& result)
{
    constexpr std::string_view found = "Update: ";
    while (m_check_text.ends_with('\n')) { m_check_text.pop_back(); }
    m_update.clear();
    if (!result.m_exit_code && m_check_text.starts_with(found))
    {
        // The count, and then the changes one per line
        bool first = true;
        for (const char ch : m_check_text.substr(found.size()))
        {
            if (ch != '\n') { m_update += ch; continue; }
            m_update += first ? "\n\n  -  " : "\n  -  ";
            first = false;
        }
    }
    if (!m_check_asked) { return; }
    report("Ready", false);
    if (result.m_exit_code) { return explain("Updates", m_check_text.empty() ? "Could not check for updates." : m_check_text); }
    if (m_update.empty()) { return report("You have the newest version", false); }
    update_launcher();
}

void c_launcher::update_launcher()
{
    m_dialog = s_dialog{"Update", "An update is available: " + m_update + "\n\nThe launcher downloads it, rebuilds itself and starts again, "
        "which can take a few minutes. Your games, saves and settings stay. A game is rebuilt the next time you play it.", "Update",
        [this] { start({"update"}); }, "Not now"};
}

void c_launcher::prepare_report()
{
    if (m_reporter.running()) { return; }
    m_report_version.clear();
    strings line{path_text(m_tool), "version"};
    if (!m_failure_game.empty()) { line.push_back(m_failure_game); }
    const auto problem = m_reporter.start(line, {{"PATH", m_search_path}, {"PS2CTL_PROCESS_TREE", "1"}}, m_preferences / "launcher-version.log", wake);
    // Better without it than not at all
    if (!problem.empty()) { copy_report("Version: unknown\n"); }
}

void c_launcher::copy_report(const std::string& version)
{
    const char* home = SDL_GetUserFolder(SDL_FOLDER_HOME);
    const std::string fence = "```\n";
    const auto text = "PS2 Web Recomp: " + m_failure + '\n' + version + "System: " + SDL_GetPlatform() + ", " +
        std::to_string(SDL_GetNumLogicalCPUCores()) + " cores, " + std::to_string(SDL_GetSystemRAM() / 1024) + " GB of memory\n" +
        fence + m_failure_text + fence;
    if (!SDL_SetClipboardText(error_report::without_home(text, home ? home : "").c_str())) { return error("Could not copy the report."); }
    report("Report copied. Paste it where you ask for help.", false);
}

void c_launcher::restart()
{
    const auto program = m_tool.parent_path() / self_update::k_programs[1];
    if (const auto problem = start_separately({path_text(program), "--updated"}); !problem.empty())
    {
        m_update.clear();
        return explain("Update", "The update is ready. Close the launcher and start it again to use it.\n\n" + problem);
    }
    m_closed = true;
}

void c_launcher::set_up(bool browser)
{
    strings args{"setup"};
    if (!browser) { args.emplace_back("--native-only"); }
#ifdef _WIN32
    auto sdk = text_path(m_llvm);
    if (sdk.filename() == "clang-cl.exe") { sdk = sdk.parent_path(); }
    if (sdk.filename() == "bin") { sdk = sdk.parent_path(); }
    if (!sdk.empty()) { args.insert(args.end(), {"--llvm", path_text(sdk)}); }
#endif
    start(args);
}

bool c_launcher::can_close()
{
    // Closing the window also ends the browser server, and nothing else.
    if (!moving() && (!m_process.running() || m_command == "serve")) { return true; }
    if (measured())
    {
        m_dialog = s_dialog{"PS2 Web Recomp", m_command == "backup" ? "A backup is still being made." : m_command == "restore" ? "A backup is still being restored." :
            m_command == "setup" ? "The setup is still running. It continues from where it was when you start it again." :
            m_command == "update" ? "An update is still being installed. Without it the launcher stays as it was." :
            "A game is still being built. The next build continues from where this one was.", "Stop and close", [this]
        {
            // It may have ended while the question was on screen.
            if (!m_process.running()) { m_closed = true; return; }
            m_closing = true;
            cancel();
        }, "Keep going"};
        return false;
    }
    explain("PS2 Web Recomp", m_command == "run" && m_playing ? "Close the game first." : "Wait for the current command to finish.");
    return false;
}

// Widgets take unscaled layout units.

void c_launcher::label(const std::string& text, float x, float y, float w, float h, float size, ImU32 color)
{
    ImGui::PushFont(nullptr, size);
    const auto origin = ImGui::GetWindowPos();
    const auto extent = ImGui::CalcTextSize(text.data(), text.data() + text.size());
    const ImVec2 from{origin.x + px(x), origin.y + px(y) + std::max(0.0f, std::floor((px(h) - extent.y) / 2))};
    const ImVec2 to{origin.x + px(x + w), origin.y + px(y + h)};
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), from, to, to.x, text.data(), text.data() + text.size(), &extent);
    ImGui::PopStyleColor();
    ImGui::PopFont();
    if (extent.x > px(w) && ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(from, to))
    {
        ImGui::SetNextWindowSizeConstraints({0, 0}, {px(600), FLT_MAX});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{px(8), px(6)});
        if (ImGui::BeginTooltip())
        {
            ImGui::PushTextWrapPos(px(584));
            ImGui::TextUnformatted(text.data(), text.data() + text.size());
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
        ImGui::PopStyleVar();
    }
}

bool c_launcher::button(const char* text, float x, float y, float w, float h, bool accent, bool enabled)
{
    ImGui::SetCursorPos({px(x), px(y)});
    ImGui::BeginDisabled(!enabled);
    if (m_focus && enabled && std::string_view(m_focus) == text)
    {
        ImGui::SetKeyboardFocusHere();
        m_focus = nullptr;
    }
    if (accent)
    {
        ImGui::PushStyleColor(ImGuiCol_Button, k_mint);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(150, 245, 222, 255));
        ImGui::PushStyleColor(ImGuiCol_Text, k_background);
    }
    // Two buttons with one text share a page but never a place.
    ImGui::PushID(static_cast<int>(x));
    ImGui::PushID(static_cast<int>(y));
    const bool pressed = ImGui::Button(text, {px(w), px(h)});
    ImGui::PopID();
    ImGui::PopID();
    if (accent) { ImGui::PopStyleColor(3); }
    ImGui::EndDisabled();
    return pressed;
}

bool c_launcher::input(const char* id, std::string& value, float x, float y, float w, bool enabled, const std::string& hint)
{
    ImGui::SetCursorPos({px(x), px(y)});
    ImGui::SetNextItemWidth(px(w));
    ImGui::BeginDisabled(!enabled);
    if (m_focus && enabled && std::string_view(m_focus) == id)
    {
        ImGui::SetKeyboardFocusHere();
        m_focus = nullptr;
    }
    const bool entered = ImGui::InputTextWithHint(id, hint.c_str(), &value, ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
    ImGui::EndDisabled();
    return entered;
}

bool c_launcher::row(const std::string& text, bool chosen, float height, float indent, ImGuiSelectableFlags flags)
{
    const auto from = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::Selectable("##row", chosen, flags, {0, height});
    const auto* font = ImGui::GetFont();
    const ImVec2 at{from.x + px(indent), from.y + std::floor((height - ImGui::GetFontSize()) / 2)};
    ImGui::GetWindowDrawList()->AddText(const_cast<ImFont*>(font), ImGui::GetFontSize(), at,
        ImGui::GetColorU32(chosen ? k_mint : k_ink), text.data(), text.data() + text.size());
    return pressed;
}

bool c_launcher::combo(const char* id, int& choice, int count, const std::function<std::string(int)>& text,
                       float x, float y, float w, bool enabled)
{
    ImGui::SetCursorPos({px(x), px(y)});
    ImGui::SetNextItemWidth(px(w));
    ImGui::BeginDisabled(!enabled || count == 0);
    bool changed = false;
    const auto preview = choice >= 0 && choice < count ? text(choice) : std::string();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{px(4), px(4)});
    if (ImGui::BeginCombo(id, preview.c_str(), ImGuiComboFlags_HeightLarge))
    {
        // Rows without gaps, their text right below that in the box.
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{px(8), 0});
        for (int i = 0; i < count; ++i)
        {
            ImGui::PushID(i);
            if (row(text(i), i == choice, px(28), 0, 0))
            {
                choice = i;
                changed = true;
            }
            if (i == choice) { ImGui::SetItemDefaultFocus(); }
            ImGui::PopID();
        }
        ImGui::PopStyleVar();
        ImGui::EndCombo();
    }
    ImGui::PopStyleVar();
    ImGui::EndDisabled();
    return changed;
}

// A name with a box to tick in front
bool c_launcher::section_row(s_sections& sections, std::size_t index)
{
    const bool chosen = sections.m_chosen[index];
    const auto at = ImGui::GetCursorScreenPos();
    ImGui::PushID(static_cast<int>(index));
    const bool pressed = row(sections.m_names[index], chosen, px(28), 34, ImGuiSelectableFlags_NoAutoClosePopups);
    ImGui::PopID();
    if (pressed) { sections.m_chosen[index] = !chosen; }
    auto* draw = ImGui::GetWindowDrawList();
    const ImVec2 from{std::floor(at.x + px(9)), std::floor(at.y + px(6))}, to{from.x + px(16), from.y + px(16)};
    if (!chosen)
    {
        draw->AddRect(from, to, k_muted, 2);
        return pressed;
    }
    draw->AddRectFilled(from, to, k_mint, 2);
    const ImVec2 tick[] = {{from.x + px(3.5f), from.y + px(8)}, {from.x + px(7), from.y + px(11.5f)}, {from.x + px(12.5f), from.y + px(4.5f)}};
    draw->AddPolyline(tick, 3, k_background, 0, px(2));
    return pressed;
}

void c_launcher::section_combo(const char* id, s_sections& sections, float x, float y, float w)
{
    ImGui::SetCursorPos({px(x), px(y)});
    ImGui::SetNextItemWidth(px(w));
    ImGui::BeginDisabled(busy() || sections.m_names.empty());
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{px(4), px(4)});
    if (ImGui::BeginCombo(id, sections.text().c_str(), ImGuiComboFlags_HeightLarge))
    {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{px(8), 0});
        for (std::size_t i = 0; i < sections.m_names.size(); ++i) { if (section_row(sections, i)) { report("Ready", false); } }
        ImGui::PopStyleVar();
        ImGui::EndCombo();
    }
    ImGui::PopStyleVar();
    ImGui::EndDisabled();
}

void c_launcher::draw_header()
{
    label("PS2", 26, 14, 68, 46, k_title, k_mint);
    label("Web Recomp", 103, 17, 180, 42, k_normal, k_ink);
    const float x = m_width - k_width;
    if (!m_update.empty() && button("Update", 200, 23, 84, 30, false, !busy())) { update_launcher(); }
    if (button("Library", x + 296, 18, 110, 40, m_page == e_page::library, !busy())) { open(e_page::library); }
    if (button("+ Add game", x + 416, 18, 124, 40, m_page == e_page::add_game, !busy())) { open(e_page::add_game); }
    if (button("Setup", x + 550, 18, 112, 40, m_page == e_page::settings, !busy())) { open(e_page::settings); }
    if (button("Options", x + 672, 18, 112, 40, m_page == e_page::graphics, !busy() && !m_selected.empty())) { open(e_page::graphics); }
    if (button("Controls", x + 794, 18, 120, 40, m_page == e_page::controls, !busy())) { open(e_page::controls); }
}

void c_launcher::open(e_page page)
{
    if (page == e_page::library)
    {
        show(page, "Play");
        return load_library();
    }
    if (page == e_page::controls) { return show_controls(); }
    if (page == e_page::graphics) { m_graphics = read_graphics(m_selected); }
    show(page, nullptr);
}

void c_launcher::turn_page()
{
    if (busy() || m_occupied || m_dialog || m_capture) { return; }
    const auto& g = *ImGui::GetCurrentContext();
    if (m_page != e_page::library && ImGui::IsKeyPressed(ImGuiKey_NavGamepadCancel, false)) { return open(e_page::library); }
    const int step = static_cast<int>(ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false)) - static_cast<int>(ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false));
    if (!step) { return; }
    constexpr std::array pages{e_page::library, e_page::add_game, e_page::settings, e_page::graphics, e_page::controls};
    const auto current = std::find(pages.begin(), pages.end(), m_page);
    // The other pages belong to a game in the library.
    int next = (current == pages.end() ? 0 : static_cast<int>(current - pages.begin())) + step;
    if (next == 3 && m_selected.empty()) { next += step; }
    if (next < 0 || next >= static_cast<int>(pages.size())) { return; }
    open(pages[static_cast<std::size_t>(next)]);
    // From its button at the top, down leads into the page.
    constexpr std::array buttons{"Play", "+ Add game", "Setup", "Options", "Controls"};
    m_focus = buttons[static_cast<std::size_t>(next)];
}

void c_launcher::open_game_menu(ImVec2 position)
{
    m_menu_position = position;
    m_open_game_menu = true;
}

void c_launcher::draw_search()
{
    int view = m_cover_view ? 1 : 0;
    if (combo("##view", view, 2, [](int i) -> std::string { return i == 0 ? "List" : "Covers"; }, 26, 79, 92, !busy()))
    {
        m_cover_view = view == 1;
        m_reveal_selected = true;
        std::ofstream(m_preferences / "library-view.txt") << (m_cover_view ? "covers" : "list") << '\n';
    }
    int order = static_cast<int>(m_order);
    const auto order_text = [](int i) -> std::string { return i == 0 ? "By name" : i == 1 ? "Last played" : "Play time"; };
    if (combo("##order", order, 3, order_text, 126, 79, 124, !busy()))
    {
        m_order = static_cast<library_view::e_order>(order);
        library_view::sort(m_games, m_order);
        m_anchor_moved = true;
        m_reveal_selected = true;
        std::ofstream(m_preferences / "library-order.txt") << library_view::k_orders[static_cast<std::size_t>(order)] << '\n';
    }
    const bool shortcut = !busy() && !m_dialog && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) &&
        ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_F);
    ImGui::SetCursorPos({px(m_cover_view ? 258.0f : k_margin), px(m_cover_view ? 79.0f : 114.0f)});
    ImGui::SetNextItemWidth(px(224));
    ImGui::BeginDisabled(busy());
    if (shortcut)
    {
        // The game that has the focus would take it back within this frame.
        ImGui::SetNavWindow(ImGui::GetCurrentWindow());
        ImGui::SetNavID(0, ImGuiNavLayer_Main, 0, {});
        ImGui::SetKeyboardFocusHere();
    }
    const auto before = m_search;
    const bool entered = ImGui::InputTextWithHint("##search", "Search", &m_search,
        ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_EscapeClearsAll | ImGuiInputTextFlags_AutoSelectAll);
    const bool down = ImGui::IsItemActive() && ImGui::IsKeyPressed(ImGuiKey_DownArrow, false);
    ImGui::EndDisabled();
    const auto shown = [this](const auto& game) { return library_view::matches(game, m_search); };
    if (m_search != before)
    {
        // Keep the selected game if it is still there, and otherwise take the first.
        const auto first = std::find_if(m_games.begin(), m_games.end(), shown);
        if (first != m_games.end() && std::none_of(m_games.begin(), m_games.end(), [&](const auto& game) { return game.m_id == m_selected && shown(game); }))
        {
            select(first->m_id);
        }
        // Nothing may be chosen that is not in sight.
        m_chosen = {m_selected};
        m_anchor_moved = true;
        m_reveal_selected = true;
    }
    if ((entered || down) && std::any_of(m_games.begin(), m_games.end(), shown)) { m_focus = "##games"; }
}

// What the mouse and the keys do with the game that was just drawn, in the list or among the covers
void c_launcher::use_game(const std::string& game)
{
    const bool chosen = game == m_selected;
    const auto& g = *ImGui::GetCurrentContext();
    bool arrived = false;
    if (chosen && m_focus && std::string_view(m_focus) == "##games")
    {
        ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
        ImGui::SetNavCursorVisible(true);
        m_focus = nullptr;
        arrived = true;
    }
    // The key that led here must not play the game as well.
    const bool focused = ImGui::IsItemFocused() && !arrived;
    const bool hovered = ImGui::IsItemHovered();
    if (chosen && m_reveal_selected)
    {
        ImGui::SetScrollHereY();
        m_reveal_selected = false;
    }
    const auto& io = ImGui::GetIO();
    if (hovered && chosen && !io.KeyCtrl && !io.KeyShift && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) { play(false); }
    if (focused && !busy())
    {
        if (!m_cover_view && (ImGui::IsKeyPressed(ImGuiKey_RightArrow, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, false))) { m_focus = "Play"; }
        if (chosen && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) ||
            ImGui::IsKeyPressed(ImGuiKey_NavGamepadActivate, false)))
        {
            play(false);
        }
        if (chosen && !several() && ImGui::IsKeyPressed(ImGuiKey_F2, false))
        {
            show_rename();
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Menu, false) ||
            (io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_F10, false)))
        {
            if (!m_chosen.contains(game)) { select(game); }
            open_game_menu({ImGui::GetItemRectMin().x + px(18), ImGui::GetItemRectMax().y});
        }
    }
    if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
    {
        if (!m_chosen.contains(game)) { select(game); }
        open_game_menu(ImGui::GetMousePos());
    }
}

// Ctrl+click, Shift+click and dragging choose several games. So do Ctrl+A, and Shift with the arrow keys.
void c_launcher::begin_choice(ImGuiMultiSelectFlags flags)
{
    // Dragging can begin on a game that is chosen already, and usually has to: a list has no room beside its rows.
    auto* io = ImGui::BeginMultiSelect(flags | ImGuiMultiSelectFlags_ClearOnEscape | ImGuiMultiSelectFlags_ClearOnClickVoid | ImGuiMultiSelectFlags_SelectOnClickAlways,
                                       static_cast<int>(m_chosen.size()), static_cast<int>(m_games.size()));
    if (std::exchange(m_anchor_moved, false))
    {
        const auto at = std::find_if(m_games.begin(), m_games.end(), [this](const auto& game) { return game.m_id == m_selected; });
        io->RangeSrcItem = at == m_games.end() ? ImGuiSelectionUserData_Invalid : static_cast<ImGuiSelectionUserData>(at - m_games.begin());
        auto* state = ImGui::GetCurrentContext()->CurrentMultiSelect->Storage;
        state->RangeSrcItem = io->RangeSrcItem;
        state->RangeSelected = 1;
    }
    take_choice(*io);
}

void c_launcher::take_choice(const ImGuiMultiSelectIO& io)
{
    for (const auto& request : io.Requests)
    {
        const bool all = request.Type == ImGuiSelectionRequestType_SetAll;
        if (all) { m_chosen.clear(); }
        const auto first = all ? std::size_t{0} : static_cast<std::size_t>(request.RangeFirstItem);
        const auto end = all ? m_games.size() : std::min(m_games.size(), static_cast<std::size_t>(request.RangeLastItem) + 1);
        for (auto i = first; i < end; ++i)
        {
            if (!request.Selected) { m_chosen.erase(m_games[i].m_id); }
            else if (library_view::matches(m_games[i], m_search)) { m_chosen.insert(m_games[i].m_id); }
        }
    }
}

// pressed is the game that was clicked or gone to with the keys, if any.
void c_launcher::end_choice(const std::string& pressed)
{
    take_choice(*ImGui::EndMultiSelect());
    std::string next = m_selected;
    if (!pressed.empty() && m_chosen.contains(pressed)) { next = pressed; }
    else if (!m_chosen.empty() && !m_chosen.contains(m_selected)) { next = chosen_games().front(); }
    if (next != m_selected)
    {
        const bool anchor = m_anchor_moved;
        auto chosen = std::move(m_chosen);
        select(next);
        m_chosen = std::move(chosen);
        m_anchor_moved = anchor;
    }
    // One game always stays, but a frame that is being drawn may not hold any yet.
    const auto& box = ImGui::GetCurrentContext()->BoxSelectState;
    if (m_chosen.empty() && !box.IsActive && !box.IsStarting && !m_selected.empty()) { m_chosen = {m_selected}; }
}

// In the order of the library
strings c_launcher::chosen_games() const
{
    strings games;
    for (const auto& game : m_games)
    {
        if (m_chosen.contains(game.m_id)) { games.push_back(game.m_id); }
    }
    return games;
}

// The command without the game, which comes second
void c_launcher::start_chosen(const strings& command)
{
    std::deque<strings> commands;
    for (const auto& game : chosen_games())
    {
        commands.push_back(command);
        commands.back().insert(commands.back().begin() + 1, game);
    }
    if (commands.empty() || busy()) { return; }
    if (commands.size() == 1) { return start(commands.front()); }
    start_batch(std::move(commands));
}

void c_launcher::draw_games()
{
    draw_search();
    ImGui::SetCursorPos({px(k_margin), px(150)});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{0, 0});
    ImGui::BeginChild("games", {px(224), px(206)}, ImGuiChildFlags_NavFlattened);
    ImGui::BeginDisabled(busy());
    begin_choice(ImGuiMultiSelectFlags_BoxSelect1d);
    std::string pressed;
    bool any = false;
    for (std::size_t i = 0; i < m_games.size(); ++i)
    {
        if (!library_view::matches(m_games[i], m_search)) { continue; }
        any = true;
        const auto& game = m_games[i].m_id;
        ImGui::PushID(game.c_str());
        ImGui::SetNextItemSelectionUserData(static_cast<ImGuiSelectionUserData>(i));
        if (row(m_games[i].m_title, m_chosen.contains(game), px(40), 8, ImGuiSelectableFlags_AllowDoubleClick)) { pressed = game; }
        use_game(game);
        ImGui::PopID();
    }
    end_choice(pressed);
    ImGui::EndDisabled();
    ImGui::EndChild();
    ImGui::PopStyleVar();
    if (!any && !m_games.empty()) { label("No game has this name.", 34, 156, 208, 28, k_normal, k_muted); }
}

void c_launcher::draw_game_menu()
{
    if (m_open_game_menu)
    {
        ImGui::OpenPopup("game menu");
        ImGui::SetNextWindowPos(m_menu_position);
        m_open_game_menu = false;
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{px(10), px(8)});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{px(8), px(5)});
    if (several() && ImGui::BeginPopup("game menu"))
    {
        if (busy()) { ImGui::CloseCurrentPopup(); }
        ImGui::TextDisabled("%d games", static_cast<int>(m_chosen.size()));
        ImGui::Separator();
        if (ImGui::MenuItem("Rebuild")) { start_chosen({"build", "--native"}); }
        if (ImGui::MenuItem("Clean build")) { start_chosen({"build", "--native", "--clean"}); }
        if (ImGui::MenuItem("Improve games")) { start_chosen({"improve"}); }
        ImGui::Separator();
        if (ImGui::MenuItem("Back up games")) { start_chosen({"backup"}); }
        ImGui::Separator();
        if (ImGui::MenuItem("Delete games...")) { delete_chosen(); }
        ImGui::EndPopup();
    }
    else if (ImGui::BeginPopup("game menu"))
    {
        if (busy()) { ImGui::CloseCurrentPopup(); }
        if (ImGui::MenuItem("Play", "Enter")) { play(false); }
        if (m_can_continue && ImGui::MenuItem("Continue")) { play_from(quick_saves::k_continue); }
        if (ImGui::MenuItem("Play fullscreen")) { play(true); }
        if (ImGui::MenuItem("Play in browser")) { play_in_browser(); }
        ImGui::Separator();
        if (ImGui::MenuItem("Saves...")) { show_saves(); }
        if (ImGui::MenuItem("Screenshots...")) { show_screenshots(); }
        if (ImGui::MenuItem("Patches...")) { show_patches(); }
        if (ImGui::MenuItem("Options..."))
        {
            m_graphics = read_graphics(m_selected);
            show(e_page::graphics, nullptr);
        }
        if (ImGui::MenuItem("Controls...")) { show_controls(); }
        ImGui::Separator();
        if (ImGui::MenuItem("Rebuild")) { start({"build", m_selected, "--native"}); }
        if (ImGui::MenuItem("Clean build")) { start({"build", m_selected, "--native", "--clean"}); }
        if (ImGui::MenuItem("Rebuild all games")) { rebuild_all(); }
        if (ImGui::MenuItem("Improve game")) { start({"improve", m_selected}); }
        ImGui::Separator();
        if (desktop_shortcut::k_available && ImGui::MenuItem("Desktop shortcut")) { make_shortcut(); }
        if (ImGui::MenuItem("Open game folder") && !open_path(m_root / "games" / text_path(m_selected)))
        {
            error(std::string("Could not open the folder: ") + SDL_GetError());
        }
        if (ImGui::MenuItem("Disk space...")) { show_space(); }
        if (ImGui::MenuItem("Choose cover...", nullptr, false, !m_picking)) { pick(e_pick::cover); }
        if (m_cover_chosen && ImGui::MenuItem("Remove cover")) { remove_cover(); }
        if (ImGui::MenuItem("Rename...", "F2")) { show_rename(); }
        if (ImGui::MenuItem("Move...", nullptr, false, !m_picking)) { pick(e_pick::destination); }
        if (ImGui::MenuItem("Back up game")) { start({"backup", m_selected}); }
        if (ImGui::MenuItem("Backups...")) { show_backups(); }
        ImGui::Separator();
        if (ImGui::MenuItem("Delete game...")) { delete_game(); }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(2);
}

void c_launcher::draw_banner()
{
    const auto origin = ImGui::GetWindowPos();
    auto* list = ImGui::GetWindowDrawList();
    const auto at = [&](float x, float y) { return ImVec2{origin.x + px(x), origin.y + px(y)}; };
    list->AddRectFilled(at(272, 89), at(right(), 286), k_panel);
    const float left = right() - 230;
    if (m_cover)
    {
        // The texture has the size it is shown at.
        const float density = m_scale * SDL_GetWindowPixelDensity(m_window);
        const float w = static_cast<float>(m_cover->w) / density, h = static_cast<float>(m_cover->h) / density;
        const float x = right() - 12 - w, y = 101 + (k_cover_height - h) / 2;
        list->AddImage(static_cast<ImTextureID>(reinterpret_cast<std::intptr_t>(m_cover)), at(x, y), at(x + w, y + h));
    }
    // Without a cover, draw a perspective grid on the right of the game banner.
    list->PushClipRect(at(272, 89), at(right(), 286));
    for (int i = 0; !m_cover && i < 20; ++i)
    {
        std::array<ImVec2, 116> points;
        for (std::size_t j = 0; j < points.size(); ++j)
        {
            const auto x = static_cast<float>(j) * 2;
            const float t = x * 0.027f + static_cast<float>(i) * 0.12f;
            points[j] = at(left + x, 166 + static_cast<float>(i) * 4 +
                           (36 * std::sin(t) + 14 * std::cos(t * 1.6f)) * x / 230);
        }
        list->AddPolyline(points.data(), static_cast<int>(points.size()), IM_COL32(36, 65 + i * 3, 88 + i * 3, 255),
                          px(1));
    }
    list->PopClipRect();
    std::string platform = std::string("NATIVE   /   ") + SDL_GetPlatform();
    std::transform(platform.begin(), platform.end(), platform.begin(), [](char ch) { return static_cast<char>(SDL_toupper(ch)); });
    const float w = left - 300;
    label(platform, 296, 108, w, 23, k_small, k_mint);
    label(m_selected.empty() ? "Add your first game" : title(m_selected), 295, 140, w, 56, k_title, k_ink);
    if (m_selected.empty())
    {
        label("Choose Add game, or drop a disc image here.", 297, 211, w, 28, k_normal, k_muted);
        return;
    }
    if (!m_played.empty()) { label(m_played, 297, 202, w, 28, k_normal, k_ink); }
    label(m_summary, 297, m_played.empty() ? 211.0f : 234.0f, w, 28, m_played.empty() ? k_normal : k_small, k_muted);
    if (m_new_code)
    {
        label(std::to_string(m_new_code) + (m_new_code == 1 ? " new code location" : " new code locations") +
              " found. Improve game adds " + (m_new_code == 1 ? "it." : "them."), 297, 256, w, 24, k_small, k_mint);
    }
}

void c_launcher::forget_thumbnails()
{
    for (auto& [game, thumbnail] : m_thumbnails) { SDL_DestroyTexture(thumbnail.m_picture); }
    m_thumbnails.clear();
}

// Loads the game's picture if there is another one than before.
void c_launcher::check_thumbnail(const std::string& game, s_thumbnail& thumbnail)
{
    thumbnail.m_checked = true;
    const auto folder = m_root / "games" / text_path(game);
    auto pictures = game_cover::chosen(folder);
    const auto others = game_cover::stand_ins(folder);
    pictures.insert(pictures.end(), others.begin(), others.end());
    const auto path = pictures.empty() ? fs::path() : pictures.front();
    std::error_code ec;
    const auto time = path.empty() ? fs::file_time_type{} : fs::last_write_time(path, ec);
    if (path == thumbnail.m_path && time == thumbnail.m_time) { return; }
    SDL_DestroyTexture(thumbnail.m_picture);
    thumbnail = {nullptr, path, time, true};
    for (const auto& picture : pictures)
    {
        thumbnail.m_picture = load_picture(picture, k_card_width - 2 * k_card_edge, k_card_picture);
        if (thumbnail.m_picture) { break; }
    }
}

void c_launcher::draw_covers()
{
    draw_search();
    std::erase_if(m_thumbnails, [this](const auto& entry)
    {
        if (std::any_of(m_games.begin(), m_games.end(), [&entry](const auto& game) { return game.m_id == entry.first; })) { return false; }
        SDL_DestroyTexture(entry.second.m_picture);
        return true;
    });
    const float inside = right() - k_margin, height = status_top() - 64 - 12 - 118;
    const int columns = static_cast<int>((inside + k_card_gap) / (k_card_width + k_card_gap));
    const float step = (inside - k_card_width) / static_cast<float>(columns - 1);
    ImGui::SetCursorPos({px(k_margin), px(118)});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{0, 0});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, k_background);
    // The scroll bar goes beside the cards.
    ImGui::BeginChild("covers", {px(inside + 6) + ImGui::GetStyle().ScrollbarSize, px(height)}, ImGuiChildFlags_NavFlattened);
    ImGui::BeginDisabled(busy());
    auto* list = ImGui::GetWindowDrawList();
    const float density = SDL_GetWindowPixelDensity(m_window);
    // Pictures come in a few at a time, so that a large library does not hold up the window.
    const Uint64 until = SDL_GetTicks() + 10;
    m_thumbnails_wait = false;
    begin_choice(ImGuiMultiSelectFlags_BoxSelect2d | ImGuiMultiSelectFlags_NavWrapX);
    std::string pressed;
    int count = 0;
    for (std::size_t i = 0; i < m_games.size(); ++i)
    {
        const auto& game = m_games[i];
        if (!library_view::matches(game, m_search)) { continue; }
        const auto& id = game.m_id;
        const auto& name = game.m_title;
        const int column = count % columns, line = count / columns;
        ++count;
        const bool chosen = m_chosen.contains(id);
        ImGui::PushID(id.c_str());
        ImGui::SetCursorPos({std::floor(px(static_cast<float>(column) * step)), px(static_cast<float>(line) * (k_card_height + k_card_gap))});
        const auto from = ImGui::GetCursorScreenPos();
        const ImVec2 size{px(k_card_width), px(k_card_height)}, to{from.x + size.x, from.y + size.y};
        list->AddRectFilled(from, to, ImGui::GetColorU32(k_panel));
        ImGui::SetNextItemSelectionUserData(static_cast<ImGuiSelectionUserData>(i));
        if (ImGui::Selectable("##card", chosen, ImGuiSelectableFlags_AllowDoubleClick, size)) { pressed = id; }
        use_game(id);
        ImGui::PopID();
        if (!ImGui::IsRectVisible(from, to)) { continue; }
        auto& thumbnail = m_thumbnails[id];
        if (!thumbnail.m_checked)
        {
            if (SDL_GetTicks() < until) { check_thumbnail(id, thumbnail); }
            else { m_thumbnails_wait = true; }
        }
        const ImVec2 middle{(from.x + to.x) / 2, from.y + px(k_card_edge + k_card_picture / 2)};
        if (thumbnail.m_picture)
        {
            const ImVec2 half{static_cast<float>(thumbnail.m_picture->w) / density / 2, static_cast<float>(thumbnail.m_picture->h) / density / 2};
            list->AddImage(static_cast<ImTextureID>(reinterpret_cast<std::intptr_t>(thumbnail.m_picture)), {middle.x - half.x, middle.y - half.y},
                           {middle.x + half.x, middle.y + half.y}, {0, 0}, {1, 1}, ImGui::GetColorU32(IM_COL32_WHITE));
        }
        else if (thumbnail.m_checked)
        {
            // The title's first letter, which can be more than one byte
            std::size_t end = 1;
            while (end < name.size() && (static_cast<unsigned char>(name[end]) & 0xc0) == 0x80) { ++end; }
            const auto letter = name.substr(0, end);
            auto* font = ImGui::GetFont();
            const auto area = font->CalcTextSizeA(px(k_title), FLT_MAX, 0, letter.c_str());
            list->AddText(font, px(k_title), {middle.x - area.x / 2, middle.y - area.y / 2}, ImGui::GetColorU32(k_muted), letter.c_str());
        }
        const float top = from.y + px(k_card_edge + k_card_picture) + std::floor((px(k_card_height - k_card_edge - k_card_picture) - ImGui::GetFontSize()) / 2);
        ImGui::PushStyleColor(ImGuiCol_Text, chosen ? k_mint : k_ink);
        ImGui::RenderTextEllipsis(list, {from.x + px(8), top}, {to.x - px(8), to.y}, to.x - px(8), name.data(), name.data() + name.size(), nullptr);
        ImGui::PopStyleColor();
    }
    end_choice(pressed);
    ImGui::EndDisabled();
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (!count) { label(m_games.empty() ? "Add your first game: choose Add game, or drop a disc image here." : "No game has this name.", 27, 124, inside, 28, k_normal, k_muted); }
}

void c_launcher::draw_library()
{
    // A choice in here shows from the next frame on.
    const bool covers = m_cover_view;
    if (covers) { draw_covers(); }
    else { draw_games(); }
    const auto& g = *ImGui::GetCurrentContext();
    const auto button_name = [this](SDL_GamepadButton button) { return controls::pad_names({{}, {{0, button}}}, first_pad()); };
    const auto chosen = std::to_string(m_chosen.size());
    label(several() ? chosen + " selected, right-click for actions" : m_pads.empty() || g.NavInputSource != ImGuiInputSource_Gamepad ? "Right-click for game actions" :
          button_name(SDL_GAMEPAD_BUTTON_NORTH) + " for game actions", covers ? 498.0f : 27.0f, covers ? 81.0f : 365.0f, 239, 24, k_small, k_muted);
    const float y = covers ? status_top() - 64 : 301;
    if (!covers) { draw_banner(); }
    else if (!m_selected.empty())
    {
        label(title(m_selected), 27, y + (m_played.empty() ? 12.0f : 2.0f), 236, 28, k_normal, k_ink);
        label(m_played_short, 27, y + 27, 236, 22, k_small, k_muted);
    }
    draw_play_buttons(y);
}

void c_launcher::draw_play_buttons(float y)
{
    const bool ready = !busy() && !m_selected.empty();
    if (ready && !m_occupied && !m_dialog && ImGui::IsKeyPressed(ImGuiKey_NavGamepadContextMenu, false))
    {
        const auto origin = ImGui::GetWindowPos();
        open_game_menu({origin.x + px(272), origin.y + px(m_cover_view ? 118.0f : 89.0f)});
    }
    if (button("Play", 272, y, m_can_continue ? 84.0f : 118.0f, 52, true, ready)) { play(false); }
    // The list is too far up for the interface to find it to the left.
    if (ImGui::IsItemFocused() && !m_occupied &&
        (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, false)))
    {
        m_focus = "##games";
    }
    // Continue only takes room when there is something to continue.
    struct s_place { float m_x, m_w; };
    const auto place = [this](float x, float w, float narrow_x, float narrow_w) { return m_can_continue ? s_place{narrow_x, narrow_w} : s_place{x, w}; };
    if (m_can_continue && button("Continue", 364, y, 100, 52, false, ready)) { play_from(quick_saves::k_continue); }
    const auto full = place(398, 110, 472, 102), patch = place(516, 100, 582, 82), web = place(624, 94, 672, 82),
        build = place(726, 92, 762, 82), folder = place(826, 88, 852, 62);
    if (button("Fullscreen", full.m_x, y, full.m_w, 52, false, ready)) { play(true); }
    if (button("Patches", patch.m_x, y, patch.m_w, 52, false, ready)) { show_patches(); }
    if (button("Browser", web.m_x, y, web.m_w, 52, false, ready)) { play_in_browser(); }
    const auto rebuild = "Rebuild" + (several() ? ' ' + std::to_string(m_chosen.size()) : std::string()) + "###rebuild";
    if (button(rebuild.c_str(), build.m_x, y, build.m_w, 52, false, ready)) { start_chosen({"build", "--native"}); }
    if (button("Folder", folder.m_x, y, folder.m_w, 52, false, ready) && !open_path(m_root / "games" / text_path(m_selected)))
    {
        error(std::string("Could not open the folder: ") + SDL_GetError());
    }
}

void c_launcher::draw_add_game()
{
    const float edge = right();
    label("Add a game", 26, 78, 460, 46, k_title, k_ink);
    label("Profile name", 27, 138, 180, 30, k_normal, k_muted);
    label("Letters, numbers, underscores and hyphens", 530, 138, edge - 530, 30, k_small, k_muted);
    input("##id", m_new_id, 212, 138, 302, !busy());
    label("Disc image", 27, 192, 180, 30, k_normal, k_muted);
    input("##disc", m_disc, 212, 192, edge - 340, !busy());
    if (button("Browse...", edge - 116, 187, 116, 40, false, !busy() && !m_picking)) { pick(e_pick::disc); }
    label("PNACH (optional)", 27, 246, 180, 30, k_normal, k_muted);
    input("##import patch", m_import_patch, 212, 246, edge - 340, !busy());
    if (ImGui::IsItemDeactivatedAfterEdit()) { load_sections({m_import_patch}, m_import_sections); }
    if (button("Browse...", edge - 116, 241, 116, 40, false, !busy() && !m_picking)) { pick(e_pick::import_patch); }
    label("Sections", 27, 300, 180, 30, k_normal, k_muted);
    section_combo("##import section", m_import_sections, 212, 300, edge - 459);
    label("You can also drop files on this window, or several discs or a folder of them.", 27, 340, 500, 24, k_small, k_muted);
    if (button("Import and play", edge - 216, 300, 216, 50, true, !busy())) { import_game(false); }
    if (button("Restore a backup...", edge - 216, 358, 216, 36, false, !busy())) { show_backups(); }
}

void c_launcher::draw_graphics()
{
    label("Options    /    " + title(m_selected), 26, 78, right() - 26, 46, k_title, k_ink);
    int scale = m_graphics.m_scale - 1, upscale = m_graphics.m_upscale / 2;
    const std::function<std::string(int)> on_off = [](int i) { return std::string(i ? "On" : "Off"); };
    // Two columns of four, each option with a line about it below
    const auto option = [this](int place, const char* id, const char* name, const char* about, int& choice, int count,
                               const std::function<std::string(int)>& text)
    {
        const float x = place < 4 ? 27.0f : 484.0f, y = 124 + static_cast<float>(place % 4) * 52;
        label(name, x, y, 176, 28, k_normal, k_ink);
        combo(id, choice, count, text, x + 180, y, 215, !busy());
        label(about, x, y + 28, 430, 18, k_small, k_muted);
    };
    option(0, "##scale", "Internal resolution", "Higher scales use more GPU memory.", scale, 3,
           [](int i) { return std::string(i == 0 ? "1x (Native)" : i == 1 ? "2x" : "3x"); });
    option(1, "##upscale", "Texture upscaling", "Scale2x smooths edges on eligible textures.", upscale, 2,
           [](int i) { return std::string(i ? "2x (Scale2x)" : "Off"); });
    option(2, "##smooth", "Edge smoothing", "Softens jagged edges in the finished picture.", m_graphics.m_smooth, 2, on_off);
    option(3, "##deinterlace", "Deinterlacing", "Blends the two fields of interlaced games, which stops them shaking.",
           m_graphics.m_deinterlace, 2, on_off);
    option(4, "##aspect", "Aspect ratio", "Automatic follows the game's patch, or is 4:3 without one.", m_graphics.m_aspect,
           static_cast<int>(k_aspects.size()), [](int i) { return std::string(k_aspects[static_cast<std::size_t>(i)]); });
    option(5, "##clamp", "Sprite UV clamp", "Limits texture bleed at sprite edges.", m_graphics.m_clamp, 2, on_off);
    option(6, "##fullscreen", "Start in fullscreen", "F11 switches while you play, and F1 lists the keys.", m_graphics.m_fullscreen, 2, on_off);
    option(7, "##pause", "Pause when unfocused", "Holds the game while you use another window.", m_graphics.m_pause, 2, on_off);
    m_graphics.m_scale = scale + 1;
    m_graphics.m_upscale = upscale * 2;
    if (button("Defaults", 27, 344, 140, 46, false, !busy())) { m_graphics = {}; }
    label("Applies on the next native launch.", 187, 344, 370, 46, k_normal, k_muted);
    const bool save = button("Save", right() - 336, 344, 125, 46, false, !busy());
    const bool save_and_play = button("Save and play", right() - 199, 344, 199, 46, true, !busy());
    if (!save && !save_and_play) { return; }
    if (!save_graphics()) { return error("Could not save the options for " + title(m_selected)); }
    report("Options saved for " + title(m_selected), false);
    show(e_page::library, "Play");
    if (save_and_play) { play(false); }
}

void c_launcher::draw_control(e_control control, float x, float y)
{
    constexpr float name = 92, cell = 95, height = 23;
    const auto& binding = m_controls[control];
    ImGui::PushFont(nullptr, k_small);
    // The names end next to their buttons.
    const float width = std::ceil(ImGui::CalcTextSize(controls::control_name(control)).x) / m_scale;
    label(controls::control_name(control), x + name - 8 - width, y, width + 1, height, k_small, k_ink);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2{px(4), px(2)});
    for (const bool pad : {false, true})
    {
        const bool waiting = m_capture && m_capture->m_control == control && m_capture->m_pad == pad;
        const auto text = waiting ? "Press..." : pad ? controls::pad_names(binding, first_pad()) : controls::key_names(binding);
        // The selection stays on it when the text changes.
        if (button(((text.empty() ? "-" : text) + "###input").c_str(), x + name + (pad ? cell + 3 : 0), y, cell, height, waiting, !busy()))
        {
            wait_for(control, pad);
        }
        if (!busy() && (ImGui::IsItemClicked(ImGuiMouseButton_Right) || (ImGui::IsItemFocused() && !m_capture &&
            (ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_NavGamepadContextMenu, false)))))
        {
            stop_waiting();
            if (pad) { m_controls[control].m_pad.clear(); }
            else { m_controls[control].m_keys.clear(); }
        }
        if (ImGui::CalcTextSize(text.c_str()).x > px(cell - 8)) { ImGui::SetItemTooltip("%s", text.c_str()); }
    }
    ImGui::PopStyleVar();
    ImGui::PopFont();
}

void c_launcher::draw_controls()
{
    label(m_selected.empty() ? "Controls" : "Controls    /    " + title(m_selected), 26, 72, 560, 46, k_title, k_ink);
    label("Click to change, right-click to clear", 625, 84, right() - 625, 30, k_small, k_muted);
    for (std::size_t i = 0; i < k_control_columns.size(); ++i)
    {
        const float x = 27 + static_cast<float>(i) * 299;
        label("Keyboard", x + 92, 121, 95, 20, k_small, k_muted);
        label("Gamepad", x + 190, 121, 95, 20, k_small, k_muted);
        for (std::size_t j = 0; j < k_control_columns[i].size(); ++j) { draw_control(k_control_columns[i][j], x, 142 + static_cast<float>(j) * 25.5f); }
    }
    label("Applies to", 27, 357, 74, 32, k_normal, k_ink);
    const auto scope = [this](int i) { return i ? "Only " + title(m_selected) : std::string("All games"); };
    if (combo("##scope", m_own_controls, m_selected.empty() ? 1 : 2, scope, 105, 357, 190, !busy()))
    {
        stop_waiting();
        // A game without its own controls starts out with the ones on screen.
        if (!m_own_controls) { m_controls = controls::defaults(); }
        load_controls(m_own_controls ? controls::own_file(controls_game()) : controls::shared_file(controls_game()));
    }
    label("Stick deadzone", 313, 357, 112, 32, k_normal, k_ink);
    int deadzone = (m_controls.m_deadzone + 2) / 5;
    if (combo("##deadzone", deadzone, 11, [](int i) { return std::to_string(i * 5) + "%"; }, 428, 357, 76, !busy()))
    {
        m_controls.m_deadzone = deadzone * 5;
    }
    if (button("Defaults", right() - 392, 353, 100, 40, false, !busy()))
    {
        stop_waiting();
        m_controls = controls::defaults();
    }
    const bool save = button("Save", right() - 284, 353, 90, 40, false, !busy());
    const bool save_and_play = button("Save and play", right() - 186, 353, 186, 40, true, !busy() && !m_selected.empty());
    if (!save && !save_and_play) { return; }
    if (!save_controls()) { return error("Could not save the controls"); }
    show(e_page::library, "Play");
    report(m_own_controls ? "Controls saved for " + title(m_selected) : "Controls saved for all games", false);
    if (save_and_play) { play(false); }
}

void c_launcher::draw_patches()
{
    const float edge = right();
    label("Patches    /    " + title(m_selected), 26, 78, edge - 26, 46, k_title, k_ink);
    label("Active", 27, 124, 160, 28, k_normal, k_muted);
    label(m_active_patch, 212, 124, edge - 212, 28, k_normal, k_mint);
    label("PNACH file", 27, 162, 160, 30, k_normal, k_muted);
    input("##patch", m_patch, 212, 162, edge - 456, !busy());
    if (ImGui::IsItemDeactivatedAfterEdit())
    {
        m_more_patches.clear();
        load_sections(patch_files(), m_patch_sections);
    }
    if (button("Browse...", edge - 232, 157, 112, 40, false, !busy() && !m_picking)) { pick(e_pick::patch); }
    if (button("Add...", edge - 112, 157, 112, 40, false, !busy() && !m_picking)) { pick(e_pick::more_patches); }
    label("Sections", 27, 206, 160, 28, k_normal, k_muted);
    std::string more;
    for (const auto& file : m_more_patches) { more += (more.empty() ? "and " : ", ") + path_text(text_path(file).filename()); }
    label(more, 27, 234, 176, 28, k_small, k_muted);
    ImGui::SetCursorPos({px(212), px(206)});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{0, 0});
    ImGui::BeginChild("sections", {px(edge - 212), px(112)}, ImGuiChildFlags_NavFlattened);
    ImGui::BeginDisabled(busy());
    for (std::size_t i = 0; i < m_patch_sections.m_names.size(); ++i) { section_row(m_patch_sections, i); }
    ImGui::EndDisabled();
    ImGui::EndChild();
    ImGui::PopStyleVar();
    if (m_patch_sections.m_names.empty() && m_patch_sections.m_ungrouped) { label("This file has no sections. All of it applies.", 220, 208, 500, 28, k_normal, k_muted); }
    label(m_patch_sections.m_ungrouped && !m_patch_sections.m_names.empty() ? "The lines outside these sections apply as well. Applying rebuilds the game." :
          "Applying rebuilds the native game from the original program. Start a fresh session then.", 27, 322, edge - 27, 22, k_small, k_muted);
    if (button("Disable patches", 27, 348, 180, 46, false, !busy())) { start({"patches", m_selected, "clear"}); }
    if (button("Apply", edge - 336, 348, 125, 46, false, !busy())) { apply_patch(false); }
    if (button("Apply and play", edge - 199, 348, 199, 46, true, !busy())) { apply_patch(true); }
}

void c_launcher::draw_rename()
{
    const float edge = right();
    label("Rename    /    " + title(m_selected), 26, 78, edge - 26, 46, k_title, k_ink);
    label("Title", 27, 145, 160, 30, k_normal, k_ink);
    bool entered = input("##title", m_new_title, 196, 145, edge - 196, !busy(), m_new_name);
    label("What the launcher and the game's window show. Leave it empty to show the game ID.", 196, 180, edge - 196, 24, k_small, k_muted);
    label("Game ID", 27, 221, 160, 30, k_normal, k_ink);
    entered = input("##name", m_new_name, 196, 221, edge - 196, !busy()) || entered;
    label("The name of the game's folders and memory card, and in commands. After changing it, the next play may rebuild.",
          196, 256, edge - 196, 24, k_small, k_muted);
    const bool cancel = button("Cancel", edge - 308, 304, 148, 40, false, !busy());
    if (cancel || (!m_dialog && ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
    {
        report("Ready", false);
        return show(e_page::library, "Play");
    }
    if (button("Rename", edge - 148, 304, 148, 40, true, !busy()) || entered) { save_name(); }
}

void c_launcher::show_backups()
{
    m_backups = game_backup::list(m_root);
    const auto newest = std::find_if(m_backups.begin(), m_backups.end(), [this](const auto& backup) { return backup.m_id == m_selected; });
    m_backup = newest == m_backups.end() ? 0 : static_cast<std::size_t>(newest - m_backups.begin());
    if (m_page == e_page::backups) { return; }
    show(e_page::backups, nullptr);
    report("Ready", false);
}

void c_launcher::restore(const fs::path& path)
{
    const auto backup = game_backup::named(path);
    std::error_code ec;
    const auto file = path_text(path);
    if (backup.m_id.empty() || !fs::exists(m_root / "games" / text_path(backup.m_id), ec)) { return start({"restore", file}); }
    m_dialog = s_dialog{"Restore a backup", "Replace " + title(backup.m_id) + " with the backup from " + card_files::stamp_text(backup.m_stamp) + "?\n\n"
        "Memory cards, quick saves, patches and options go back to how they were then. What was saved since is lost, "
        "unless you make another backup first.\n\nClose any other programs using the game first. The next play compiles it again.", "Replace",
        [this, file] { start({"restore", file, "--replace"}); }};
}

void c_launcher::draw_backups()
{
    const float edge = right(), w = edge - 26 - 212;
    label("Backups", 26, 72, edge - 26, 46, k_title, k_ink);
    label("Each holds a game with its disc and saves.", 27, 120, 460, 24, k_small, k_muted);
    ImGui::SetCursorPos({px(k_margin), px(146)});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{0, 0});
    ImGui::BeginChild("backups", {px(w), px(210)}, ImGuiChildFlags_NavFlattened);
    ImGui::BeginDisabled(busy());
    for (std::size_t i = 0; i < m_backups.size(); ++i)
    {
        const auto& backup = m_backups[i];
        const bool here = i == m_backup;
        const auto at = ImGui::GetCursorScreenPos();
        ImGui::PushID(static_cast<int>(i));
        if (row("", here, px(30), 8, ImGuiSelectableFlags_SelectOnNav)) { m_backup = i; }
        const auto color = ImGui::GetColorU32(here ? k_mint : k_ink);
        const float y = std::floor(at.y + (px(30) - ImGui::GetFontSize()) / 2);
        const auto name = title(backup.m_id), size = disk_space::bytes_text(backup.m_bytes);
        ImGui::PushClipRect(at, {at.x + px(w - 270), at.y + px(30)}, true);
        ImGui::GetWindowDrawList()->AddText({at.x + px(8), y}, color, name.c_str());
        ImGui::PopClipRect();
        ImGui::GetWindowDrawList()->AddText({at.x + px(w - 260), y}, color, card_files::stamp_text(backup.m_stamp).c_str());
        ImGui::GetWindowDrawList()->AddText({std::floor(at.x + px(w - 14) - ImGui::CalcTextSize(size.c_str()).x), y}, color, size.c_str());
        ImGui::PopID();
    }
    ImGui::EndDisabled();
    ImGui::EndChild();
    ImGui::PopStyleVar();
    if (m_backups.empty()) { label("No backups yet", 34, 148, 300, 28, k_normal, k_muted); }
    const float x = edge - 200;
    const auto* chosen = m_backup < m_backups.size() ? &m_backups[m_backup] : nullptr;
    if (button("Restore", x, 146, 200, 40, chosen != nullptr, !busy() && chosen)) { restore(chosen->m_path); }
    if (button("Other file...", x, 194, 200, 40, false, !busy() && !m_picking)) { pick(e_pick::backup); }
    if (button("Delete...", x, 242, 200, 40, false, !busy() && chosen))
    {
        m_dialog = s_dialog{"Delete backup", "Delete the backup of " + title(chosen->m_id) + " from " + card_files::stamp_text(chosen->m_stamp) +
            "?\n\nThis cannot be undone. The game in the library stays.", "Delete",
            [this, path = chosen->m_path]
            {
                std::error_code ec;
                const bool gone = fs::remove(path, ec);
                show_backups();
                if (!gone) { return error("Could not delete the backup"); }
                report("Backup deleted", false);
            }};
    }
    if (button("Back up this game", x, 306, 200, 50, false, !busy() && !m_selected.empty())) { start({"backup", m_selected}); }
    if (!m_selected.empty()) { label("Selected in the library: " + title(m_selected), 27, 362, edge - 27, 24, k_small, k_muted); }
}

void c_launcher::draw_saves()
{
    label("Saves    /    " + title(m_selected), 26, 72, right() - 26, 46, k_title, k_ink);
    label("Memory card", 27, 120, 270, 24, k_small, k_muted);
    ImGui::SetCursorPos({px(k_margin), px(146)});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{0, 0});
    ImGui::BeginChild("cards", {px(280), px(210)}, ImGuiChildFlags_NavFlattened);
    ImGui::BeginDisabled(busy());
    if (row(m_card_time.empty() ? "No saves yet" : "In use, saved " + m_card_time, m_card == 0, px(30), 8, ImGuiSelectableFlags_SelectOnNav)) { m_card = 0; }
    for (std::size_t i = 0; i < m_cards.size(); ++i)
    {
        ImGui::PushID(m_cards[i].m_stamp.c_str());
        if (row("Copy from " + card_files::stamp_text(m_cards[i].m_stamp), m_card == i + 1, px(30), 8, ImGuiSelectableFlags_SelectOnNav)) { m_card = i + 1; }
        ImGui::PopID();
    }
    ImGui::EndDisabled();
    ImGui::EndChild();
    ImGui::PopStyleVar();
    const auto folder = m_root / "games" / text_path(m_selected);
    const auto* copy = m_card && m_card <= m_cards.size() ? &m_cards[m_card - 1] : nullptr;
    if (button("Use copy", 318, 146, 112, 40, copy != nullptr, !busy() && copy))
    {
        replace_card(m_selected, copy->m_path, "the copy from " + card_files::stamp_text(copy->m_stamp));
    }
    if (button("Export...", 318, 194, 112, 40, false, !busy() && !m_picking && (copy || !m_card_time.empty())))
    {
        m_export = copy ? copy->m_path : card_files::card(folder, m_selected);
        pick(e_pick::export_card);
    }
    if (button("Import...", 318, 242, 112, 40, false, !busy() && !m_picking)) { pick(e_pick::card); }
    label("Playing keeps a copy whenever the card changed.", 27, 362, 420, 24, k_small, k_muted);

    const float left = 470;
    label("Quick saves", left + 1, 120, 200, 24, k_small, k_muted);
    ImGui::SetCursorPos({px(left), px(146)});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{0, 0});
    ImGui::BeginChild("slots", {px(232), px(150)}, ImGuiChildFlags_NavFlattened);
    ImGui::BeginDisabled(busy());
    for (int slot = 0; slot <= quick_saves::k_slots; ++slot)
    {
        const auto& time = m_slots[static_cast<std::size_t>(slot)];
        ImGui::PushID(slot);
        if (row((slot == quick_saves::k_continue ? std::string("Auto") : std::to_string(slot) + "    ") + "    " + (time.empty() ? "Empty" : time), slot == m_slot, px(25), 8, ImGuiSelectableFlags_SelectOnNav) && slot != m_slot)
        {
            show_slot(slot);
        }
        ImGui::PopID();
    }
    ImGui::EndDisabled();
    ImGui::EndChild();
    ImGui::PopStyleVar();
    draw_picture(m_slot_picture, left + 244, 146, k_slot_width, k_slot_height);
    const bool saved = !m_slots[static_cast<std::size_t>(m_slot)].empty();
    if (button("Play from here", left, 308, 150, 40, saved, !busy() && saved))
    {
        play_from(m_slot);
    }
    if (button("Delete...", left + 162, 308, 100, 40, false, !busy() && saved))
    {
        m_dialog = s_dialog{"Quick save", (m_slot == quick_saves::k_continue ? std::string("Delete the automatic save of ") : "Delete the quick save in slot " + std::to_string(m_slot) + " of ") + title(m_selected) + "?\n\nThis cannot be undone.", "Delete",
            [this, folder, slot = m_slot]
            {
                const bool gone = quick_saves::erase(folder, slot);
                select(m_selected);
                show_saves();
                if (!gone) { return error("Could not delete the quick save"); }
                report("Quick save deleted", false);
            }};
    }
    label("Auto is written while you play and when you close the game.", left + 1, 362, 440, 24, k_small, k_muted);
}

void c_launcher::draw_space()
{
    const float edge = right(), w = edge - 26 - 192, data = 26 + w - 268, code = 26 + w - 134, builds = 26 + w - 14;
    label("Disk space", 26, 72, edge - 26, 46, k_title, k_ink);
    const auto draw_right = [](const std::string& text, float x, float y, ImU32 color)
    {
        const auto size = ImGui::CalcTextSize(text.c_str());
        ImGui::GetWindowDrawList()->AddText({std::floor(x - size.x), std::floor(y - size.y / 2)}, color, text.c_str());
    };
    const auto origin = ImGui::GetWindowPos();
    draw_right("Game files", origin.x + px(data), origin.y + px(131), k_muted);
    draw_right("Code", origin.x + px(code), origin.y + px(131), k_muted);
    draw_right("Builds", origin.x + px(builds), origin.y + px(131), k_muted);
    ImGui::SetCursorPos({px(k_margin), px(146)});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{0, 0});
    ImGui::BeginChild("space", {px(w), px(210)}, ImGuiChildFlags_NavFlattened);
    ImGui::BeginDisabled(busy());
    const disk_space::s_usage* chosen = nullptr;
    if (m_space)
    {
        for (const auto& game : m_space->m_games)
        {
            const bool here = game.m_id == m_space_game;
            if (here) { chosen = &game; }
            const float y = ImGui::GetCursorScreenPos().y + px(15);
            ImGui::PushID(game.m_id.c_str());
            const auto text = title(game.m_id);
            const auto at = ImGui::GetCursorScreenPos();
            if (row("", here, px(30), 8, ImGuiSelectableFlags_SelectOnNav)) { m_space_game = game.m_id; }
            const auto color = ImGui::GetColorU32(here ? k_mint : k_ink);
            // A long title stays clear of the numbers.
            ImGui::PushClipRect(at, {origin.x + px(data - 80), at.y + px(30)}, true);
            ImGui::GetWindowDrawList()->AddText({at.x + px(8), std::floor(y - ImGui::GetFontSize() / 2)}, color, text.c_str());
            ImGui::PopClipRect();
            draw_right(disk_space::bytes_text(game.m_data), origin.x + px(data), y, color);
            draw_right(disk_space::bytes_text(game.m_code), origin.x + px(code), y, color);
            draw_right(disk_space::bytes_text(game.m_builds), origin.x + px(builds), y, color);
            ImGui::PopID();
        }
    }
    ImGui::EndDisabled();
    ImGui::EndChild();
    ImGui::PopStyleVar();
    if (!m_space) { label("Measuring...", 34, 148, 300, 28, k_normal, k_muted); }
    const float x = edge - 180;
    if (button("Remove builds", x, 146, 180, 40, false, !busy() && chosen && chosen->m_builds))
    {
        start({"space", chosen->m_id, "--remove-builds"});
    }
    label("The next play compiles it again.", x + 1, 190, 180, 24, k_small, k_muted);
    if (button("Remove leftovers...", x, 226, 180, 40, false, !busy() && m_space && !m_space->m_leftovers.empty())) { remove_leftovers(); }
    if (m_space)
    {
        label(m_space->m_leftovers.empty() ? "No game left any." : disk_space::bytes_text(m_space->m_leftover_bytes) + " of games that are gone", x + 1, 270, 180, 24, k_small, k_muted);
        std::error_code ec;
        const auto unused = fs::space(m_root, ec).available;
        label("Tools for all games " + disk_space::bytes_text(m_space->m_tools) + "    /    Backups " + (m_space->m_backups ? disk_space::bytes_text(m_space->m_backups) : "none") +
              (ec ? std::string() : "    /    Free on this disk " + disk_space::bytes_text(unused)), 27, 362, edge - 27, 24, k_small, k_muted);
    }
}

void c_launcher::draw_settings()
{
    const float edge = right();
    label("Tool setup", 26, 78, 500, 46, k_title, k_ink);
#ifdef _WIN32
    label("LLVM SDK", 27, 148, 180, 30, k_normal, k_muted);
    input("##llvm", m_llvm, 212, 148, edge - 340, !busy());
    if (button("Browse...", edge - 116, 143, 116, 40, false, !busy() && !m_picking)) { pick(e_pick::compiler); }
    label("Choose clang-cl.exe or enter the SDK root. The workbench saves this location.", 27, 192, edge - 27, 30, k_normal, k_muted);
#else
    label("Uses clang when it is installed, or the compiler named by CXX.", 27, 148, edge - 27, 30, k_normal, k_muted);
    label("Adding a game sets up what it needs, so this is optional.", 27, 186, edge - 27, 30, k_normal, k_muted);
#endif
    label("Native setup prepares SDL3 and the GPU backend. Browser setup also installs Emscripten and builds SDL3 for it.",
          27, 230, edge - 27, 30, k_normal, k_muted);
    if (button("Set up native", 26, 296, 202, 50, true, !busy())) { set_up(false); }
    if (button("Set up native + browser", 240, 296, 244, 50, false, !busy())) { set_up(true); }
    if (button("Disk space...", 26, 354, 202, 38, false, !busy())) { show_space(); }
    label("Updates", 520, 296, 74, 50, k_normal, k_muted);
    if (combo("##updates", m_auto_update, 2, [](int i) { return std::string(i ? "Only when I ask" : "Check at each start"); }, 592, 305, 178, !busy()))
    {
        std::ofstream(m_preferences / "update-check.txt") << (m_auto_update ? "off" : "on") << '\n';
    }
    if (button("Check now", edge - 132, 301, 132, 40, false, !busy() && !m_checker.running())) { look_for_update(true); }
}

void c_launcher::draw_status()
{
    const bool serving = m_process.running() && m_command == "serve";
    const float edge = right(), y = status_top();
    // Next to the covers there is no log to follow.
    const bool covers = shows_covers();
    const float third = edge - (covers ? 264.0f : 458.0f);
    const bool measuring = measured();
    const bool failed = !m_process.running() && !m_failure.empty();
    const float width = (serving || measuring || failed ? third : edge - (covers ? 118.0f : 312.0f)) - 39;
    if (measuring)
    {
        const auto time = clock_now();
        // Playing a game whose sources changed builds it without saying so.
        const auto stage = m_command == "run" && m_progress.stage().empty() ? "Updating the game" : m_progress.stage();
        const auto place = m_batch ? "Game " + std::to_string(m_batch->m_started) + " of " + std::to_string(m_batch->m_total) + "    /    " : std::string();
        label(m_cancelled ? "Cancelling..." : place + (stage.empty() ? m_status : m_command_game.empty() ? stage : m_command_game + "    /    " + stage),
              27, y - 2, width, 20, k_normal, k_mint);
        std::string text;
        if (m_progress.total())
        {
            text = m_progress.percent() ? std::to_string(m_progress.done()) + "%    /    " :
                std::to_string(m_progress.done()) + " of " + std::to_string(m_progress.total()) + "    /    ";
        }
        if (const auto left = m_progress.remaining(time)) { text += c_launcher_progress::remaining_text(*left) + "    /    "; }
        label(text + clock_text(m_progress.elapsed(time)) + " so far", 27, y + 17, width, 18, k_small, k_muted);
        const auto origin = ImGui::GetWindowPos();
        const auto bar = [&](float from, float to, ImU32 color)
        {
            ImGui::GetWindowDrawList()->AddRectFilled({origin.x + px(27 + width * from), origin.y + px(y + 37)},
                                                      {origin.x + px(27 + width * to), origin.y + px(y + 41)}, color, px(2));
        };
        bar(0, 1, k_field);
        if (m_progress.done()) { bar(0, m_progress.fraction(), k_mint); }
        if (button("Cancel##command", third, y, 136, 36, false, !m_cancelled)) { cancel(); }
    }
    else { label(m_status, 27, y, width, 38, k_normal, m_failed ? k_problem : k_mint); }
    if (failed && button("Copy report", third, y, 136, 36, false, !m_reporter.running())) { prepare_report(); }
    if (serving && button("Stop server", third, y, 136, 36)) { m_process.stop(); }
    if (!covers && button(m_following ? "Follow output (on)##follow" : "Follow output (off)##follow", edge - 312, y, 184, 36, m_following))
    {
        m_following = !m_following;
        m_to_latest = m_following;
    }
    if (button("Open log", edge - 118, y, 118, 36, false, !m_log_path.empty()) && !open_path(m_log_path))
    {
        error(std::string("Could not open the log: ") + SDL_GetError());
    }
}

void c_launcher::draw_log()
{
    ImGui::SetCursorPos({px(k_margin), px(449)});
    ImGui::PushStyleColor(ImGuiCol_ChildBg, k_field);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{0, 0});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{px(6), px(4)});
    ImGui::PushFont(m_mono, k_mono);
    // Rows reach across the box even when the text does not.
    const float inside = right() - k_margin - 12 - ImGui::GetStyle().ScrollbarSize / m_scale;
    ImGui::SetNextWindowContentSize({px(std::max(m_longest_line + 8, inside)), 0});
    ImGui::BeginChild("log", {px(right() - k_margin), px(m_height - 449 - 25)}, ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_HorizontalScrollbar);
    const auto count = static_cast<int>(m_lines.size());
    // Lines are chosen whole, with the mouse or Shift and the arrow keys.
    const auto choose = [this, count](const ImGuiMultiSelectIO* io)
    {
        for (const auto& request : io->Requests)
        {
            const bool all = request.Type == ImGuiSelectionRequestType_SetAll;
            if (all) { m_marked.clear(); }
            const ImS64 first = all ? m_first_line : std::max<ImS64>(request.RangeFirstItem, m_first_line);
            const ImS64 last = all ? m_first_line + count - 1 : static_cast<ImS64>(request.RangeLastItem);
            for (ImS64 line = first; line <= last; ++line)
            {
                if (request.Selected) { m_marked.insert(line); }
                else { m_marked.erase(line); }
            }
        }
    };
    auto* io = ImGui::BeginMultiSelect(ImGuiMultiSelectFlags_BoxSelect1d | ImGuiMultiSelectFlags_ClearOnEscape |
                                       ImGuiMultiSelectFlags_ClearOnClickVoid | ImGuiMultiSelectFlags_NoSelectOnRightClick,
                                       static_cast<int>(m_marked.size()), count);
    choose(io);
    ImGuiListClipper clipper;
    clipper.Begin(count, ImGui::GetTextLineHeight());
    if (io->RangeSrcItem >= m_first_line && io->RangeSrcItem < m_first_line + count)
    {
        clipper.IncludeItemByIndex(static_cast<int>(io->RangeSrcItem - m_first_line));
    }
    while (clipper.Step())
    {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
        {
            const auto& line = m_lines[static_cast<std::size_t>(i)];
            const ImS64 number = m_first_line + i;
            const auto from = ImGui::GetCursorScreenPos();
            ImGui::PushID(reinterpret_cast<const void*>(static_cast<std::intptr_t>(number)));
            ImGui::SetNextItemSelectionUserData(number);
            ImGui::Selectable("##line", m_marked.contains(number), 0, {0, ImGui::GetTextLineHeight()});
            ImGui::PopID();
            ImGui::GetWindowDrawList()->AddText(from, k_ink, line.data(), line.data() + line.size());
        }
    }
    choose(ImGui::EndMultiSelect());
    const auto copy = [this]
    {
        std::string text;
        for (const auto line : m_marked) { text += m_lines[static_cast<std::size_t>(line - m_first_line)] + '\n'; }
        ImGui::SetClipboardText(text.c_str());
    };
    if (!m_marked.empty() && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_C)) { copy(); }
    if (m_to_latest)
    {
        ImGui::SetScrollHereY(1);
        ImGui::SetScrollX(0);
        m_to_latest = false;
    }
    ImGui::PopFont();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{px(10), px(8)});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{px(8), px(8)});
    if (ImGui::BeginPopupContextWindow("log menu"))
    {
        if (ImGui::MenuItem("Copy", ImGui::GetIO().ConfigMacOSXBehaviors ? "Cmd+C" : "Ctrl+C", false, !m_marked.empty())) { copy(); }
        if (ImGui::MenuItem("Select all"))
        {
            for (int i = 0; i < count; ++i) { m_marked.insert(m_first_line + i); }
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(2);
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
}

void c_launcher::draw_dialog()
{
    if (!m_dialog) { return; }
    const auto& g = *ImGui::GetCurrentContext();
    const auto id = m_dialog->m_title + "###dialog";
    const bool opened = !ImGui::IsPopupOpen("###dialog");
    if (opened) { ImGui::OpenPopup("###dialog"); }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, {0.5f, 0.5f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{px(20), px(16)});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, px(1));
    bool confirmed = false, dismissed = false;
    if (ImGui::BeginPopupModal(id.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove |
                               ImGuiWindowFlags_NoSavedSettings))
    {
        ImGui::PushTextWrapPos(px(580));
        ImGui::TextUnformatted(m_dialog->m_text.c_str());
        ImGui::PopTextWrapPos();
        ImGui::Dummy({px(560), px(8)});
        const ImVec2 size{px(130), px(38)};
        const bool decide = !m_dialog->m_confirm.empty();
        ImGui::SetCursorPosX(px(decide ? 580.0f - 268 : 580.0f - 130));
        if (decide)
        {
            confirmed = ImGui::Button(m_dialog->m_confirm.c_str(), size);
            ImGui::SameLine(0, px(8));
        }
        // The harmless answer is the one Enter gives.
        if (opened) { ImGui::SetKeyboardFocusHere(); }
        dismissed = ImGui::Button(decide ? m_dialog->m_dismiss.c_str() : "OK", size) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
            ImGui::IsKeyPressed(ImGuiKey_NavGamepadCancel, false);
        if (confirmed || dismissed) { ImGui::CloseCurrentPopup(); }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(2);
    if (!confirmed && !dismissed) { return; }
    // The action may well open the next dialog.
    const auto action = std::exchange(m_dialog, std::nullopt)->m_action;
    if (confirmed && action) { action(); }
}

void c_launcher::draw()
{
    const auto* viewport = ImGui::GetMainViewport();
    m_width = std::max(k_width, viewport->WorkSize.x / m_scale);
    m_height = std::max(k_height, viewport->WorkSize.y / m_scale);
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    ImGui::PushFont(m_font, k_normal);
    ImGui::Begin("launcher", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                 ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);
    draw_header();
    // The page a frame starts with is the page it finishes.
    switch (m_page)
    {
    case e_page::library: draw_library(); break;
    case e_page::add_game: draw_add_game(); break;
    case e_page::settings: draw_settings(); break;
    case e_page::graphics: draw_graphics(); break;
    case e_page::controls: draw_controls(); break;
    case e_page::patches: draw_patches(); break;
    case e_page::rename: draw_rename(); break;
    case e_page::saves: draw_saves(); break;
    case e_page::space: draw_space(); break;
    case e_page::backups: draw_backups(); break;
    case e_page::screenshots: draw_screenshots(); break;
    }
    draw_status();
    if (!shows_covers()) { draw_log(); }
    draw_game_menu();
    draw_dialog();
    turn_page();
    m_occupied = ImGui::IsAnyItemActive() || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
    ImGui::End();
    ImGui::PopFont();
}

bool save_screenshot(SDL_Renderer* renderer, const char* path)
{
    SDL_Surface* surface = SDL_RenderReadPixels(renderer, nullptr);
    const bool saved = surface && SDL_SaveBMP(surface, path);
    SDL_DestroySurface(surface);
    return saved;
}

int run(SDL_Window* window, SDL_Renderer* renderer, const char* screenshot, bool updated, const char* game)
{
    c_launcher launcher(window, renderer);
    if (updated) { launcher.updated(); }
    if (game) { launcher.play_alone(game); }
    if (!screenshot && !updated && !game && launcher.looks_for_updates()) { launcher.look_for_update(false); }
    bool shown = launcher.wants_window();
    if (shown) { SDL_ShowWindow(window); }
    // The interface settles over a few frames after each event, the longest being
    // the fade behind a dialog. It then stays as it is until the next one.
    constexpr int settle = 12;
    int frames = settle;
    bool output = false;
    Uint64 output_due = 0;
    bool pad_used = false;
    strings drops;
    for (;;)
    {
        constexpr Sint32 blink = 250, second = 1000;
        Sint32 timeout = -1;
        if (frames > 0) { timeout = 0; }
        else if (output) { timeout = static_cast<Sint32>(output_due - std::min(output_due, SDL_GetTicks())); }
        else if (ImGui::GetIO().WantTextInput) { timeout = blink; }
        else if (launcher.measured()) { timeout = second; }
        SDL_Event event;
        bool available = SDL_WaitEventTimeout(&event, timeout);
        if (!available && (timeout == blink || timeout == second)) { frames = 1; }
        for (; available; available = SDL_PollEvent(&event))
        {
            if (event.type == g_wake_event)
            {
                g_wake_pending = false;
                output = true;
                continue;
            }
            if (launcher.capture(event))
            {
                frames = settle;
                continue;
            }
            // Sticks never rest. Only a real move below draws anything.
            if (launcher.pad_event(event)) { continue; }
            if (event.type == SDL_EVENT_DROP_FILE) { drops.emplace_back(event.drop.data); }
            if (event.type == SDL_EVENT_DROP_COMPLETE) { launcher.dropped(std::exchange(drops, {})); }
            ImGui_ImplSDL3_ProcessEvent(&event);
            if (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED) { launcher.seen(); }
            if (event.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) { launcher.scale_changed(); }
            if ((event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) && launcher.can_close()) { return 0; }
            frames = settle;
        }
        if (launcher.closed()) { return 0; }
        if (output && SDL_GetTicks() >= output_due)
        {
            launcher.update();
            output = false;
            output_due = SDL_GetTicks() + k_output_interval;
            frames = std::max(frames, 2);
        }
        // Hidden, it would wait for an event that may never come.
        if (launcher.closed()) { return 0; }
        if (launcher.wants_window() != shown)
        {
            shown = !shown;
            shown ? SDL_ShowWindow(window) : SDL_HideWindow(window);
            frames = settle;
        }
        if (!shown)
        {
            frames = 0;
            continue;
        }
        launcher.hold_pads();
        // One frame more after letting go, for the interface to see it
        const bool pad_now = launcher.pad_active();
        if (pad_now || pad_used) { frames = settle; }
        pad_used = pad_now;
        if (frames <= 0) { continue; }
        --frames;
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        launcher.feed_pads();
        ImGui::NewFrame();
        launcher.draw();
        if (launcher.unfinished()) { frames = std::max(frames, 1); }
        ImGui::Render();
        const auto& scale = ImGui::GetIO().DisplayFramebufferScale;
        SDL_SetRenderScale(renderer, scale.x, scale.y);
        const auto& clear = launcher.clear_color();
        SDL_SetRenderDrawColorFloat(renderer, clear.x, clear.y, clear.z, 1);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        if (screenshot && frames == 0)
        {
            const bool saved = save_screenshot(renderer, screenshot);
            if (!saved) { SDL_Log("Could not save %s: %s", screenshot, SDL_GetError()); }
            return saved ? 0 : 1;
        }
        SDL_RenderPresent(renderer);
    }
}

int fail(const char* what)
{
    const auto message = std::string(what) + ": " + SDL_GetError();
    SDL_Log("%s", message.c_str());
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "PS2 Web Recomp", message.c_str(), nullptr);
    return 1;
}
}

int main(int argc, char** argv)
{
    // Draws the window once into a BMP file, which checks that it can start.
    const char* screenshot = argc == 3 && std::string_view(argv[1]) == "--screenshot" ? argv[2] : nullptr;
    // How a launcher that updated itself starts the new one
    const bool updated = argc == 2 && std::string_view(argv[1]) == "--updated";
    const char* game = argc == 3 && std::string_view(argv[1]) == "--play" ? argv[2] : nullptr;
    if (argc > 1 && !screenshot && !updated && !game)
    {
        SDL_Log("Usage: ps2launcher [--play GAME | --screenshot FILE.bmp]");
        return 2;
    }
    SDL_SetAppMetadata("PS2 Web Recomp", nullptr, "ps2-web-recomp-launcher");
    if (!SDL_Init(SDL_INIT_VIDEO)) { return fail("Could not start SDL"); }
    g_wake_event = SDL_RegisterEvents(1);
    SDL_Window* window = SDL_CreateWindow("PS2 Web Recomp", static_cast<int>(k_width), static_cast<int>(k_height),
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN);
    if (!window) { return fail("Could not create the window"); }
    SDL_Renderer* renderer = SDL_CreateRenderer(window, nullptr);
    if (!renderer) { return fail("Could not create a renderer"); }
    SDL_SetRenderVSync(renderer, 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    // The launcher opens and closes gamepads itself.
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual);
    ImGui_ImplSDLRenderer3_Init(renderer);

    int result = 1;
    try
    {
        result = run(window, renderer, screenshot, updated, game);
    }
    catch (const std::exception& ex)
    {
        SDL_SetError("%s", ex.what());
        result = fail("The launcher has to close");
    }
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return result;
}
