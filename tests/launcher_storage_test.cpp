#undef NDEBUG
#include "../host/card_files.hpp"
#include "../host/desktop_shortcut.hpp"
#include "../host/disk_space.hpp"
#include "../host/game_cover.hpp"
#include "../host/game_backup.hpp"
#include "../host/game_move.hpp"
#include "../host/game_title.hpp"
#include "../host/library_view.hpp"
#include "../host/new_games.hpp"
#include "../host/quick_saves.hpp"
#include "../host/play_time.hpp"
#include "../host/screenshots.hpp"

#include <cassert>
#include <chrono>
#include <fstream>
#include <iostream>
#include <iterator>

namespace fs = std::filesystem;

namespace
{
void write(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

std::string read(const fs::path& path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}

fs::path fresh(const fs::path& parent)
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto path = parent / ("ps2-storage-" + std::to_string(stamp));
    fs::create_directories(path);
    return fs::canonical(path);
}

void add_game(const fs::path& root, const std::string& id)
{
    write(root / "games" / id / "boot.txt", "boot");
    write(root / "games" / id / (id + ".ps2"), "card");
    write(root / "games" / id / "vu1" / "a.bin", "program");
    write(root / "generated" / id / "table.cpp", "code");
}

void titles(const fs::path& root)
{
    const auto folder = root / "titled";
    fs::create_directories(folder);
    assert(game_title::read(folder).empty() && game_title::write(folder, ""));
    assert(game_title::write(folder, "Super Dragon Ball Z") && game_title::read(folder) == "Super Dragon Ball Z");
    write(game_title::file(folder), "\xef\xbb\xbf  Ico\t2 \r\nmore");
    assert(game_title::read(folder) == "Ico 2");
    assert(game_title::write(folder, "") && !fs::exists(game_title::file(folder)));
    // Two bytes each, cut before the letter that does not fit
    std::string letters = "a";
    for (int i = 0; i < 80; ++i) { letters += "\xc3\xa9"; }
    assert(game_title::clean(letters) == letters.substr(0, 99) && game_title::clean(" \n ").empty());
}

void library()
{
    using namespace library_view;
    std::vector<library_view::s_game> games{{"SDBZ_US", "Super Dragon Ball Z", 50, 300}, {"mgs2", "mgs2", 900, 200}, {"ico", "Ico", 0, 0}, {"abc", "abc", 0, 0}};
    const auto order = [&games](e_order by)
    {
        library_view::sort(games, by);
        std::string ids;
        for (const auto& game : games) { ids += game.m_id + ' '; }
        return ids;
    };
    assert(order(e_order::name) == "abc ico mgs2 SDBZ_US " && order(e_order::last_played) == "SDBZ_US mgs2 abc ico ");
    assert(order(e_order::play_time) == "mgs2 SDBZ_US abc ico ");
    assert(matches(games[1], "") && matches(games[1], " ball  super ") && matches(games[1], "sdbz") && matches(games[1], "ball us"));
    assert(!matches(games[1], "ball x") && !matches(games[1], "zsdbz"));
    assert(order_from("play-time") == e_order::play_time && order_from("") == e_order::name);
}

void disk_usage(const fs::path& parent)
{
    using disk_space::bytes_text;
    assert(bytes_text(0) == "-" && bytes_text(5) == "< 1 MB" && bytes_text(29u << 20) == "29 MB" && bytes_text(1536u << 20) == "1.5 GB");
    const auto root = parent / "space";
    const std::string kilo(1024, 'x');
    assert(disk_space::leftovers(root).empty());
    write(root / "games" / "kept" / "boot.txt", kilo);
    write(root / "games" / "Other" / "boot.txt", "x");
    for (const char* folder : {"native-kept", "native-kept-llvm", "web-kept", "native-other", "native-gone", "web-gone", "workbench", "sdl-gpu-gone"})
    {
        write(root / "build" / folder / "CMakeCache.txt", kilo);
    }
    // Neither made by ps2ctl nor translated code
    write(root / "build" / "native-notes" / "readme.txt", kilo);
    write(root / "generated" / "mine" / "readme.txt", kilo);
    write(root / "generated" / "kept" / "table.cpp", kilo);
    write(root / "generated" / "gone" / "table.cpp", kilo);
    const std::vector<std::string> gone{"build/native-gone", "build/web-gone", "generated/gone"};
    assert(disk_space::leftovers(root) == gone);
    // The disc is still a file of the user's.
    write(parent / "space-disc.iso", kilo + kilo);
    fs::create_hard_link(parent / "space-disc.iso", root / "games" / "kept" / "disc.iso");
    assert(game_files::shares_data(root / "games" / "kept" / "disc.iso") && !game_files::shares_data(root / "generated" / "kept" / "table.cpp"));
    // Deleting a game leaves the image it was made from, even a write-protected one.
    write(parent / "protected.iso", kilo);
    fs::create_directories(root / "games" / "locked");
    fs::create_hard_link(parent / "protected.iso", root / "games" / "locked" / "disc.iso");
    fs::permissions(parent / "protected.iso", fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write, fs::perm_options::remove);
    game_files::erase(root, "locked");
    assert(!fs::exists(root / "games" / "locked") && read(parent / "protected.iso") == kilo);
    fs::permissions(parent / "protected.iso", fs::perms::owner_write, fs::perm_options::add);
    const std::atomic<bool> go_on = false;
    auto report = disk_space::measure(root, go_on);
    assert(report.m_games.size() == 2 && report.m_games[0].m_id == "kept" && report.m_leftovers == gone);
    assert(report.m_games[0].m_data == 1024 && report.m_games[0].m_code == 1024 && report.m_games[0].m_builds == 3 * 1024);
    assert(report.m_leftover_bytes == 3 * 1024 && report.m_tools == 1024 && report.m_backups == 0);

    disk_space::remove_folders(game_files::build_folders(root, "kept"));
    assert(!fs::exists(root / "build" / "native-kept") && !fs::exists(root / "build" / "web-kept") && fs::exists(root / "generated" / "kept" / "table.cpp"));
    assert(fs::exists(root / "build" / "native-gone") && fs::exists(root / "games" / "kept" / "disc.iso"));
    // While a move is unfinished, its game must not look like one that is gone.
    fs::create_directories(root / "games" / "gone.moving-data");
    assert(disk_space::leftovers(root).empty());
}

void old_quick_saves(const fs::path& root)
{
    const auto game = root / "quick";
    write(game / "quicksave.state", "one");
    write(game / "quicksave.png", "picture one");
    write(game / "quicksave-3.state", "three");
    quick_saves::move_old(game);
    assert(read(game / "quick-saves" / "slot-1.state") == "one" && read(quick_saves::picture(game, 1)) == "picture one");
    assert(read(quick_saves::state(game, 3)) == "three" && !fs::exists(quick_saves::state(game, 2)));
    assert(!fs::exists(game / "quicksave.state") && !fs::exists(game / "quicksave.png") && !fs::exists(game / "quicksave-3.state"));
    // Neither of two saves for a slot gets lost.
    write(game / "quicksave.state", "older");
    quick_saves::move_old(game);
    assert(read(quick_saves::state(game, 1)) == "one" && read(game / "quicksave.state") == "older");
}

std::string card_data(char contents)
{
    std::string data(static_cast<std::size_t>(card_files::k_bytes), contents);
    return data.replace(0, card_files::k_format.size(), card_files::k_format);
}

void memory_cards(const fs::path& root)
{
    using card_files::e_kept;
    const auto folder = root / "cards";
    const auto card = card_files::card(folder, "game");
    constexpr std::time_t day = 24 * 60 * 60, start = 1'700'000'000;
    assert(card_files::keep(folder, "game", start) == e_kept::unchanged && card_files::copies(folder).empty());
    write(card, card_data('a'));
    assert(card_files::keep(folder, "game", start) == e_kept::yes && card_files::keep(folder, "game", start + 60) == e_kept::unchanged);
    // A card that is blank, cut short or no card at all is no reason to forget the good one.
    for (const auto& bad : {std::string(1000, 'x'), card_data('b').substr(0, 5000), std::string(static_cast<std::size_t>(card_files::k_bytes), '\xff')})
    {
        write(card, bad);
        assert(card_files::keep(folder, "game", start + 120) == e_kept::unchanged && !card_files::replace(folder, "game", card).empty());
    }
    write(card, card_data('b'));
    // The clock was set back.
    assert(card_files::keep(folder, "game", start - day) == e_kept::yes);
    auto found = card_files::copies(folder);
    assert(found.size() == 2 && read(found[0].m_path) == card_data('b') && read(found[1].m_path) == card_data('a'));

    // Going back keeps what was there.
    write(card, card_data('c'));
    const auto first = found[1].m_path;
    assert(card_files::replace(folder, "game", first).empty() && read(card) == card_data('a'));
    found = card_files::copies(folder);
    assert(found.size() == 3 && read(found[0].m_path) == card_data('c') && fs::exists(first));
    assert(card_files::keep(folder, "game", start + 2 * day) == e_kept::unchanged);
    assert(!card_files::replace(folder, "game", folder / "missing.ps2").empty() && read(card) == card_data('a'));
    assert(!fs::exists(folder / "game.ps2.new") && !fs::exists(folder / "game.ps2.tmp"));

    // The latest five, and then the last one of each day
    std::vector<card_files::s_copy> many;
    for (int date = 28; date > 8; --date)
    {
        for (const char* time : {"_20-00-00", "_10-00-00"}) { many.push_back({{}, "2026-11-" + std::string(date < 10 ? "0" : "") + std::to_string(date) + time}); }
    }
    const auto old = card_files::surplus(many);
    assert(many.size() - old.size() == card_files::k_most);
    const auto gone = [&old](const std::string& stamp) { return std::any_of(old.begin(), old.end(), [&](const auto& copy) { return copy.m_stamp == stamp; }); };
    assert(!gone("2026-11-27_10-00-00") && !gone("2026-11-26_20-00-00") && gone("2026-11-26_10-00-00") && !gone("2026-11-25_20-00-00") && gone("2026-11-10_20-00-00"));
    assert(card_files::stamp_text("2026-01-08_09-05-00") == "8 Jan 2026, 09:05");
    assert(!card_files::is_stamp("2026-01-08") && !card_files::is_stamp("card-backup-from-me"));
}

void move_out_and_back(const fs::path& root, const fs::path& elsewhere)
{
    add_game(root, "first");
    const auto link = root / "games" / "first";
#ifndef _WIN32
    // Imported discs are links. The image itself must stay where it is.
    write(root / "image.iso", "disc");
    fs::create_symlink(root / "image.iso", link / "disc.iso");
#endif
    assert(game_storage::relocate(link, elsewhere).empty());
    assert(game_files::is_link(link) && fs::equivalent(link, elsewhere / "first"));
    assert(read(link / "vu1" / "a.bin") == "program" && read(link / "first.ps2") == "card");
    assert(game_files::data_directory(root, "first") == elsewhere / "first");
    assert(std::distance(fs::directory_iterator(root / "games"), {}) == 1);

    // Another game of that name is in the way.
    add_game(root, "second");
    write(elsewhere / "second" / "mine.txt", "mine");
    assert(!game_storage::relocate(root / "games" / "second", elsewhere).empty());
    assert(!game_files::is_link(root / "games" / "second") && read(elsewhere / "second" / "mine.txt") == "mine");

    // Renaming follows the game to its place and brings card and code along.
    assert(game_storage::rename_game(root, "first", "renamed").empty());
    assert(!game_storage::present(link) && !fs::exists(elsewhere / "first"));
    assert(fs::equivalent(root / "games" / "renamed", elsewhere / "renamed"));
    assert(read(root / "games" / "renamed" / "renamed.ps2") == "card");
    assert(read(root / "generated" / "renamed" / "table.cpp") == "code" && !fs::exists(root / "generated" / "first"));
    assert(!game_storage::rename_game(root, "renamed", "second").empty());
    assert(read(root / "games" / "renamed" / "boot.txt") == "boot");

    const auto home = root / "games" / "renamed";
    assert(game_storage::relocate(home, root / "games").empty());
    assert(!game_files::is_link(home) && read(home / "vu1" / "a.bin") == "program" && !fs::exists(elsewhere / "renamed"));
#ifndef _WIN32
    assert(fs::is_symlink(home / "disc.iso") && read(home / "disc.iso") == "disc" && read(root / "image.iso") == "disc");
#endif
}
}

