#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <objbase.h>
#include <shobjidl.h>

#include "game_move.hpp"
#include "game_files.hpp"
#include "launcher_output.hpp"
#include "patches.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <future>
#include <string>
#include <system_error>
#include <vector>

namespace
{
namespace fs = std::filesystem;
using strings = std::vector<std::wstring>;
const fs::path root = PS2_SOURCE_DIR;
const fs::path preferences = root / "build/workbench";
const fs::path recent = preferences / "last-game.txt";
constexpr COLORREF background = RGB(15, 19, 29), panel = RGB(24, 30, 44), field = RGB(35, 43, 61);
constexpr COLORREF ink = RGB(241, 245, 255), muted = RGB(162, 178, 204), mint = RGB(98, 235, 204);
constexpr int width = 940, height = 624;
enum e_page { library, add_game, settings, graphics, patch_page, rename_page };
enum e_id
{
    home = 100, add, setup, options, games, play, web, rebuild, folder, patches, fullscreen,
    game_name, image_path, image_pick, patch_path, patch_pick, import_section, import_game,
    profile_path, profile_pick, profile_section, profile_apply, profile_play, profile_clear,
    llvm_path, llvm_pick, install, install_web,
    render_scale, texture_scale, sprite_clamp, defaults, save_options, save_play,
    new_name, confirm_name, cancel_name,
    log_view, follow_output, log_open, stop, last, rename_game, move_game, backup_game, delete_game
};

HWND window_handle;
HWND controls[last]{};
HFONT normal, bold, title, small_font, mono;
HBRUSH field_brush;
e_page page = library;
fs::path cli, log_path;
std::wstring selected, status = L"Ready", compiled;
std::wstring active_patch, active_command;
strings queue_next;
HANDLE process_handle = nullptr;
bool moving = false, serving = false, failed = false;
bool following = true;
bool browser_setup = false;
int dpi = 96;
int px(int value) { return MulDiv(value, dpi, 96); }

std::wstring value(int id)
{
    std::wstring text(GetWindowTextLengthW(controls[id]) + 1, L'\0');
    text.resize(GetWindowTextW(controls[id], text.data(), static_cast<int>(text.size())));
    return text;
}

void set(int id, const std::wstring& text)
{
    SetWindowTextW(controls[id], text.c_str());
}

void control(int id, const wchar_t* cls, const wchar_t* text, DWORD style,
             int x, int y, int w, int h, HFONT font)
{
    HWND handle = CreateWindowExW(0, cls, text, WS_CHILD | WS_TABSTOP | style,
        px(x), px(y), px(w), px(h), window_handle, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
        GetModuleHandleW(nullptr), nullptr);
    controls[id] = handle;
    SendMessageW(handle, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
}

void button(int id, const wchar_t* text, int x, int y, int w, int h = 40)
{
    control(id, L"BUTTON", text, BS_OWNERDRAW, x, y, w, h, bold);
}

void edit(int id, int x, int y, int w)
{
    control(id, L"EDIT", L"", ES_AUTOHSCROLL, x, y, w, 30, normal);
    SendMessageW(controls[id], EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(px(8), px(8)));
}

void fill(HDC dc, RECT rect, COLORREF color)
{
    SetDCBrushColor(dc, color);
    FillRect(dc, &rect, reinterpret_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

void label(HDC dc, const std::wstring& text, int x, int y, int w, int h,
           HFONT font, COLORREF color, UINT align = DT_LEFT)
{
    RECT r{px(x), px(y), px(x + w), px(y + h)};
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    SelectObject(dc, font);
    DrawTextW(dc, text.c_str(), -1, &r, align | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
}

void draw_item(const DRAWITEMSTRUCT& item)
{
    const int id = static_cast<int>(item.CtlID);
    const bool list = id == games;
    const bool active = list ? (item.itemState & ODS_SELECTED) != 0 :
        (id == follow_output && following) ||
        ((page <= graphics && id == home + static_cast<int>(page)) || id == save_play || id == profile_play || id == play || id == import_game || id == install);
    const bool disabled = (item.itemState & ODS_DISABLED) != 0;
    HDC dc = item.hDC;
    RECT r = item.rcItem;
    fill(dc, r, disabled ? panel : (item.itemState & ODS_SELECTED) && !list ? muted :
         active ? (list ? RGB(30, 68, 72) : mint) : list ? panel : field);
    if (list && item.itemID == static_cast<UINT>(-1)) return;
    std::wstring text;
    if (list)
    {
        text.resize(1 + static_cast<size_t>(SendMessageW(item.hwndItem, LB_GETTEXTLEN, item.itemID, 0)));
        SendMessageW(item.hwndItem, LB_GETTEXT, item.itemID, reinterpret_cast<LPARAM>(text.data()));
        r.left += px(14);
    }
    else
    {
        text = value(id);
    }
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, disabled ? muted : active ? (list ? mint : background) : ink);
    SelectObject(dc, bold);
    DrawTextW(dc, text.c_str(), -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS |
              (list ? DT_LEFT : DT_CENTER));
    if (item.itemState & ODS_FOCUS)
    {
        DrawFocusRect(dc, &item.rcItem);
    }
}

void paint(HDC dc)
{
    fill(dc, {0, 0, px(width), px(height)}, background);
    label(dc, L"PS2", 26, 14, 68, 46, title, mint);
    label(dc, L"Web Recomp", 103, 17, 220, 42, bold, ink);
    if (page == library)
    {
        label(dc, L"YOUR GAMES", 27, 84, 215, 24, small_font, muted);
        fill(dc, {px(272), px(89), px(914), px(286)}, panel);
        // Draw a perspective grid on the right of the game banner.
        for (int i = 0; i < 20; ++i)
        {
            HPEN pen = CreatePen(PS_SOLID, 1, RGB(36, 65 + i * 3, 88 + i * 3));
            HGDIOBJ old = SelectObject(dc, pen);
            for (int x = 0; x <= 230; ++x)
            {
                const double t = x * 0.027 + i * 0.12;
                const int y = px(166 + i * 4 + static_cast<int>((36 * std::sin(t) + 14 * std::cos(t * 1.6)) * x / 230));
                if (!x) MoveToEx(dc, px(684), y, nullptr);
                else LineTo(dc, px(684 + x), y);
            }
            SelectObject(dc, old);
            DeleteObject(pen);
        }
        label(dc, L"NATIVE   /   WINDOWS", 296, 108, 365, 23, small_font, mint);
        label(dc, selected.empty() ? L"Add your first game" : selected, 295, 140, 380, 56, title, ink);
        label(dc, selected.empty() ? L"Choose Add game to import a disc image." : compiled,
              297, 211, 380, 28, normal, muted);
        label(dc, L"Right-click for game actions", 27, 365, 239, 24, small_font, muted);
    }
    else if (page == rename_page)
    {
        label(dc, L"Rename    /    " + selected, 26, 78, 885, 46, title, ink);
        label(dc, L"New game ID", 27, 149, 160, 30, bold, ink);
        label(dc, L"Renames the game folder, generated code folder and memory card. The next play may rebuild.",
              27, 201, 885, 34, normal, muted);
    }
    else if (page == add_game)
    {
        label(dc, L"Add a game", 26, 78, 460, 46, title, ink);
        label(dc, L"Profile name", 27, 138, 190, 28, bold, muted);
        label(dc, L"Letters, numbers, underscores and hyphens", 530, 138, 390, 28, small_font, muted);
        label(dc, L"Disc image", 27, 192, 190, 28, bold, muted);
        label(dc, L"PNACH (optional)", 27, 246, 190, 28, bold, muted);
        label(dc, L"Section", 27, 300, 180, 30, bold, muted);
    }
    else if (page == graphics)
    {
        label(dc, L"Graphics    /    " + selected, 26, 78, 885, 46, title, ink);
        label(dc, L"Internal resolution", 27, 145, 204, 30, bold, ink);
        label(dc, L"Texture upscaling", 27, 199, 204, 30, bold, ink);
        label(dc, L"Sprite UV clamp", 27, 253, 204, 30, bold, ink);
        label(dc, L"Higher scales use more GPU memory.", 480, 145, 434, 30, normal, muted);
        label(dc, L"Scale2x smooths edges on eligible textures.", 480, 199, 434, 30, normal, muted);
        label(dc, L"Limits texture bleed at sprite edges.", 480, 253, 434, 30, normal, muted);
        label(dc, L"Applies on the next native launch. No rebuild required.", 27, 291, 880, 28, normal, muted);
    }
    else if (page == patch_page)
    {
        label(dc, L"Patches    /    " + selected, 26, 78, 885, 46, title, ink);
        label(dc, L"Active", 27, 137, 160, 28, bold, muted);
        label(dc, active_patch, 212, 137, 680, 28, normal, mint);
        label(dc, L"PNACH file", 27, 183, 160, 30, bold, muted);
        label(dc, L"Section", 27, 235, 160, 30, bold, muted);
        label(dc, L"Apply rebuilds the native game from the original executable. Start a fresh session after changing modes.",
              27, 281, 890, 28, small_font, muted);
    }
    else
    {
        label(dc, L"Tool setup", 26, 78, 500, 46, title, ink);
        label(dc, L"LLVM SDK", 27, 148, 180, 30, bold, muted);
        label(dc, L"Choose clang-cl.exe or enter the SDK root. The workbench saves this location.", 27, 192, 880, 30, normal, muted);
        label(dc, L"Native setup builds SDL3 WebGPU. Browser setup also builds SDL3 for Emscripten.", 27, 230, 880, 30, normal, muted);
    }
    label(dc, status, 27, 403, serving ? 418 : 564, 38, bold, failed ? RGB(255, 141, 130) : mint);
}

void refresh()
{
    for (int id = home; id < last; ++id)
    {
        const bool visible = id <= options || (page == graphics && id >= render_scale && id <= save_play) || (page == library && id >= games && id <= fullscreen) ||
            (page == add_game && id >= game_name && id <= import_game) ||
            (page == patch_page && id >= profile_path && id <= profile_clear) ||
            (page == rename_page && id >= new_name && id <= cancel_name) ||
            (page == settings && id >= llvm_path && id <= install_web) ||
            id == log_view || id == follow_output || id == log_open || (id == stop && serving);
        ShowWindow(controls[id], visible ? SW_SHOW : SW_HIDE);
        const bool needs_game = id == options || (id >= play && id <= fullscreen);
        const bool enabled = id == log_open ? !log_path.empty() :
            id >= log_view || (!process_handle && (!needs_game || !selected.empty()));
        EnableWindow(controls[id], enabled && !moving);
        InvalidateRect(controls[id], nullptr, TRUE);
    }
    InvalidateRect(window_handle, nullptr, FALSE);
}

void read_selection()
{
    const auto index = SendMessageW(controls[games], LB_GETCURSEL, 0, 0);
    selected.clear();
    compiled.clear();
    if (index != LB_ERR)
    {
        std::vector<wchar_t> name(1 + static_cast<size_t>(SendMessageW(controls[games], LB_GETTEXTLEN, index, 0)));
        SendMessageW(controls[games], LB_GETTEXT, index, reinterpret_cast<LPARAM>(name.data()));
        selected = name.data();
        std::error_code ec;
        int count = 0;
        for (const auto& entry : fs::directory_iterator(root / "games" / selected / "vu1", ec))
        {
            if (entry.path().extension() == ".bin") ++count;
        }
        compiled = std::to_wstring(count) + L" VU1 recordings";
        std::ifstream table(root / "generated" / selected / "vu1_table.cpp");
        int programs = 0;
        for (std::string line; std::getline(table, line);)
        {
            if (line.starts_with("    {0x")) ++programs;
        }
        compiled += L"    /    " + std::to_wstring(programs) + L" generated programs";
    }
}

void select_game()
{
    read_selection();
    // Switching between rows only changes the title and VU1 counts.
    const RECT details{px(295), px(140), px(677), px(239)};
    InvalidateRect(window_handle, &details, FALSE);
}

void load_library()
{
    std::error_code ec;
    HWND list = controls[games];
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    for (const auto& entry : fs::directory_iterator(root / "games", ec))
    {
        if (!entry.is_directory(ec)) continue;
        const auto name = entry.path().filename().wstring();
        if (name.ends_with(L".moving-link") || name.ends_with(L".previous-link") || name.ends_with(L".moving-data"))
        {
            continue;
        }
        SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name.c_str()));
    }
    const auto index = SendMessageW(list, LB_FINDSTRINGEXACT, static_cast<WPARAM>(-1),
                                    reinterpret_cast<LPARAM>(selected.c_str()));
    SendMessageW(list, LB_SETCURSEL, index == LB_ERR ? 0 : index, 0);
    read_selection();
    refresh();
}

void browse(int id, const wchar_t* filter)
{
    std::array<wchar_t, 32768> file{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = window_handle;
    dialog.lpstrFile = file.data();
    dialog.nMaxFile = static_cast<DWORD>(file.size());
    dialog.lpstrFilter = filter;
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&dialog)) return;
    const fs::path path(file.data());
    set(id, id == llvm_path ? path.parent_path().parent_path().wstring() : path.wstring());
    if (id == image_path && value(game_name).empty())
    {
        std::wstring name;
        for (const auto c : path.stem().wstring())
        {
            if ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9'))
            {
                name += c;
            }
            else if (!name.empty() && name.back() != L'_') name += L'_';
        }
        if (!name.empty() && name.back() == L'_') name.pop_back();
        set(game_name, name);
    }
}

std::wstring quote(const std::wstring& arg)
{
    std::wstring result = L"\"";
    size_t slashes = 0;
    for (const auto c : arg)
    {
        if (c == L'\\')
        {
            ++slashes;
            continue;
        }
        result.append(c == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        result += c;
        slashes = 0;
    }
    result.append(slashes * 2, L'\\');
    return result + L'"';
}

std::wstring from_utf8(const std::string& text);
c_launcher_output activity;
std::future<bool> reader;

bool stream_output(HANDLE pipe_handle, HANDLE file_handle, HANDLE child_handle)
{
    std::array<char, 16384> bytes{};
    bool ok = true;
    // A descendant can inherit the writer. Drain available bytes after
    // ps2ctl exits without waiting indefinitely for that descendant.
    bool exited = false;
    for (;;)
    {
        DWORD available{};
        if (!PeekNamedPipe(pipe_handle, nullptr, 0, nullptr, &available, nullptr))
        {
            ok = ok && GetLastError() == ERROR_BROKEN_PIPE;
            break;
        }
        if (!available)
        {
            if (exited)
            {
                break;
            }
            exited = WaitForSingleObject(child_handle, 12) == WAIT_OBJECT_0;
            continue;
        }
        DWORD count{};
        if (!ReadFile(pipe_handle, bytes.data(), std::min(available, static_cast<DWORD>(bytes.size())), &count, nullptr))
        {
            ok = false;
            break;
        }
        DWORD written{};
        if (ok && (!WriteFile(file_handle, bytes.data(), count, &written, nullptr) || written != count))
        {
            ok = false;
        }
        activity.append({bytes.data(), count});
    }
    CloseHandle(pipe_handle);
    CloseHandle(file_handle);
    return ok;
}

void scroll_to_latest()
{
    const HWND view_handle = controls[log_view];
    const auto end = GetWindowTextLengthW(view_handle);
    SendMessageW(view_handle, EM_SETSEL, end, end);
    // The read-only log usually lacks focus. Scroll the viewport directly
    // after redraw is enabled so its scrollbar uses the new line count.
    SendMessageW(view_handle, WM_VSCROLL, SB_BOTTOM, 0);
    RedrawWindow(view_handle, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME);
}

void append_log(bool finished)
{
    const auto text = from_utf8(activity.take(finished));
    if (text.empty())
    {
        return;
    }
    const HWND view_handle = controls[log_view];
    const int length = GetWindowTextLengthW(view_handle);
    DWORD start{}, end{};
    LRESULT first = 0;
    if (!following)
    {
        SendMessageW(view_handle, EM_GETSEL, reinterpret_cast<WPARAM>(&start), reinterpret_cast<LPARAM>(&end));
        first = SendMessageW(view_handle, EM_GETFIRSTVISIBLELINE, 0, 0);
    }
    SendMessageW(view_handle, WM_SETREDRAW, FALSE, 0);
    int removed = 0;
    LRESULT removed_lines = 0;
    if (length + text.size() > 128000)
    {
        const auto line = SendMessageW(view_handle, EM_LINEFROMCHAR, length - 64000, 0);
        removed_lines = line + 1;
        removed = static_cast<int>(SendMessageW(view_handle, EM_LINEINDEX, line + 1, 0));
        if (removed < 0)
        {
            removed = length;
        }
        SendMessageW(view_handle, EM_SETSEL, 0, removed);
        SendMessageW(view_handle, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(L""));
    }
    SendMessageW(view_handle, EM_SETSEL, length - removed, length - removed);
    SendMessageW(view_handle, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(text.c_str()));
    SendMessageW(view_handle, WM_SETREDRAW, TRUE, 0);
    if (following)
    {
        scroll_to_latest();
    }
    else
    {
        SendMessageW(view_handle, EM_SETSEL, std::max(0, static_cast<int>(start) - removed),
                     std::max(0, static_cast<int>(end) - removed));
        const auto current = SendMessageW(view_handle, EM_GETFIRSTVISIBLELINE, 0, 0);
        SendMessageW(view_handle, EM_LINESCROLL, 0, std::max<LRESULT>(0, first - removed_lines) - current);
        RedrawWindow(view_handle, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME);
    }
}

void error(const std::wstring& message)
{
    failed = true;
    status = message;
    queue_next.clear();
    refresh();
}

struct s_graphics
{
    int scale = 1;
    int upscale = 0;
    int clamp = 0;
};

constexpr std::array graphics_names{L"PS2_SCALE", L"PS2_TEXTURE_UPSCALE", L"PS2_SPRITE_CLAMP"};

fs::path graphics_path(const std::wstring& game)
{
    return root / "games" / game / "launcher-graphics.txt";
}

s_graphics read_graphics(const std::wstring& game)
{
    s_graphics result;
    std::ifstream input(graphics_path(game));
    if (!(input >> result.scale >> result.upscale >> result.clamp))
    {
        // Use the command prompt's settings until the first explicit save.
        const auto inherited = [](const wchar_t* name, int fallback)
        {
            wchar_t buf[2]{};
            return GetEnvironmentVariableW(name, buf, 2) == 1 ? int(buf[0] - L'0') : fallback;
        };
        result = {inherited(graphics_names[0], 1), inherited(graphics_names[1], 0),
                  inherited(graphics_names[2], 0)};
    }
    if (result.scale < 1 || result.scale > 3)
    {
        result.scale = 1;
    }
    result.upscale = result.upscale == 2 ? 2 : 0;
    result.clamp = result.clamp == 1 ? 1 : 0;
    return result;
}

void display_graphics(const s_graphics& config)
{
    SendMessageW(controls[render_scale], CB_SETCURSEL, config.scale - 1, 0);
    SendMessageW(controls[texture_scale], CB_SETCURSEL, config.upscale / 2, 0);
    SendMessageW(controls[sprite_clamp], CB_SETCURSEL, config.clamp, 0);
}

bool save_graphics()
{
    const auto index = [](int id)
    {
        return static_cast<int>(SendMessageW(controls[id], CB_GETCURSEL, 0, 0));
    };
    const int scale = index(render_scale), upscale = index(texture_scale), clamp = index(sprite_clamp);
    if (scale < 0 || upscale < 0 || clamp < 0)
    {
        return false;
    }
    const auto path = graphics_path(selected);
    auto temp = path;
    temp += L".tmp";
    std::ofstream output(temp);
    output << scale + 1 << ' ' << upscale * 2 << ' ' << clamp << '\n';
    output.close();
    return output.good() && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

// Build a private environment for ps2ctl run, preserving PATH and drive entries.
bool native_environment(const s_graphics& config, std::vector<wchar_t>& block)
{
    auto* env = GetEnvironmentStringsW();
    if (!env)
    {
        return false;
    }
    strings entries;
    for (auto* entry = env; *entry; entry += std::wcslen(entry) + 1)
    {
        const auto matches = [entry](const wchar_t* name)
        {
            const auto length = std::wcslen(name);
            return _wcsnicmp(entry, name, length) == 0 && entry[length] == L'=';
        };
        if (std::none_of(graphics_names.begin(), graphics_names.end(), matches))
        {
            entries.emplace_back(entry);
        }
    }
    FreeEnvironmentStringsW(env);
    const int values[] = {config.scale, config.upscale, config.clamp};
    for (size_t i = 0; i < graphics_names.size(); ++i)
    {
        entries.emplace_back(std::wstring(graphics_names[i]) + L"=" + std::to_wstring(values[i]));
    }
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b)
    {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    });
    for (const auto& entry : entries)
    {
        block.insert(block.end(), entry.begin(), entry.end());
        block.push_back(0);
    }
    block.push_back(0);
    return true;
}

void start(const strings& args)
{
    if (process_handle || args.empty()) return;
    const auto& command = args.front();
    std::vector<wchar_t> environment;
    if (command == L"run" && args.size() > 1 && !native_environment(read_graphics(args[1]), environment))
    {
        return error(L"Could not prepare native graphics settings.");
    }
    std::wstring line = quote(cli.wstring());
    for (const auto& arg : args) line += L" " + quote(arg);
    std::error_code ec;
    fs::create_directories(preferences, ec);
    log_path = preferences / (L"launcher-" + command + L".log");
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE file_handle = CreateFileW(log_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file_handle == INVALID_HANDLE_VALUE) return error(L"Could not open the activity log.");
    HANDLE pipe_handle{}, output{};
    if (!CreatePipe(&pipe_handle, &output, &sa, 65536) ||
        !SetHandleInformation(pipe_handle, HANDLE_FLAG_INHERIT, 0) ||
        !SetTimer(window_handle, 1, 40, nullptr))
    {
        if (pipe_handle) { CloseHandle(pipe_handle); }
        if (output) { CloseHandle(output); }
        CloseHandle(file_handle);
        return error(L"Could not start output streaming.");
    }
    HANDLE input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = input;
    si.hStdOutput = output;
    si.hStdError = output;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(cli.c_str(), line.data(), nullptr, nullptr, TRUE,
                                    CREATE_NEW_CONSOLE | CREATE_UNICODE_ENVIRONMENT,
                                    environment.empty() ? nullptr : environment.data(), root.c_str(), &si, &pi);
    const auto code = GetLastError();
    CloseHandle(output);
    if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
    if (!ok)
    {
        KillTimer(window_handle, 1);
        CloseHandle(pipe_handle);
        CloseHandle(file_handle);
        return error(L"Could not start ps2ctl.exe. Windows error " + std::to_wstring(code));
    }
    CloseHandle(pi.hThread);
    try
    {
        reader = std::async(std::launch::async, stream_output, pipe_handle, file_handle, pi.hProcess);
    }
    catch (const std::exception&)
    {
        KillTimer(window_handle, 1);
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        CloseHandle(pipe_handle);
        CloseHandle(file_handle);
        return error(L"Could not start the output reader.");
    }
    process_handle = pi.hProcess;
    active_command = command;
    browser_setup = command == L"setup" && std::find(args.begin(), args.end(), L"--native-only") == args.end();
    serving = command == L"serve";
    failed = false;
    status = serving ? L"Browser server" : command == L"run" ? L"Native session    /    " + selected :
             command == L"backup" ? L"Backing up " + selected :
             command == L"delete" ? L"Deleting " + selected :
             command == L"port" ? L"Importing " + args[1] :
             browser_setup ? L"Preparing native and browser tools" : command == L"setup" ? L"Preparing native tools" : L"Building " + selected;
    set(log_view, L"");
    refresh();
}

void show_patches();

void poll()
{
    if (!process_handle) return;
    const bool finished = WaitForSingleObject(process_handle, 0) == WAIT_OBJECT_0 &&
        reader.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    append_log(finished);
    if (!finished) { return; }
    const bool logged = reader.get();
    KillTimer(window_handle, 1);
    DWORD exit_code = 1;
    GetExitCodeProcess(process_handle, &exit_code);
    CloseHandle(process_handle);
    process_handle = nullptr;
    if (!logged)
    {
        MessageBoxW(window_handle, L"The activity log may be incomplete.", L"Output capture", MB_ICONWARNING);
    }
    serving = false;
    if (exit_code)
    {
        return error(L"Command failed (" + std::to_wstring(exit_code) + L"). See the activity log.");
    }
    if (!queue_next.empty())
    {
        const strings next = queue_next;
        queue_next.clear();
        if (next.front() == L"run")
        {
            selected = next[1];
            std::ofstream(recent) << fs::path(selected).string();
            page = library;
            load_library();
        }
        start(next);
        return;
    }
    status = L"Ready";
    if (active_command == L"setup")
    {
        status = browser_setup ? L"Native and browser tools ready" : L"Native tools ready";
    }
    else if (active_command == L"backup")
    {
        status = L"Verified backup saved in backups";
    }
    else if (active_command == L"delete")
    {
        std::error_code ec;
        std::string last_game;
        if (std::getline(std::ifstream(recent), last_game) && fs::path(last_game).wstring() == selected)
        {
            fs::remove(recent, ec);
        }
        selected.clear();
    }
    load_library();
    if (page == patch_page) show_patches();
}

std::wstring from_utf8(const std::string& text)
{
    if (text.empty()) return {};
    std::wstring result(text.size(), 0);
    result.resize(MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                       result.data(), static_cast<int>(result.size())));
    return result;
}

