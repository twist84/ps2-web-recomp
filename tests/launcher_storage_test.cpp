#undef NDEBUG
#include "../host/game_move.hpp"
#include "../host/play_time.hpp"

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

int main()
{
    const auto base = fresh(fs::temp_directory_path());
    const auto root = base / "root";
    const auto elsewhere = base / "elsewhere";
    fs::create_directories(elsewhere);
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
