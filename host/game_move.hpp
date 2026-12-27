#pragma once

#include <windows.h>
#include <winioctl.h>
#include <filesystem>
#include <iterator>
#include <utility>
#include <string>
#include <vector>

namespace game_storage
{
namespace fs = std::filesystem;

inline bool create_junction(const fs::path& link, const fs::path& target)
{
    // Mount-point reparse data uses byte offsets relative to the first path.
    struct s_mount_point
    {
        DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
        WORD length{}, reserved{}, substitute_offset{}, substitute_size{}, print_offset{}, print_size{};
        wchar_t paths[4096]{};
    } data;
    const auto display = fs::path(target).make_preferred().wstring();
    const auto substitute = L"\\??\\" + display;
    const auto count = substitute.size() + display.size() + 2;
    if (count > std::size(data.paths) || !CreateDirectoryW(link.c_str(), nullptr))
    {
        return false;
    }
    data.length = static_cast<WORD>(8 + count * sizeof(wchar_t));
    data.substitute_size = static_cast<WORD>(substitute.size() * sizeof(wchar_t));
    data.print_offset = static_cast<WORD>(data.substitute_size + sizeof(wchar_t));
    data.print_size = static_cast<WORD>(display.size() * sizeof(wchar_t));
    substitute.copy(data.paths, substitute.size());
    display.copy(data.paths + substitute.size() + 1, display.size());
    HANDLE handle = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    bool ok = false;
    if (handle != INVALID_HANDLE_VALUE)
    {
        DWORD bytes{};
        ok = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, &data, 8u + data.length,
                             nullptr, 0, &bytes, nullptr) != FALSE;
        CloseHandle(handle);
    }
    if (!ok)
    {
        RemoveDirectoryW(link.c_str());
    }
    return ok;
}

inline bool under(fs::path path, const fs::path& ancestor)
{
    for (;;)
    {
        if (fs::equivalent(path, ancestor))
        {
            return true;
        }
        if (path == path.root_path())
        {
            return false;
        }
        path = path.parent_path();
    }
}

// Only clean up files we copied. Never recursively delete a user-selected folder.
inline bool cleanup(const fs::path& base, const std::vector<fs::path>& copied)
{
    std::error_code ec;
    for (auto it = copied.rbegin(); it != copied.rend(); ++it)
    {
        fs::remove(base / *it, ec);
    }
    return fs::remove(base, ec);
}