void load_sections(int path_id, int combo_id, const std::string& active = {})
{
    const auto combo = controls[combo_id];
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    if (value(path_id).empty()) return;
    try
    {
        const auto parsed = ps2ctl::read_pnach({fs::path(value(path_id))}, {});
        int choice = -1;
        if (!parsed.m_patches.empty())
        {
            SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Ungrouped writes only"));
            choice = 0;
        }
        for (const auto& section : parsed.m_sections)
        {
            const auto index = SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(from_utf8(section).c_str()));
            SendMessageW(combo, CB_SETITEMDATA, index, 1);
            if (section == active) choice = static_cast<int>(index);
        }
        if (choice < 0 && SendMessageW(combo, CB_GETCOUNT, 0, 0) == 1) choice = 0;
        SendMessageW(combo, CB_SETCURSEL, choice, 0);
        failed = false;
        status = choice < 0 ? L"Select one patch section." : L"Ready";
        refresh();
    }
    catch (const std::exception& e)
    {
        error(from_utf8(e.what()));
    }
}

bool append_section(strings& args, int id, const wchar_t* option)
{
    const auto index = SendMessageW(controls[id], CB_GETCURSEL, 0, 0);
    if (index == CB_ERR)
    {
        error(L"Choose a supported PNACH section first.");
        return false;
    }
    if (SendMessageW(controls[id], CB_GETITEMDATA, index, 0) == 1)
    {
        args.insert(args.end(), {option, value(id)});
    }
    return true;
}

