#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Reads how far a ps2ctl command is out of the lines it and its tools print.
class c_launcher_progress
{
public:
    void start(double now)
    {
        m_stage.clear();
        m_started = now;
        count(0, 0, now);
    }

    // Lines come in the order they were printed, with the time in seconds.
    void line(std::string_view text, double now)
    {
        for (const auto& [prefix, name] : k_stages)
        {
            if (!text.starts_with(prefix)) { continue; }
            m_stage = name;
            // "Running discovery round 2/8 for ..."
            if (prefix.ends_with(" round "))
            {
                const auto round = text.substr(prefix.size());
                m_stage += ", round " + std::string(round.substr(0, round.find('/')));
            }
            return count(0, 0, now);
        }
        if (is_percent(text)) { return step(number(text, text.find_first_not_of(' ')), 100, true, now); }
        constexpr std::string_view download = "-- [download ";
        if (text.starts_with(download) && text.ends_with("% complete]")) { return step(number(text, download.size()), 100, true, now); }
        // Ninja's "[120/283] Building ..."
        const auto slash = text.find('/'), end = text.find("] ");
        if (!text.starts_with('[') || slash == std::string_view::npos || end == std::string_view::npos || slash > end) { return; }
        const auto reached = number(text, 1), of = number(text, slash + 1);
        if (of > 0 && reached <= of) { step(reached, of, false, now); }
    }

    // "  45%" and "  45% + disc.iso", which replace the line before them
    static bool is_percent(std::string_view text)
    {
        const auto digit = text.find_first_not_of(' ');
        if (digit == std::string_view::npos) { return false; }
        const auto sign = text.find_first_not_of("0123456789", digit);
        return sign != std::string_view::npos && sign > digit && sign <= digit + 3 && text[sign] == '%' &&
            (sign + 1 == text.size() || text[sign + 1] == ' ') && number(text, digit) <= 100;
    }

    // What is being done, or empty when the command has not said.
    const std::string& stage() const { return m_stage; }
    double elapsed(double now) const { return now - m_started; }
    // Steps of the current stage. Nothing is known without a total.
    int done() const { return m_done; }
    int total() const { return m_total; }
    bool percent() const { return m_percent; }
    bool counting() const { return m_total > 0 && m_done < m_total; }
    float fraction() const { return m_total > 0 ? static_cast<float>(m_done) / static_cast<float>(m_total) : 0.0f; }

    // Seconds until the current stage is done, once enough of it is to tell.
    std::optional<double> remaining(double now) const
    {
        if (!counting() || m_steps.size() < 2) { return std::nullopt; }
        // The first files are not like the later ones, so only the last half of what is done counts.
        const auto& last = m_steps.back();
        auto from = std::find_if(m_steps.begin(), m_steps.end(), [this](const auto& entry) { return entry.first * 2 > m_done; });
        if (from != m_steps.begin()) { --from; }
        const int measured = last.first - from->first;
        if (measured < 3 || last.second - m_steps.front().second < 5) { return std::nullopt; }
        const double left = (last.second - from->second) / measured * (m_total - m_done);
        return std::max(0.0, left - (now - last.second));
    }

    static std::string remaining_text(double seconds)
    {
        const auto minutes = static_cast<long>(std::lround(seconds / 60));
        if (minutes < 1) { return "less than a minute left"; }
        if (minutes < 60) { return "about " + std::to_string(minutes) + " min left"; }
        const auto rounded = (minutes + 2) / 5 * 5;
        return "about " + std::to_string(rounded / 60) + " h" + (rounded % 60 ? " " + std::to_string(rounded % 60) + " min" : "") + " left";
    }

private:
    // How ps2ctl's own messages begin, and what the window says instead
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 20> k_stages{{
        {"Importing disc image", "Copying the disc"},
        {"Reading ISO filesystem", "Reading the disc"},
        {"Building recompiler tools", "Building the translator"},
        {"Building native recompiler tools", "Building the translator"},
        {"Translating game code", "Translating the game"},
        {"Translating ", "Translating recorded graphics programs"},
        {"Building native game", "Building the game"},
        {"Updating native VU1 programs", "Updating the game"},
        {"Running discovery round ", "Looking for more code"},
        {"Building browser game", "Building the browser version"},
        {"Preparing Dawn", "Preparing graphics support"},
        {"Preparing pinned SDL3", "Preparing graphics support"},
        {"Fetching wgpu-native", "Preparing graphics support"},
        {"Installing Emscripten", "Installing the browser tools"},
        {"Checking browser tools", "Checking the browser tools"},
        {"Backing up ", "Making the backup"},
        {"Restoring ", "Unpacking the backup"},
        {"Verifying backup", "Checking the backup"},
        {"Downloading the update", "Downloading the update"},
        {"Building the launcher", "Building the launcher"},
    }};

    static int number(std::string_view text, std::size_t from)
    {
        int value = -1;
        if (from < text.size()) { std::from_chars(text.data() + from, text.data() + text.size(), value); }
        return value;
    }

    void count(int reached, int of, double now)
    {
        m_done = reached;
        m_total = of;
        m_percent = false;
        m_steps.assign(1, {reached, now});
    }

    void step(int reached, int of, bool in_percent, double now)
    {
        if (reached < 0) { return; }
        // A count that starts over belongs to another tool.
        if (reached < m_done || in_percent != m_percent) { count(0, of, now); }
        m_done = reached;
        m_total = of;
        m_percent = in_percent;
        if (m_steps.back().first < reached) { m_steps.emplace_back(reached, now); }
    }

    std::string m_stage;
    double m_started = 0;
    int m_done = 0;
    int m_total = 0;
    bool m_percent = false;
    // Counts and when they were reached, both growing
    std::vector<std::pair<int, double>> m_steps{{0, 0.0}};
};
