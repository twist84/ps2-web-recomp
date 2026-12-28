#include "player.hpp"

#include "card_files.hpp"
#include "game_title.hpp"
#include "path_text.hpp"
#include "quick_saves.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string_view>

namespace fs = std::filesystem;

namespace player
{

namespace
{

constexpr std::string_view k_mark = "PS2QUICK";
constexpr std::size_t k_tail = k_mark.size() + sizeof(std::uint64_t);
constexpr int k_line = 10;

// The last bytes of a finished quick save. The state reader ignores them.
std::array<char, k_tail> save_tail(const s_game& game)
{
    std::array<char, k_tail> tail{};
    std::copy(k_mark.begin(), k_mark.end(), tail.begin());
    for (std::size_t i = 0; i < sizeof game.m_build; ++i)
    {
        tail[k_mark.size() + i] = static_cast<char>((game.m_build >> (8 * i)) & 0xFFu);
    }
    return tail;
}

#if SDL_VERSION_ATLEAST(3, 4, 0)
constexpr bool k_png = true;
constexpr auto k_write_picture = SDL_SavePNG;
#else
constexpr bool k_png = false;
constexpr auto k_write_picture = SDL_SaveBMP;
#endif

// The game's pixels are not square. Stretches the short side so that no detail
// is lost, and then makes the picture as small as asked.
bool write_picture(const fs::path& path, std::vector<std::uint32_t>& pixels, std::uint32_t width, std::uint32_t height,
                   float aspect, float widest)
{
    const auto w = static_cast<float>(width), h = static_cast<float>(height);
    const float full_w = std::max(w, h * aspect), full_h = std::max(h, w / aspect);
    const float scale = std::min(1.0f, widest / full_w);
    SDL_Surface* source = SDL_CreateSurfaceFrom(static_cast<int>(width), static_cast<int>(height), SDL_PIXELFORMAT_XBGR8888,
                                                pixels.data(), static_cast<int>(width * 4));
    SDL_Surface* scaled = source ? SDL_ScaleSurface(source, static_cast<int>(std::lround(full_w * scale)),
                                                    static_cast<int>(std::lround(full_h * scale)), SDL_SCALEMODE_LINEAR) : nullptr;
    const bool saved = scaled && k_write_picture(scaled, path_text(path).c_str());
    if (!saved) { std::fprintf(stderr, "[window] picture: %s\n", SDL_GetError()); }
    SDL_DestroySurface(scaled);
    SDL_DestroySurface(source);
    return saved;
}

fs::path unfinished_picture(const s_game& game) { return quick_saves::folder_of(game.m_folder) / "picture.tmp"; }

fs::path volume_path(const s_game& game) { return game.m_folder / "volume.txt"; }

}

s_game find_game(const std::string& disc, const std::string& executable, const std::vector<ps2::Patch>& patches)
{
    s_game game;
    if (disc.empty()) { return game; }
    std::error_code ec;
    const fs::path path = fs::absolute(disc, ec);
    if (ec) { return game; }
    const fs::path folder = path.parent_path();
    if (path.filename() != "disc.iso" && !fs::exists(folder / "entries.txt", ec)) { return game; }
    game.m_folder = folder;
    quick_saves::move_old(folder);
    game.m_name = game_title::read(folder);
    if (game.m_name.empty()) { game.m_name = path_text(folder.filename()); }
    game.m_build = fingerprint(executable, patches);
    return game;
}

std::uint64_t fingerprint(const std::string& executable, const std::vector<ps2::Patch>& patches)
{
    // FNV-1a
    std::uint64_t hash = 0xCBF29CE484222325u;
    const auto add = [&hash](std::uint8_t byte) { hash = (hash ^ byte) * 0x100000001B3u; };
    const auto add_value = [&add](std::uint64_t value)
    {
        for (int i = 0; i < 64; i += 8) { add(static_cast<std::uint8_t>(value >> i)); }
    };
    std::ifstream input(executable, std::ios::binary);
    for (std::istreambuf_iterator<char> it(input), end; it != end; ++it) { add(static_cast<std::uint8_t>(*it)); }
    for (const auto& patch : patches)
    {
        add(patch.place);
        add(patch.bytes);
        add_value(patch.address);
        add_value(patch.value);
    }
    return hash;
}

fs::path quick_save(const s_game& game, int slot) { return quick_saves::state(game.m_folder, slot); }

fs::path unfinished_save(const s_game& game)
{
    const auto folder = quick_saves::folder_of(game.m_folder);
    std::error_code ec;
    fs::create_directories(folder, ec);
    return folder / "state.tmp";
}

bool write_unfinished(const s_game& game, const std::vector<std::uint8_t>& state)
{
    std::ofstream output(unfinished_save(game), std::ios::binary);
    output.write(reinterpret_cast<const char*>(state.data()), static_cast<std::streamsize>(state.size()));
    output.close();
    return output.good();
}

void write_save_picture(const s_game& game, std::vector<std::uint32_t>& pixels, std::uint32_t width, std::uint32_t height, float aspect)
{
    constexpr float widest = 480;
    if (write_picture(unfinished_picture(game), pixels, width, height, aspect, widest)) { return; }
    std::error_code ec;
    fs::remove(unfinished_picture(game), ec);
}

bool keep_save(const s_game& game, int slot)
{
    const auto path = unfinished_save(game);
    std::ofstream output(path, std::ios::binary | std::ios::app);
    const auto tail = save_tail(game);
    output.write(tail.data(), static_cast<std::streamsize>(tail.size()));
    output.close();
    std::error_code ec;
    if (output.good()) { fs::rename(path, quick_save(game, slot), ec); }
    const bool kept = output.good() && !ec;
    if (kept)
    {
        // Better no picture than that of the save before.
        fs::rename(unfinished_picture(game), quick_saves::picture(game.m_folder, slot, k_png), ec);
        if (ec) { fs::remove(quick_saves::picture(game.m_folder, slot, k_png), ec); }
    }
    fs::remove(unfinished_picture(game), ec);
    fs::remove(path, ec);
    return kept;
}

bool replace_save(const s_game& game, int slot, bool& replaced)
{
    std::error_code ec;
    replaced = fs::exists(quick_save(game, slot), ec);
    // An empty slot has nothing to go back to, so what could be undone before still can.
    if (!replaced) { return keep_save(game, slot); }
    // Only a finished save takes the place of the old one.
    quick_saves::erase(game.m_folder, quick_saves::k_undo);
    if (!keep_save(game, quick_saves::k_undo))
    {
        replaced = false;
        return false;
    }
    return quick_saves::exchange(game.m_folder, quick_saves::k_undo, slot);
}

void forget_undo(const s_game& game)
{
    if (game.m_folder.empty()) { return; }
    quick_saves::erase(game.m_folder, quick_saves::k_undo);
    std::error_code ec;
    fs::remove(quick_saves::folder_of(game.m_folder) / "state.tmp", ec);
    fs::remove(unfinished_picture(game), ec);
}

std::string slot_text(const s_game& game, int slot)
{
    const auto text = "Slot " + std::to_string(slot) + ": ";
    SDL_PathInfo info{};
    if (!SDL_GetPathInfo(path_text(quick_save(game, slot)).c_str(), &info)) { return text + "empty"; }
    return text + card_files::stamp_text(card_files::stamp_of(static_cast<std::time_t>(SDL_NS_TO_SECONDS(info.modify_time))));
}

std::string save_problem(const s_game& game, int slot)
{
    std::ifstream input(quick_save(game, slot), std::ios::binary);
    if (!input) { return slot == quick_saves::k_continue ? "Nothing to continue yet" : "Slot " + std::to_string(slot) + " is empty"; }
    const auto expected = save_tail(game);
    std::array<char, k_tail> tail{};
    input.seekg(-static_cast<std::streamoff>(tail.size()), std::ios::end);
    input.read(tail.data(), static_cast<std::streamsize>(tail.size()));
    if (!input || !std::equal(k_mark.begin(), k_mark.end(), tail.begin())) { return "The quick save is not usable"; }
    return tail == expected ? "" : slot == quick_saves::k_continue ? "Started over, because the patches changed" : "Quick save has different patches";
}

int read_volume(const s_game& game)
{
    int volume = 100;
    if (game.m_folder.empty()) { return volume; }
    std::ifstream input(volume_path(game));
    if (!(input >> volume)) { return 100; }
    return std::clamp(volume, 0, 100);
}

void write_volume(const s_game& game, int volume)
{
    if (!game.m_folder.empty()) { std::ofstream(volume_path(game)) << volume << '\n'; }
}

std::string write_screenshot(const s_game& game, std::vector<std::uint32_t>& pixels, std::uint32_t width,
                             std::uint32_t height, float aspect)
{
    const fs::path folder = game.m_folder / "screenshots";
    std::error_code ec;
    fs::create_directories(folder, ec);
    SDL_Time ticks = 0;
    SDL_DateTime now{};
    if (!SDL_GetCurrentTime(&ticks) || !SDL_TimeToDateTime(ticks, &now, true)) { return {}; }
    char stamp[64];
    std::snprintf(stamp, sizeof stamp, "%04d-%02d-%02d_%02d-%02d-%02d", now.year, now.month, now.day, now.hour,
                  now.minute, now.second);
    const std::string extension = k_png ? ".png" : ".bmp";
    std::string name = stamp + extension;
    for (int i = 2; fs::exists(folder / name, ec); ++i) { name = stamp + ("_" + std::to_string(i)) + extension; }

    constexpr float any_width = 100000;
    return write_picture(folder / name, pixels, width, height, aspect, any_width) ? name : "";
}

void draw_lines(SDL_Renderer* renderer, const std::string& text, float x, float y)
{
    for (std::size_t at = 0; at <= text.size();)
    {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        SDL_RenderDebugText(renderer, x, y, text.substr(at, end - at).c_str());
        y += k_line;
        at = end + 1;
    }
}

ps2::Overlay draw_overlay(const std::string& text)
{
    ps2::Overlay overlay;
    if (text.empty()) { return overlay; }
    SDL_Surface* surface = SDL_CreateSurface(ps2::kOverlayWidth, ps2::kOverlayHeight, SDL_PIXELFORMAT_XRGB8888);
    SDL_Renderer* renderer = surface ? SDL_CreateSoftwareRenderer(surface) : nullptr;
    if (!renderer)
    {
        SDL_DestroySurface(surface);
        return overlay;
    }
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);
    SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);
    draw_lines(renderer, text, 0, 0);
    SDL_RenderPresent(renderer);
    const auto* bytes = static_cast<const std::uint8_t*>(surface->pixels);
    for (std::uint32_t y = 0; y < ps2::kOverlayHeight; ++y)
    {
        for (std::uint32_t x = 0; x < ps2::kOverlayWidth; ++x)
        {
            std::uint32_t pixel = 0;
            std::memcpy(&pixel, bytes + y * static_cast<std::uint32_t>(surface->pitch) + x * 4, sizeof pixel);
            if (!(pixel & 0xFFFFFFu)) { continue; }
            overlay.bits[(y * ps2::kOverlayWidth + x) / 32] |= 1u << (x % 32);
            overlay.width = std::max(overlay.width, x + 1);
            overlay.height = std::max(overlay.height, y + 1);
        }
    }
    SDL_DestroyRenderer(renderer);
    SDL_DestroySurface(surface);
    return overlay;
}

}