void show_patches()
{
    page = patch_page;
    const auto game = root / "games" / selected;
    const auto source = game / "patch-source.pnach";
    set(profile_path, fs::is_regular_file(source) ? source.wstring() : L"");
    std::ifstream selection(game / "patch-selection.txt");
    std::string aspect, section;
    std::getline(selection, aspect);
    std::getline(selection, section);
    active_patch = fs::exists(game / "patch-pending") ? L"Rebuild incomplete" :
        !fs::exists(game / "patches.txt") ? L"Off" : section.empty() ? L"Custom writes" : from_utf8(section);
    load_sections(profile_path, profile_section, section);
    refresh();
}

std::future<std::wstring> transfer;

void choose_destination()
{
    IFileOpenDialog* picker{};
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker))))
    {
        return error(L"Could not open the folder picker.");
    }
    picker->SetTitle(L"Choose a parent folder for the game");
    IShellItem* item{};
    PWSTR path{};
    if (SUCCEEDED(picker->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST)) &&
        SUCCEEDED(picker->Show(window_handle)) && SUCCEEDED(picker->GetResult(&item)))
    {
        item->GetDisplayName(SIGDN_FILESYSPATH, &path);
        item->Release();
    }
    picker->Release();
    if (!path)
    {
        return;
    }
    const fs::path parent(path);
    CoTaskMemFree(path);
    const auto link = root / "games" / selected;
    const auto prompt = L"Move the disc, saves, patches and recordings to\n" + (parent / selected).wstring() +
        L"?\n\nGenerated code and builds stay here. Close any other programs using this game first.";
    if (MessageBoxW(window_handle, prompt.c_str(), L"Move game", MB_OKCANCEL | MB_ICONQUESTION) != IDOK)
    {
        return;
    }
    if (!SetTimer(window_handle, 2, 150, nullptr))
    {
        return error(L"Cannot start the move timer.");
    }
    try
    {
        transfer = std::async(std::launch::async, game_storage::relocate, link, parent);
        moving = true;
        failed = false;
        status = L"Moving " + selected + L" to " + parent.wstring();
        refresh();
    }
    catch (const std::exception&)
    {
        KillTimer(window_handle, 2);
        error(L"Could not start the move.");
    }
}

