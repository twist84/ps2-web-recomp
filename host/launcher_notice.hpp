#pragma once

#include <string>

struct SDL_Window;

// Tells the user, who is looking at another window, that something is done.
class c_launcher_notice
{
public:
    c_launcher_notice() = default;
    c_launcher_notice(const c_launcher_notice&) = delete;
    c_launcher_notice& operator=(const c_launcher_notice&) = delete;
    ~c_launcher_notice() { clear(); }

    void show(SDL_Window* window, const std::string& title, const std::string& text, bool failed);
    // Takes the notice back once the user has seen the window.
    void clear();

private:
    SDL_Window* m_window = nullptr;
};
