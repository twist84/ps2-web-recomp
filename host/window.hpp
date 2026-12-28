#pragma once

#include "player.hpp"

#include <functional>

struct s_window_options
{
    bool m_fullscreen = false;
    bool m_pause_unfocused = false;
    player::s_game m_game;
    // The quick save slot to begin with, 0 for the last one that was used
    int m_slot = 0;
    // Shown for a while when the game starts
    std::string m_message;
};

bool open_window(const s_window_options &options);
int run_window(const std::function<int()> &emulate);

#ifdef PS2_SDL3_WINDOW_TEST
bool test_window_audio_queue();
#endif
