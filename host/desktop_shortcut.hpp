#pragma once

#include "path_text.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#endif

// A file on the desktop that starts one game
namespace desktop_shortcut
{
namespace fs = std::filesystem;

// macOS has no small file for this that also takes arguments.
#ifdef __APPLE__
inline constexpr bool k_available = false;
#else
inline constexpr bool k_available = true;
#endif

struct s_shortcut
{
    fs::path m_program;
    fs::path m_folder;
    std::string m_game;
    std::string m_title;
    // Can be empty.
    fs::path m_icon;

    std::string arguments() const { return "--play " + m_game; }
};

// A title as a file name that every system takes
inline std::string file_name(std::string title)
{
    for (char& c : title)
    {
        if (static_cast<unsigned char>(c) < 0x20 || std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos) { c = '-'; }
    }
    while (!title.empty() && (title.back() == '.' || title.back() == ' ')) { title.pop_back(); }
    return title;
}

// The text of a .desktop file, for Linux
inline std::string entry_text(const s_shortcut& shortcut)
{
    const auto value = [](const std::string& text)
    {
        std::string result;
        for (const char c : text)
        {
            if (c == '\\') { result += "\\\\"; }
            else if (static_cast<unsigned char>(c) >= 0x20) { result += c; }
        }
        return result;
    };
    std::string program;
    for (const char c : path_text(shortcut.m_program))
    {
        if (std::string_view("\"`$\\").find(c) != std::string_view::npos) { program += '\\'; }
        // A single one stands for a file to open.
        if (c == '%') { program += '%'; }
        program += c;
    }
    return "[Desktop Entry]\nType=Application\nName=" + value(shortcut.m_title) + "\nExec=" + value('"' + program + "\" " + shortcut.arguments()) +
        "\nPath=" + value(path_text(shortcut.m_folder)) + "\nIcon=" + (shortcut.m_icon.empty() ? "applications-games" : value(path_text(shortcut.m_icon))) +
        "\nTerminal=false\nCategories=Game;\n";
}

// An icon file with one picture of 256 by 256 pixels in it, as the bytes of a PNG
inline std::string icon_text(const std::string& png)
{
    std::string icon{0, 0, 1, 0, 1, 0, 0, 0, 0, 0, 1, 0, 32, 0};
    for (const auto number : {static_cast<std::uint32_t>(png.size()), std::uint32_t{22}})
    {
        for (int shift = 0; shift < 32; shift += 8) { icon += static_cast<char>(number >> shift & 0xFFu); }
    }
    return icon + png;
}

#ifdef _WIN32
template <typename T>
struct s_object
{
    T* m_pointer = nullptr;
    ~s_object() { if (m_pointer) { m_pointer->Release(); } }
};

struct s_com
{
    HRESULT m_result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ~s_com() { if (SUCCEEDED(m_result)) { CoUninitialize(); } }
};

struct s_link
{
    s_com m_com;
    s_object<IShellLinkW> m_link;
    s_object<IPersistFile> m_file;

    bool open()
    {
        return SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, reinterpret_cast<void**>(&m_link.m_pointer))) &&
            SUCCEEDED(m_link.m_pointer->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&m_file.m_pointer)));
    }
};
#endif

// Whether the file starts this very game, so that it can be replaced
inline bool starts_game(const fs::path& path, const s_shortcut& shortcut)
{
#ifdef _WIN32
    s_link link;
    wchar_t found[1024]{};
    return link.open() && SUCCEEDED(link.m_file.m_pointer->Load(path.c_str(), STGM_READ)) &&
        SUCCEEDED(link.m_link.m_pointer->GetArguments(found, static_cast<int>(std::size(found)))) && text_path(shortcut.arguments()).wstring() == found;
#else
    std::ifstream input(path, std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(input), {}};
    return text.find("\" " + shortcut.arguments() + "\n") != std::string::npos;
#endif
}

// Where the shortcut goes. Nothing else with the game's name is replaced.
inline fs::path place(const fs::path& desktop, const s_shortcut& shortcut)
{
#ifdef _WIN32
    const std::string extension = ".lnk";
#else
    const std::string extension = ".desktop";
#endif
    const auto title = file_name(shortcut.m_title);
    std::error_code ec;
    for (const auto& name : {title, title + " (" + shortcut.m_game + ")"})
    {
        const auto path = desktop / text_path(name + extension);
        if (!title.empty() && (!fs::exists(path, ec) || starts_game(path, shortcut))) { return path; }
    }
    return desktop / text_path("PS2 " + shortcut.m_game + extension);
}

inline bool write(const fs::path& path, const s_shortcut& shortcut)
{
#ifdef _WIN32
    s_link link;
    if (!link.open()) { return false; }
    auto* target = link.m_link.m_pointer;
    return SUCCEEDED(target->SetPath(shortcut.m_program.c_str())) &&
        SUCCEEDED(target->SetArguments(text_path(shortcut.arguments()).c_str())) &&
        SUCCEEDED(target->SetWorkingDirectory(shortcut.m_folder.c_str())) &&
        (shortcut.m_icon.empty() || SUCCEEDED(target->SetIconLocation(shortcut.m_icon.c_str(), 0))) &&
        SUCCEEDED(link.m_file.m_pointer->Save(path.c_str(), TRUE));
#else
    std::ofstream output(path, std::ios::binary);
    output << entry_text(shortcut);
    output.close();
    std::error_code ec;
    // Desktops only start what may be executed.
    fs::permissions(path, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::add, ec);
    return output.good() && !ec;
#endif
}
}
