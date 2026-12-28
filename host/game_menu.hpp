#pragma once

#include "controls.hpp"

#include <cstdint>

// What opens the menu over a running game, and how a PS2 controller moves in it.
namespace game_menu
{

constexpr std::uint16_t bit(controls::e_control control) { return static_cast<std::uint16_t>(1u << static_cast<unsigned>(control)); }

// Every PS2 controller has these two, and games rarely want both at once. With more buttons
// held it is likely a game's own combination to restart, so that does not open the menu.
constexpr std::uint16_t k_open = bit(controls::e_control::start) | bit(controls::e_control::select);

// Between a controller and the game. Times are in milliseconds.
class c_buttons
{
public:
    // Gives the buttons the game gets to see.
    std::uint16_t filter(std::uint16_t pressed, std::uint64_t now)
    {
        m_held = pressed;
        m_hidden &= pressed;
        m_shown &= pressed;
        if (pressed == k_open && !m_hidden)
        {
            m_opened = true;
            m_hidden = k_open;
            m_waiting = 0;
            return 0;
        }
        pressed &= static_cast<std::uint16_t>(~m_hidden);
        const auto pair = static_cast<std::uint16_t>(pressed & k_open);
        if (!pair)
        {
            // Let go before it was shown
            if (m_waiting)
            {
                m_tapped = m_waiting;
                m_tap_until = now + k_tap;
                m_waiting = 0;
            }
            return now < m_tap_until ? static_cast<std::uint16_t>(pressed | m_tapped) : pressed;
        }
        if (pressed == pair && !(m_shown & pair))
        {
            // Two fingers are never at the same time. Without a short wait the game would see the
            // first button alone and pause or skip something.
            if (m_waiting != pair)
            {
                m_waiting = pair;
                m_since = now;
            }
            if (now - m_since < k_wait) { return 0; }
        }
        m_waiting = 0;
        m_shown |= pair;
        return pressed;
    }

    // Whether the menu was asked for since the last call
    bool opened()
    {
        const bool result = m_opened;
        m_opened = false;
        return result;
    }

    // What is held now does nothing until it is let go.
    void hide() { m_hidden = m_held; }

private:
    static constexpr std::uint64_t k_wait = 80;
    static constexpr std::uint64_t k_tap = 60;

    std::uint16_t m_held = 0, m_hidden = 0, m_shown = 0, m_waiting = 0, m_tapped = 0;
    std::uint64_t m_since = 0, m_tap_until = 0;
    bool m_opened = false;
};

enum class e_move { none, up, down, left, right, confirm, back };

// Turns the state of a controller into steps in the menu. A held direction repeats.
class c_moves
{
public:
    // Takes what is held when the menu opens as nothing new.
    void reset(const controls::s_port& state)
    {
        m_pressed = state.m_pressed;
        m_direction = direction(state);
        m_repeat = UINT64_MAX;
    }

    e_move next(const controls::s_port& state, std::uint64_t now)
    {
        using enum controls::e_control;
        const auto fresh = static_cast<std::uint16_t>(state.m_pressed & ~m_pressed);
        m_pressed = state.m_pressed;
        if (fresh & (bit(cross) | bit(start))) { return e_move::confirm; }
        if (fresh & (bit(circle) | bit(triangle))) { return e_move::back; }
        const auto towards = direction(state);
        if (towards != m_direction)
        {
            m_direction = towards;
            m_repeat = now + 400;
            return towards;
        }
        if (towards == e_move::none || now < m_repeat) { return e_move::none; }
        m_repeat = now + 100;
        return towards;
    }

private:
    static e_move direction(const controls::s_port& state)
    {
        using enum controls::e_control;
        const auto x = state.m_sticks[2], y = state.m_sticks[3];
        if ((state.m_pressed & bit(up)) || y < 0x40) { return e_move::up; }
        if ((state.m_pressed & bit(down)) || y > 0xC0) { return e_move::down; }
        if ((state.m_pressed & bit(left)) || x < 0x40) { return e_move::left; }
        if ((state.m_pressed & bit(right)) || x > 0xC0) { return e_move::right; }
        return e_move::none;
    }

    std::uint16_t m_pressed = 0;
    e_move m_direction = e_move::none;
    std::uint64_t m_repeat = UINT64_MAX;
};

}