// Several discs, dropped as files or as a folder
static void check_new_games(const fs::path& parent)
{
    const auto root = parent / "new-root", discs = parent / "discs";
    fs::create_directories(root / "games" / "Known_game");
    fs::create_directories(root / "games" / "renamed");
    fs::create_directories(root / "games" / "Half_done");
    fs::create_directories(discs / "inner");
    for (const auto* game : {"Known_game", "renamed"}) { write(root / "games" / game / "boot.txt", "x"); }
    write(root / "games" / "renamed" / "disc-source.txt", path_text(discs / "Old name.iso") + "\t1\t2\n");
    for (const auto* name : {"Known game.iso", "Old name.iso", "Half done.iso", "two.bin", "two (Track 2).bin", "other.BIN", "notes.txt", "a-20260131-235959.zip", "\xe3\x82\xb2.iso", "Half-done.chd"}) { write(discs / text_path(name), "x"); }
    write(discs / "two.cue", "FILE \"two.bin\" BINARY\n  TRACK 01 MODE2/2352\nFILE \"two (Track 2).bin\" BINARY\n");
    write(discs / "inner" / "deeper.iso", "x");
    const auto found = new_games::discs({discs});
    assert(found.size() == 7);
    // A track that was dropped before its sheet, and a file named twice as a folder and by itself
    assert(new_games::discs({discs / "two.bin", discs / "two.cue"}) == std::vector<fs::path>{discs / "two.cue"});
    assert(new_games::discs({discs / "notes.txt", discs / "a-20260131-235959.zip"}).empty());
    const auto games = new_games::plan(root, found);
    std::vector<std::string> ids;
    for (const auto& game : games.m_new) { ids.push_back(game.m_id); }
    std::sort(ids.begin(), ids.end());
    assert((ids == std::vector<std::string>{"Game", "Half_done", "Half_done_2", "other", "two"}));
    assert((games.m_known == std::vector<std::string>{"Known_game", "renamed"}));
}

