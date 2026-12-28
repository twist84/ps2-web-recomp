#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Which games the library lists, and in which order
namespace library_view
{
struct s_game
{
    std::string m_id, m_title;
    std::uint64_t m_seconds = 0;
    // Seconds since 1970, 0 for never
    std::int64_t m_last = 0;
};

enum class e_order { name, last_played, play_time };
// As the choice is kept in a file
inline constexpr std::array<std::string_view, 3> k_orders{"name", "last-played", "play-time"};

inline e_order order_from(std::string_view text)
{
    const auto found = std::find(k_orders.begin(), k_orders.end(), text);
    return found == k_orders.end() ? e_order::name : static_cast<e_order>(found - k_orders.begin());
}

inline std::string lower(std::string text)
{
    for (auto& ch : text)
    {
        if (ch >= 'A' && ch <= 'Z') { ch = static_cast<char>(ch + ('a' - 'A')); }
    }
    return text;
}

// Games that share a time, such as those never played, stay in order of name.
inline void sort(std::vector<s_game>& games, e_order order)
{
    std::sort(games.begin(), games.end(), [order](const auto& a, const auto& b)
    {
        if (order == e_order::last_played && a.m_last != b.m_last) { return a.m_last > b.m_last; }
        if (order == e_order::play_time && a.m_seconds != b.m_seconds) { return a.m_seconds > b.m_seconds; }
        const int names = lower(a.m_title).compare(lower(b.m_title));
        return names ? names < 0 : a.m_id < b.m_id;
    });
}

// Each word must be somewhere in the title or the ID.
inline bool matches(const s_game& game, std::string_view search)
{
    const auto words = lower(std::string(search)), text = lower(game.m_title + '\n' + game.m_id);
    for (std::size_t at = 0; (at = words.find_first_not_of(' ', at)) != std::string::npos;)
    {
        const auto end = std::min(words.find(' ', at), words.size());
        if (text.find(words.substr(at, end - at)) == std::string::npos) { return false; }
        at = end;
    }
    return true;
}
}