void finish_move()
{
    if (!moving || transfer.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
    {
        return;
    }
    KillTimer(window_handle, 2);
    moving = false;
    std::wstring message;
    try
    {
        message = transfer.get();
    }
    catch (const std::exception& ex)
    {
        message = from_utf8(ex.what());
    }
    failed = !message.empty();
    status = failed ? L"Check game location" : L"Moved " + selected;
    load_library();
    if (failed)
    {
        MessageBoxW(window_handle, message.c_str(), L"Move game", MB_ICONWARNING);
    }
}

bool valid_id(const std::wstring& id)
{
    return !id.empty() && id.find_first_not_of(L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") == std::wstring::npos;
}

void save_name()
{
    const auto id = value(new_name);
    if (!valid_id(id))
    {
        return error(L"Use letters, numbers, underscores and hyphens only.");
    }
    if (id != selected)
    {
        try
        {
            const auto problem = game_storage::rename_game(root, selected, id);
            if (!problem.empty())
            {
                MessageBoxW(window_handle, problem.c_str(), L"Rename game", MB_ICONWARNING);
                return;
            }
        }
        catch (const std::exception& ex)
        {
            return error(from_utf8(ex.what()));
        }
        selected = id;
        std::ofstream(recent) << fs::path(id).string();
    }
    failed = false;
    status = L"Ready";
    page = library;
    load_library();
    SetFocus(controls[games]);
}

void action(int id)
{
    if (moving)
    {
        return;
    }
    if (id == follow_output)
    {
        following = !following;
        set(follow_output, following ? L"Follow output (on)" : L"Follow output (off)");
        InvalidateRect(controls[follow_output], nullptr, TRUE);
        if (following)
        {
            scroll_to_latest();
        }
        return;
    }
    if (id == log_open)
    {
        if (!log_path.empty()) ShellExecuteW(window_handle, L"open", L"notepad.exe", quote(log_path.wstring()).c_str(), nullptr, SW_SHOW);
        return;
    }
    if (process_handle)
    {
        if (id == stop && serving) TerminateProcess(process_handle, 0);
        return;
    }
    switch (id)
    {
    case rename_game:
        page = rename_page;
        set(new_name, selected);
        refresh();
        SetFocus(controls[new_name]);
        SendMessageW(controls[new_name], EM_SETSEL, 0, -1);
        break;
    case confirm_name:
        save_name();
        break;
    case backup_game:
        start({L"backup", selected});
        break;
    case delete_game:
    {
        try
        {
            const auto data = game_files::data_directory(root, fs::path(selected).string());
            const auto prompt = L"Permanently delete " + selected + L"?\n\n" +
                data.wstring() + L"\n\nThis removes the imported disc, memory cards, patches, recordings, "
                L"generated code and this game's builds. Existing backups are kept.\n\n"
                L"This cannot be undone. Close any other programs using the game first.";
            if (MessageBoxW(window_handle, prompt.c_str(), L"Delete game", MB_YESNO | MB_DEFBUTTON2 |
                            MB_ICONWARNING) == IDYES)
            {
                start({L"delete", selected, L"--yes"});
            }
        }
        catch (const std::exception& ex)
        {
            error(from_utf8(ex.what()));
        }
        break;
    }
    case move_game:
        choose_destination();
        break;
    case cancel_name:
        failed = false;
        status = L"Ready";
        [[fallthrough]];
    case home:
        page = library;
        load_library();
        break;
    case add:
    case setup:
        page = id == add ? add_game : settings;
        refresh();
        break;
    case options:
        page = graphics;
        display_graphics(read_graphics(selected));
        refresh();
        SetFocus(controls[render_scale]);
        break;
    case defaults:
        display_graphics({});
        break;
    case save_options:
    case save_play:
        if (!save_graphics())
        {
            return error(L"Could not save graphics options for " + selected);
        }
        page = library;
        failed = false;
        status = L"Graphics options saved for " + selected;
        refresh();
        SetFocus(controls[play]);
        if (id == save_play)
        {
            action(play);
        }
        break;
    case image_pick:
        browse(image_path, L"Disc images and archives\0*.iso;*.bin;*.img;*.cue;*.zip;*.7z\0\0");
        break;
    case patches:
        show_patches();
        break;
    case profile_pick:
        browse(profile_path, L"PCSX2 patches\0*.pnach\0\0");
        load_sections(profile_path, profile_section);
        break;
    case profile_apply:
    case profile_play:
    {
        if (value(profile_path).empty()) return error(L"Choose a PNACH file first.");
        strings args{L"patches", selected, L"apply", value(profile_path)};
        if (!append_section(args, profile_section, L"--section")) return;
        if (id == profile_play) queue_next = {L"run", selected};
        start(args);
        break;
    }
    case profile_clear:
        start({L"patches", selected, L"clear"});
        break;
    case patch_pick:
        browse(patch_path, L"PCSX2 patches\0*.pnach\0\0");
        load_sections(patch_path, import_section);
        break;
    case llvm_pick:
        browse(llvm_path, L"LLVM compiler\0clang-cl.exe\0\0");
        break;
    case install:
    case install_web:
    {
        strings args{L"setup"};
        if (id == install) args.push_back(L"--native-only");
        fs::path sdk(value(llvm_path));
        if (sdk.filename() == L"clang-cl.exe") sdk = sdk.parent_path();
        if (sdk.filename() == L"bin") sdk = sdk.parent_path();
        if (!sdk.empty()) args.insert(args.end(), {L"--llvm", sdk.wstring()});
        start(args);
        break;
    }
    case import_game:
    {
        const auto name = value(game_name);
        if (!valid_id(name))
            return error(L"Choose a valid profile name.");
        if (value(image_path).empty()) return error(L"Choose a disc image first.");
        if (fs::exists(root / "games" / name / "boot.txt") &&
            MessageBoxW(window_handle, L"Reimport this existing profile? Its disc and patches may be replaced.",
                        L"Confirm import", MB_OKCANCEL | MB_ICONWARNING) != IDOK) return;
        strings args{L"port", name, value(image_path), L"--native-only"};
        if (!value(patch_path).empty())
        {
            args.insert(args.end(), {L"--pnach", value(patch_path)});
            if (!append_section(args, import_section, L"--pnach-section")) return;
        }
        queue_next = {L"run", name};
        start(args);
        break;
    }
    case play:
    case fullscreen:
        if (!selected.empty())
        {
            std::error_code ec;
            fs::create_directories(preferences, ec);
            std::ofstream(recent) << fs::path(selected).string();
            strings args{L"run", selected};
            if (id == fullscreen) args.push_back(L"--fullscreen");
            start(args);
        }
        break;
    case rebuild:
        start({L"build", selected, L"--native"});
        break;
    case web:
        queue_next = {L"serve", selected};
        start({L"build", selected});
        break;
    case folder:
        ShellExecuteW(window_handle, L"open", (root / "games" / selected).c_str(), nullptr, nullptr, SW_SHOW);
        break;
    }
}

void game_menu(LPARAM coordinates)
{
    if (page != library || moving || process_handle)
    {
        return;
    }
    const HWND list_handle = controls[games];
    POINT point{static_cast<short>(LOWORD(coordinates)), static_cast<short>(HIWORD(coordinates))};
    RECT row{};
    if (point.x == -1 && point.y == -1)
    {
        const auto index = SendMessageW(list_handle, LB_GETCURSEL, 0, 0);
        if (index == LB_ERR || SendMessageW(list_handle, LB_GETITEMRECT, index, reinterpret_cast<LPARAM>(&row)) == LB_ERR)
        {
            return;
        }
        point = {row.left + px(18), row.bottom};
        ClientToScreen(list_handle, &point);
    }
    else
    {
        POINT client = point;
        ScreenToClient(list_handle, &client);
        const auto hit = SendMessageW(list_handle, LB_ITEMFROMPOINT, 0, MAKELPARAM(client.x, client.y));
        if (HIWORD(hit) || SendMessageW(list_handle, LB_GETITEMRECT, LOWORD(hit), reinterpret_cast<LPARAM>(&row)) == LB_ERR ||
            !PtInRect(&row, client))
        {
            return;
        }
        if (SendMessageW(list_handle, LB_GETCURSEL, 0, 0) != LOWORD(hit))
        {
            SendMessageW(list_handle, LB_SETCURSEL, LOWORD(hit), 0);
            select_game();
            UpdateWindow(list_handle);
            UpdateWindow(window_handle);
        }
    }
    SetFocus(list_handle);
    HMENU menu = CreatePopupMenu();
    if (!menu)
    {
        return;
    }
    AppendMenuW(menu, MF_STRING, play, L"&Play\tEnter");
    AppendMenuW(menu, MF_STRING, fullscreen, L"Play &fullscreen");
    AppendMenuW(menu, MF_STRING, web, L"Play in &browser");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, patches, L"Pa&tches...");
    AppendMenuW(menu, MF_STRING, options, L"&Options...");
    AppendMenuW(menu, MF_STRING, rebuild, L"Reb&uild");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, folder, L"Open game fol&der");
    AppendMenuW(menu, MF_STRING, rename_game, L"&Rename...\tF2");
    AppendMenuW(menu, MF_STRING, move_game, L"&Move...");
    AppendMenuW(menu, MF_STRING, backup_game, L"Bac&k up game");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, delete_game, L"&Delete game...");
    SetMenuDefaultItem(menu, play, FALSE);
    const int command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                      point.x, point.y, 0, window_handle, nullptr);
    DestroyMenu(menu);
    if (command)
    {
        action(command);
    }
}