int main()
{
    const auto base = fresh(fs::temp_directory_path());
    const auto root = base / "root";
    const auto elsewhere = base / "elsewhere";
    fs::create_directories(elsewhere);
    memory_cards(root);
    titles(root);
    library();
    check_new_games(base);
    old_quick_saves(root);
    disk_usage(root);
    move_out_and_back(root, elsewhere);

    // Neither inside the library nor inside the game itself.
    const auto game = root / "games" / "second";
    assert(!game_storage::relocate(game, root / "games").empty());
    assert(!game_storage::relocate(game, game / "vu1").empty());
    assert(read(game / "boot.txt") == "boot");
    assert(std::distance(fs::directory_iterator(root / "games"), {}) == 2);

    // Only the spelling changes, whether or not the file system cares.
    assert(game_storage::rename_game(root, "second", "SECOND").empty());
    assert(read(root / "games" / "SECOND" / "SECOND.ps2") == "card");
    assert(read(root / "generated" / "SECOND" / "table.cpp") == "code");

    // A stale runner of an earlier game must not start for the renamed one.
#ifdef _WIN32
    const auto runner = root / "build" / "native-third-llvm" / "ps2run.exe";
#else
    const auto runner = root / "build" / "native-third" / "ps2run";
#endif
    write(runner, "stale");
    assert(game_storage::rename_game(root, "SECOND", "third").empty());
    assert(!fs::exists(runner));

#ifdef __linux__
    // On another file system the files are copied.
    std::error_code ec;
    if (fs::is_directory("/dev/shm", ec))
    {
        const auto other = fresh("/dev/shm");
        std::error_code rename_error;
        write(base / "probe", "");
        fs::rename(base / "probe", other / "probe", rename_error);
        if (rename_error == std::errc::cross_device_link) { move_out_and_back(base / "root2", other); }
        else { std::cout << "/dev/shm is on the same file system, copying not tested\n"; }
        fs::remove_all(other);
    }
#endif

    // Only what a cancelled command left behind goes.
    for (const char* folder : {"games/a/.patch-work", "games/a/.disc-archive-12", "backups/a-20260131-235959.zip.partial",
                               "backups/a-20260131-235959-1.zip.partial", "backups/a-b-20260131-235959.zip.partial"})
    {
        fs::create_directories(base / folder);
        write(base / folder / "file", "x");
    }
    write(base / "games/a/disc.iso.partial", "x");
    write(base / "games/a" / fs::path(u8"\u65e5\u672c.txt"), "x");
    write(base / "games/a/disc.iso", "x");
    write(base / "backups/a-20260131-235959.zip", "x");
    assert(game_files::remove_unfinished(base, "a"));
    assert(std::distance(fs::directory_iterator(base / "games/a"), {}) == 2 && fs::exists(base / "games/a/disc.iso"));
    assert(std::distance(fs::directory_iterator(base / "backups"), {}) == 2 && fs::exists(base / "backups/a-20260131-235959.zip"));
    assert(fs::exists(base / "backups/a-b-20260131-235959.zip.partial/file"));
    assert(game_files::remove_unfinished(base, "missing"));

    // Backups tell their game and time, also when the ID looks like part of the time.
    const auto named = [](const char* name) { return game_backup::named(name); };
    assert(named("a-b-20260131-235959.zip").m_id == "a-b" && named("a-20260131-235959-12.zip").m_stamp == "2026-01-31_23-59-59");
    assert(named("a-20260131-235959-20270101-000000.zip").m_id == "a-20260131-235959");
    for (const char* other : {"a.zip", "-20260131-235959.zip", "a-20260131-235959.zip.partial", "a-20260131-235959-.zip", "a-20260131-235959x.zip"})
    {
        assert(named(other).m_id.empty());
    }
    write(base / "backups/a-20270131-235959.zip", "xy");
    const auto backups = game_backup::list(base);
    assert(backups.size() == 2 && backups[0].m_stamp.starts_with("2027") && backups[0].m_bytes == 2 && backups[1].m_id == "a");

    // Screenshots, newest first
    for (const char* name : {"2026-01-31_10-20-30.png", "2026-01-31_10-20-30_2.png", "2025-12-31_10-20-30.bmp", "notes.txt"})
    {
        write(base / "games/a/screenshots" / name, "x");
    }
    const auto shots = screenshots::list(base / "games/a");
    assert(shots.size() == 3 && shots[0].m_path.filename() == "2026-01-31_10-20-30_2.png" && shots[1].m_text == "31 Jan 2026, 10:20:30");
    assert(screenshots::list(base / "games/b").empty());

    // Screenshots stand in for a cover, then the saves with the newest first.
    const auto covered = base / "games/covered";
    assert(game_cover::chosen(covered).empty() && game_cover::stand_ins(covered).empty());
    for (const int slot : {quick_saves::k_continue, 2, 4})
    {
        fs::create_directories(quick_saves::folder_of(covered));
        write(quick_saves::picture(covered, slot), "picture");
        fs::last_write_time(quick_saves::picture(covered, slot), fs::file_time_type::clock::now() - std::chrono::hours(slot == 2 ? 1 : 5 + slot));
    }
    assert(game_cover::stand_ins(covered).size() == 3 && game_cover::stand_ins(covered)[0] == quick_saves::picture(covered, 2));
    assert(game_cover::stand_ins(covered)[1] == quick_saves::picture(covered, quick_saves::k_continue));
    fs::create_directories(screenshots::folder_of(covered));
    for (const char* name : {"2026-01-01_10-00-00.png", "2026-01-02_10-00-00.png", "2026-01-03_10-00-00.png", "2026-01-04_10-00-00.png"}) { write(screenshots::folder_of(covered) / name, "x"); }
    assert(game_cover::stand_ins(covered).size() == 6 && game_cover::stand_ins(covered)[0].filename() == "2026-01-04_10-00-00.png");
    write(covered / "cover.jpg", "x");
    assert(game_cover::chosen(covered).size() == 1);

    // Shortcuts replace their own kind and nothing else.
    desktop_shortcut::s_shortcut shortcut{base / "50% off" / "ps2launcher", base, "a", "What: a game?", {}};
    assert(desktop_shortcut::file_name("What: a game?") == "What- a game-" && desktop_shortcut::file_name("End.. ") == "End");
    if (desktop_shortcut::k_available)
    {
        const auto desktop = base / "desktop";
        fs::create_directories(desktop);
        const auto first = desktop_shortcut::place(desktop, shortcut);
        assert(first.stem() == "What- a game-");
        assert(desktop_shortcut::write(first, shortcut));
        assert(fs::file_size(first) > 50 && desktop_shortcut::starts_game(first, shortcut));
        assert(desktop_shortcut::place(desktop, shortcut) == first);
        shortcut.m_game = "b";
        assert(desktop_shortcut::place(desktop, shortcut).stem() == "What- a game- (b)");
        write(first, "something else");
        shortcut.m_game = "a";
        assert(desktop_shortcut::place(desktop, shortcut).stem() == "What- a game- (a)");
    }
    // Windows has no quotation marks in paths.
    shortcut.m_program = base / "50% \"off\"" / "ps2launcher";
    const auto entry = desktop_shortcut::entry_text(shortcut);
    assert(entry.find("Name=What: a game?\n") != std::string::npos && entry.find("50%% \\\\\"off\\\\\"") != std::string::npos);
    assert(entry.find("\" --play a\n") != std::string::npos);
    const auto icon = desktop_shortcut::icon_text(std::string(300, 'x'));
    assert(icon.size() == 322 && icon[14] == 44 && icon[15] == 1 && icon[18] == 22);

    // Play time adds up, and a damaged file starts over.
    const auto played = [&] { return play_time::read(base); };
    assert(played().m_seconds == 0 && played().m_last == 0);
    play_time::add(base, 90, 1000);
    play_time::add(base, 30, 2000);
    assert(played().m_seconds == 120 && played().m_last == 2000);
    assert(read(play_time::file(base)) == "120 2000\n" && !fs::exists(base / "play-time.txt.tmp"));
    write(play_time::file(base), "120");
    assert(played().m_seconds == 0 && played().m_last == 0);
    fs::remove_all(base);
}
