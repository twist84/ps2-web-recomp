#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <system_error>

// How long and when a game was played. The native window writes it to the game's
// folder and the launcher shows it.
namespace play_time
{
namespace fs = std::filesystem;

struct s_record
{
    std::uint64_t m_seconds = 0;
    // Seconds since 1970, 0 for never
    std::int64_t m_last = 0;
};

inline fs::path file(const fs::path& folder) { return folder / "play-time.txt"; }

inline s_record read(const fs::path& folder)
{
    s_record record;
    std::ifstream input(file(folder));
    if (!(input >> record.m_seconds >> record.m_last) || record.m_last < 0) { return {}; }
    return record;
}

// Reads the file again, because the game can run twice at once.
inline void add(const fs::path& folder, std::uint64_t seconds, std::int64_t now)
{
    auto record = read(folder);
    record.m_seconds += seconds;
    record.m_last = now;
    // A full disk or a crash must not cost the time so far.
    auto unfinished = file(folder);
    unfinished += ".tmp";
    std::ofstream output(unfinished, std::ios::binary);
    output << record.m_seconds << ' ' << record.m_last << '\n';
    output.close();
    std::error_code ec;
    if (output) { fs::rename(unfinished, file(folder), ec); }
    if (!output || ec) { fs::remove(unfinished, ec); }
}
}