HFONT font(int size, int weight, const wchar_t* face = L"Segoe UI")
{
    return CreateFontW(-px(size), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, face);
}

void initialize()
{
    normal = font(16, FW_NORMAL);
    bold = font(16, FW_SEMIBOLD);
    title = font(34, FW_BOLD);
    small_font = font(14, FW_SEMIBOLD);
    mono = font(14, FW_NORMAL, L"Consolas");
    field_brush = CreateSolidBrush(field);
    button(home, L"Library", 386, 18, 122);
    button(add, L"+ Add game", 518, 18, 132);
    button(setup, L"Setup", 660, 18, 122);
    button(options, L"Options", 792, 18, 122);
    control(games, L"LISTBOX", L"", LBS_NOTIFY | LBS_SORT | LBS_HASSTRINGS | LBS_OWNERDRAWFIXED |
            LBS_NOINTEGRALHEIGHT | WS_VSCROLL, 26, 116, 224, 240, normal);
    SendMessageW(controls[games], LB_SETITEMHEIGHT, 0, px(40));
    button(play, L"Play", 272, 301, 118, 52);
    button(fullscreen, L"Fullscreen", 398, 301, 110, 52);
    button(patches, L"Patches", 516, 301, 100, 52);
    button(web, L"Browser", 624, 301, 94, 52);
    button(rebuild, L"Rebuild", 726, 301, 92, 52);
    button(folder, L"Folder", 826, 301, 88, 52);
    const auto dropdown = [](int id, int y, const strings& choices)
    {
        control(id, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 240, y, 215, 145, normal);
        for (const auto& choice : choices)
        {
            SendMessageW(controls[id], CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(choice.c_str()));
        }
    };
    dropdown(render_scale, 146, {L"1x (Native)", L"2x", L"3x"});
    dropdown(texture_scale, 200, {L"Off", L"2x (Scale2x)"});
    dropdown(sprite_clamp, 254, {L"Off", L"On"});
    button(defaults, L"Defaults", 27, 327, 140, 46);
    button(save_options, L"Save", 578, 327, 125, 46);
    button(save_play, L"Save and play", 715, 327, 199, 46);
    edit(game_name, 212, 138, 302);
    edit(image_path, 212, 192, 574);
    button(image_pick, L"Browse...", 798, 187, 116);
    edit(patch_path, 212, 246, 574);
    button(patch_pick, L"Browse...", 798, 241, 116);
    control(import_section, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 212, 300, 455, 200, normal);
    button(import_game, L"Import and play", 698, 300, 216, 50);
    edit(profile_path, 212, 183, 574);
    SendMessageW(controls[profile_path], EM_SETREADONLY, TRUE, 0);
    button(profile_pick, L"Browse...", 798, 178, 116);
    control(profile_section, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 212, 235, 702, 220, normal);
    button(profile_clear, L"Disable patches", 27, 327, 180, 46);
    button(profile_apply, L"Apply", 578, 327, 125, 46);
    button(profile_play, L"Apply and play", 715, 327, 199, 46);
    edit(new_name, 196, 149, 718);
    button(cancel_name, L"Cancel", 606, 276, 148);
    button(confirm_name, L"Rename", 766, 276, 148);
    edit(llvm_path, 212, 148, 574);
    button(llvm_pick, L"Browse...", 798, 143, 116);
    button(install, L"Set up native", 26, 296, 202, 50);
    button(install_web, L"Set up native + browser", 240, 296, 244, 50);
    control(log_view, L"EDIT", L"", ES_MULTILINE | ES_READONLY | WS_VSCROLL |
            ES_AUTOVSCROLL, 26, 449, 888, 150, mono);
    SendMessageW(controls[log_view], EM_SETLIMITTEXT, 160000, 0);
    button(follow_output, L"Follow output (on)", 602, 403, 184, 36);
    button(log_open, L"Open log", 796, 403, 118, 36);
    button(stop, L"Stop server", 456, 403, 136, 36);
    std::string line;
    if (std::getline(std::ifstream(preferences / "llvm-root.txt"), line)) set(llvm_path, fs::path(line).wstring());
    if (std::getline(std::ifstream(recent), line)) selected = fs::path(line).wstring();
    set(log_view, L"Build and game output will appear here.");
    load_library();
    if (selected.empty())
    {
        page = value(llvm_path).empty() ? settings : add_game;
        refresh();
    }
    SetFocus(controls[selected.empty() ? (page == settings ? llvm_pick : image_pick) : play]);
}

