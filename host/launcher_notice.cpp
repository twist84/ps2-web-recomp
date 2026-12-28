#include "launcher_notice.hpp"

#include <SDL3/SDL.h>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <iterator>
#endif

namespace
{
#ifdef _WIN32
constexpr UINT k_notice_message = WM_APP + 1;

template <std::size_t t_size>
void copy(wchar_t (&to)[t_size], const std::string& text)
{
    // Text that is cut short still ends in a zero, which the structure starts out with.
    wchar_t wide[t_size * 2]{};
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(std::min(text.size(), t_size - 1)), wide, static_cast<int>(std::size(wide)) - 1);
    std::copy_n(wide, t_size - 1, to);
}

NOTIFYICONDATAW icon(SDL_Window* window)
{
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    data.uID = 1;
    return data;
}

// A click on the notice, or on its icon, brings the window to the front.
bool SDLCALL clicked(void* userdata, MSG* message)
{
    if (message->message != k_notice_message) { return true; }
    if (message->lParam == NIN_BALLOONUSERCLICK || message->lParam == WM_LBUTTONUP)
    {
        auto* window = static_cast<SDL_Window*>(userdata);
        if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) { SDL_RestoreWindow(window); }
        SDL_RaiseWindow(window);
    }
    return false;
}
#else
void run(const char* const* arguments)
{
    const auto options = SDL_CreateProperties();
    SDL_SetPointerProperty(options, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, const_cast<char**>(arguments));
    // Nobody waits for it, and a desktop without it still has the marked window.
    SDL_SetBooleanProperty(options, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
    SDL_DestroyProcess(SDL_CreateProcessWithProperties(options));
    SDL_DestroyProperties(options);
}
#endif
}

void c_launcher_notice::show(SDL_Window* window, const std::string& title, const std::string& text, bool failed)
{
    clear();
    m_window = window;
    SDL_FlashWindow(window, SDL_FLASH_UNTIL_FOCUSED);
#ifdef _WIN32
    SDL_SetWindowsMessageHook(clicked, window);
    auto data = icon(window);
    data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_INFO;
    data.uCallbackMessage = k_notice_message;
    data.hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512));
    copy(data.szTip, "PS2 Web Recomp");
    copy(data.szInfoTitle, title);
    copy(data.szInfo, text);
    data.dwInfoFlags = failed ? NIIF_WARNING : NIIF_INFO;
    Shell_NotifyIconW(NIM_ADD, &data);
#elif defined(__APPLE__)
    static_cast<void>(failed);
    const char* arguments[] = {"osascript", "-e", "on run argv", "-e", "display notification (item 2 of argv) with title (item 1 of argv)",
                               "-e", "end run", title.c_str(), text.c_str(), nullptr};
    run(arguments);
#else
    const char* arguments[] = {"notify-send", "--app-name=PS2 Web Recomp", failed ? "--icon=dialog-warning" : "--icon=dialog-information",
                               "--", title.c_str(), text.c_str(), nullptr};
    run(arguments);
#endif
}

void c_launcher_notice::clear()
{
    if (!m_window) { return; }
#ifdef _WIN32
    auto data = icon(m_window);
    Shell_NotifyIconW(NIM_DELETE, &data);
#endif
    m_window = nullptr;
}
