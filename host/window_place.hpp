#pragma once

#include <SDL3/SDL.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

// Where a game's window was when it closed
namespace window_place
{

struct s_place
{
    // The picture without the frame around it, while the window was neither maximized nor fullscreen. No width means unknown.
    SDL_Rect m_window{};
    bool m_maximized = false;
    bool m_fullscreen = false;
    // Width by height in percent. A window made for another shape only keeps its position.
    int m_aspect = 0;
    // The counter in its corner is on.
    bool m_fps = false;
};

inline std::filesystem::path file_of(const std::filesystem::path& game) { return game / "window.txt"; }

inline s_place read(const std::filesystem::path& game)
{
    s_place place;
    std::ifstream input(file_of(game));
    for (std::string line; std::getline(input, line);)
    {
        std::istringstream words(line);
        std::string name;
        int a = 0, b = 0;
        words >> name;
        if (name == "maximized") { place.m_maximized = true; }
        if (name == "fullscreen") { place.m_fullscreen = true; }
        if (name == "fps") { place.m_fps = true; }
        if (!(words >> a)) { continue; }
        if (name == "aspect") { place.m_aspect = a; }
        if (!(words >> b)) { continue; }
        if (name == "position") { place.m_window.x = a; place.m_window.y = b; }
        if (name == "size" && a > 0 && b > 0) { place.m_window.w = a; place.m_window.h = b; }
    }
    return place;
}

inline void write(const std::filesystem::path& game, const s_place& place)
{
    std::ofstream output(file_of(game));
    if (place.m_window.w > 0)
    {
        output << "position " << place.m_window.x << ' ' << place.m_window.y << "\nsize " << place.m_window.w << ' ' << place.m_window.h << '\n';
    }
    output << "aspect " << place.m_aspect << '\n' << (place.m_maximized ? "maximized\n" : "") << (place.m_fullscreen ? "fullscreen\n" : "") << (place.m_fps ? "fps\n" : "");
}

// Moves a window that could not be reached on these screens, the main one first, to the middle of it.
inline SDL_Rect fit(SDL_Rect window, const std::vector<SDL_Rect>& screens)
{
    if (screens.empty()) { return window; }
    // Enough of the top edge to take hold of the title bar
    constexpr int wide = 100, high = 40;
    int left = screens[0].x, top = screens[0].y, right = left, bottom = top;
    bool reachable = false;
    for (const auto& screen : screens)
    {
        left = std::min(left, screen.x);
        top = std::min(top, screen.y);
        right = std::max(right, screen.x + screen.w);
        bottom = std::max(bottom, screen.y + screen.h);
        const auto seen = std::min(window.x + window.w, screen.x + screen.w) - std::max(window.x, screen.x);
        reachable = reachable || (seen >= wide && window.y >= screen.y && window.y <= screen.y + screen.h - high);
    }
    // A window may span screens, but not be larger than all of them.
    if (reachable && window.w <= right - left && window.h <= bottom - top) { return window; }
    const auto& main = screens[0];
    window.w = std::min(window.w, main.w);
    window.h = std::min(window.h, main.h - high);
    window.x = main.x + (main.w - window.w) / 2;
    window.y = main.y + (main.h - window.h) / 2;
    return window;
}

}