LRESULT CALLBACK window_proc(HWND handle, UINT message, WPARAM w, LPARAM l)
{
    switch (message)
    {
    case WM_CREATE:
        window_handle = handle;
        initialize();
        return 0;
    case WM_CONTEXTMENU:
        if (reinterpret_cast<HWND>(w) == controls[games])
        {
            game_menu(l);
            return 0;
        }
        break;
    case WM_COMMAND:
        if (LOWORD(w) == patch_path && HIWORD(w) == EN_CHANGE)
        {
            SendMessageW(controls[import_section], CB_RESETCONTENT, 0, 0);
        }
        else if (LOWORD(w) == patch_path && HIWORD(w) == EN_KILLFOCUS)
        {
            load_sections(patch_path, import_section);
        }
        else if (LOWORD(w) == games)
        {
            if (HIWORD(w) == LBN_SELCHANGE) select_game();
            else if (HIWORD(w) == LBN_DBLCLK) action(play);
        }
        else if (HIWORD(w) == BN_CLICKED) action(LOWORD(w));
        return 0;
    case WM_TIMER:
        if (w == 2) { finish_move(); }
        else { poll(); }
        return 0;
    case WM_DRAWITEM:
        draw_item(*reinterpret_cast<DRAWITEMSTRUCT*>(l));
        return TRUE;
    case WM_MEASUREITEM:
        reinterpret_cast<MEASUREITEMSTRUCT*>(l)->itemHeight = px(40);
        return TRUE;
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLORSTATIC:
        SetTextColor(reinterpret_cast<HDC>(w), ink);
        SetBkColor(reinterpret_cast<HDC>(w), field);
        return reinterpret_cast<LRESULT>(field_brush);
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
    {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(handle, &ps);
        // Present the background and text together, even during popup animation.
        const RECT& area = ps.rcPaint;
        const int w_px = area.right - area.left;
        const int h_px = area.bottom - area.top;
        HDC buffer = CreateCompatibleDC(dc);
        HBITMAP bitmap = buffer ? CreateCompatibleBitmap(dc, w_px, h_px) : nullptr;
        if (bitmap)
        {
            const auto previous = SelectObject(buffer, bitmap);
            SetViewportOrgEx(buffer, -area.left, -area.top, nullptr);
            paint(buffer);
            BitBlt(dc, area.left, area.top, w_px, h_px, buffer, area.left, area.top, SRCCOPY);
            SelectObject(buffer, previous);
            DeleteObject(bitmap);
        }
        else
        {
            paint(dc);
        }
        if (buffer) { DeleteDC(buffer); }
        EndPaint(handle, &ps);
        return 0;
    }
    case WM_CLOSE:
        if (moving || (process_handle && !serving))
        {
            MessageBoxW(handle, L"Close the game or wait for the current command to finish.", L"PS2 Web Recomp", MB_OK);
            return 0;
        }
        if (serving) TerminateProcess(process_handle, 0);
        DestroyWindow(handle);
        return 0;
    case WM_DESTROY:
        if (reader.valid()) { reader.wait(); }
        if (process_handle) { CloseHandle(process_handle); }
        for (HFONT f : {normal, bold, title, small_font, mono}) DeleteObject(f);
        DeleteObject(field_brush);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(handle, message, w, l);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show)
{
    // Explorer launches may not have the same PATH as the build prompt.
    const DWORD length = GetEnvironmentVariableW(L"PATH", nullptr, 0);
    std::wstring inherited(length, L'\0');
    if (length) inherited.resize(GetEnvironmentVariableW(L"PATH", inherited.data(), length));
    const auto tools = fs::path(PS2_CMAKE_PATH).parent_path().wstring() + L";" +
                       fs::path(PS2_BUILD_TOOL).parent_path().wstring() + L";" + inherited;
    SetEnvironmentVariableW(L"PATH", tools.c_str());
    SetProcessDPIAware();
    HDC screen = GetDC(nullptr);
    dpi = GetDeviceCaps(screen, LOGPIXELSX);
    ReleaseDC(nullptr, screen);
    std::array<wchar_t, 32768> path{};
    GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    cli = fs::path(path.data()).parent_path() / "ps2ctl.exe";
    WNDCLASSW wc{};
    wc.lpfnWndProc = window_proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpszClassName = L"PS2WebRecompLauncher";
    if (!RegisterClassW(&wc)) return 1;
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    RECT rect{0, 0, px(width), px(height)};
    AdjustWindowRect(&rect, style, FALSE);
    HWND handle = CreateWindowExW(0, wc.lpszClassName, L"PS2 Web Recomp \u2014 SDL3 WebGPU testing", style,
        CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top,
        nullptr, nullptr, instance, nullptr);
    if (!handle) return 1;
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ShowWindow(handle, show);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        if (msg.message == WM_KEYDOWN && !moving && !process_handle)
        {
            if (msg.wParam == VK_F2 && GetFocus() == controls[games] && !selected.empty())
            {
                action(rename_game);
                continue;
            }
            if (page == rename_page && msg.wParam == VK_ESCAPE)
            {
                action(cancel_name);
                continue;
            }
        }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN && !process_handle && !moving)
        {
            HWND focused = GetFocus();
            if (focused == controls[games]) { action(play); }
            else if (focused == controls[new_name]) { action(confirm_name); }
            else if (focused && (GetWindowLongPtrW(focused, GWL_STYLE) & BS_TYPEMASK) == BS_OWNERDRAW)
                SendMessageW(focused, BM_CLICK, 0, 0);
            continue;
        }
        if (!IsDialogMessageW(handle, &msg))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (SUCCEEDED(com)) { CoUninitialize(); }
    return 0;
}