inline std::wstring relocate(const fs::path& link, const fs::path& parent)
{
    const auto source = fs::canonical(link);
    const auto directory = fs::canonical(parent);
    const auto destination = directory / link.filename();
    const bool linked = (GetFileAttributesW(link.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    const bool restoring = linked && fs::equivalent(directory, link.parent_path());
    if (directory.root_name().wstring().size() != 2 || GetDriveTypeW(directory.root_path().c_str()) == DRIVE_REMOTE ||
        under(directory, source) || (!restoring && under(directory, link.parent_path())) ||
        (linked && (_wcsicmp(source.filename().c_str(), link.filename().c_str()) != 0 ||
                    !fs::is_regular_file(source / "boot.txt"))))
    {
        return L"Choose a local folder outside the game and library folders. Only imported game folders can be relocated.";
    }
    if (!restoring && GetFileAttributesW(destination.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        return L"Destination already exists:\n" + destination.wstring();
    }

    const fs::path pending = link.wstring() + L".moving-link";
    const fs::path previous = link.wstring() + L".previous-link";
    const fs::path staging = destination.wstring() + L".moving-data";
    std::vector<fs::path> copied;
    if (!restoring && !create_junction(pending, destination))
    {
        return L"Could not create a directory junction in the library. Check permissions and NTFS support.";
    }
    if (linked && !MoveFileW(link.c_str(), previous.c_str()))
    {
        if (!restoring)
        {
            RemoveDirectoryW(pending.c_str());
        }
        return L"Could not detach the existing game junction.";
    }

    bool staged = false;
    bool transferred = MoveFileW(source.c_str(), destination.c_str()) != FALSE;
    const bool cross_volume = !transferred && (GetLastError() == ERROR_NOT_SAME_DEVICE ||
        source.root_name() != directory.root_name());
    std::wstring problem;
    if (cross_volume)
    {
        try
        {
            staged = fs::create_directory(staging);
            if (staged)
            {
                for (const auto& entry : fs::recursive_directory_iterator(source))
                {
                    const auto relative = entry.path().lexically_relative(source);
                    const auto output = staging / relative;
                    if ((GetFileAttributesW(entry.path().c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
                    {
                        problem = L"Cannot move nested links:\n" + entry.path().wstring();
                        break;
                    }
                    if (entry.is_directory())
                    {
                        fs::create_directory(output);
                    }
                    else
                    {
                        fs::copy_file(entry.path(), output);
                    }
                    copied.push_back(relative);
                    if (!entry.is_directory() && fs::file_size(output) != entry.file_size())
                    {
                        problem = L"Copy size mismatch:\n" + entry.path().wstring();
                        break;
                    }
                }
                transferred = problem.empty() && MoveFileW(staging.c_str(), destination.c_str());
            }
        }
        catch (const fs::filesystem_error& ex)
        {
            problem = L"Copy failed at " + ex.path1().wstring() + L"\nError " + std::to_wstring(ex.code().value());
        }
    }
    if (!transferred || (!restoring && !MoveFileW(pending.c_str(), link.c_str())))
    {
        if (transferred && !cross_volume && !MoveFileW(destination.c_str(), source.c_str()))
        {
            problem = L"Could not restore the original location. Your files are at:\n" + destination.wstring();
        }
        if (staged && !cleanup(transferred ? destination : staging, copied))
        {
            problem += L"\nCheck for a remaining copy at " + (transferred ? destination : staging).wstring();
        }
        if (linked && !MoveFileW(previous.c_str(), link.c_str()))
        {
            problem += L"\nPrevious junction remains at " + previous.wstring();
        }
        if (!restoring)
        {
            RemoveDirectoryW(pending.c_str());
        }
        return problem.empty() ? L"Could not move the game to:\n" + destination.wstring() : problem;
    }
    if (linked && !RemoveDirectoryW(previous.c_str()))
    {
        problem = L"Moved. Old junction remains at " + previous.wstring();
    }
    if (cross_volume && !cleanup(source, copied))
    {
        problem += L"\nMoved. Some original files remain at " + source.wstring();
    }
    return problem;
}

inline std::wstring rename_game(const fs::path& root, const std::wstring& old_id, const std::wstring& id)
{
    const auto link = root / "games" / old_id;
    const auto next = root / "games" / id;
    const bool linked = (GetFileAttributesW(link.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    const auto source = linked ? fs::canonical(link) : link;
    const auto target = source.parent_path() / id;
    const auto generated = root / "generated" / old_id;
    const auto output = root / "generated" / id;
    const auto card = source / (old_id + L".ps2");
    const auto new_card = source / (id + L".ps2");
    if (linked && (_wcsicmp(source.filename().c_str(), old_id.c_str()) != 0 ||
                   !fs::is_regular_file(source / "boot.txt")))
    {
        return L"Cannot rename an unrelated directory junction.";
    }
    const bool case_only = _wcsicmp(old_id.c_str(), id.c_str()) == 0;
    if (!case_only && (fs::exists(next) || fs::exists(target) || fs::exists(output) || fs::exists(new_card)))
    {
        return L"That name is already in use by a game, generated folder or memory card.";
    }

    // MoveFileW refuses to replace existing destinations. Undo in reverse order.
    std::vector<std::pair<fs::path, fs::path>> moves;
    if (fs::exists(card))
    {
        moves.emplace_back(card, new_card);
    }
    if (fs::exists(generated))
    {
        moves.emplace_back(generated, output);
    }
    // An earlier game with this ID may have left a runnable, stale binary.
    // CMake caches contain absolute paths, so never transplant them.
    const auto runner = root / "build" / (L"native-" + id + L"-llvm") / "ps2run.exe";
    if (!case_only && fs::is_regular_file(runner))
    {
        auto backup = runner;
        for (unsigned suffix = 1; fs::exists(backup); ++suffix)
        {
            backup = runner.wstring() + L".previous-" + std::to_wstring(suffix);
        }
        moves.emplace_back(runner, backup);
    }
    moves.emplace_back(source, target);
    if (linked && case_only)
    {
        moves.emplace_back(link, next);
    }
    const bool replace_link = linked && !case_only;
    if (replace_link && !create_junction(next, target))
    {
        return L"Cannot create the new library junction.";
    }
    size_t done = 0;
    for (; done < moves.size(); ++done)
    {
        if (!MoveFileW(moves[done].first.c_str(), moves[done].second.c_str()))
        {
            break;
        }
    }
    if (done == moves.size() && (!replace_link || RemoveDirectoryW(link.c_str())))
    {
        return {};
    }
    std::wstring message = L"Rename failed. Check permissions and close any programs using the game.";
    for (; done > 0; --done)
    {
        const auto& [before, after] = moves[done - 1];
        if (!MoveFileW(after.c_str(), before.c_str()))
        {
            message += L"\nCould not restore " + before.wstring() + L" from " + after.wstring();
        }
    }
    if (replace_link)
    {
        RemoveDirectoryW(next.c_str());
    }
    return message;
}
}
