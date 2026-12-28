#pragma once

#include <charconv>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <string>
#include <system_error>

// Code of a game that its translation lacks. The native player and the page add
// where it begins to the game's entries.txt when they come across it.
namespace game_code
{
namespace fs = std::filesystem;

// One spelling for an entry point, "address" or "module:address" in hex, or
// nothing when it is neither.
inline std::optional<std::string> normalized_entry(const std::string& token)
{
    const std::size_t digits = token.find(':') + 1;
    unsigned long address = 0;
    const char* end = token.data() + token.size();
    const auto parsed = std::from_chars(token.data() + digits, end, address, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != end) { return std::nullopt; }
    char text[2 * sizeof(address)];
    const auto written = std::to_chars(text, text + sizeof(text), address, 16);
    return token.substr(0, digits) + std::string(text, written.ptr);
}

inline std::set<std::string> read_entries(const fs::path& file)
{
    std::set<std::string> entries;
    std::ifstream input(file);
    for (std::string token; input >> token;) { entries.insert(normalized_entry(token).value_or(token)); }
    return entries;
}

// The entry points that the translated code was made with
inline fs::path translated_file(const fs::path& generated) { return generated / "entries.txt"; }

// How many entry points were found since. Nothing for a game that was last
// translated before they were written down.
inline std::optional<std::size_t> untranslated(const fs::path& game, const fs::path& generated)
{
    std::error_code ec;
    if (!fs::is_regular_file(translated_file(generated), ec)) { return std::nullopt; }
    const auto translated = read_entries(translated_file(generated));
    std::size_t count = 0;
    for (const auto& entry : read_entries(game / "entries.txt")) { count += translated.contains(entry) ? 0 : 1; }
    return count;
}
}
