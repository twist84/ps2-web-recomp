#pragma once

#include <functional>

bool open_window(bool fullscreen);
int run_window(const std::function<int()> &emulate);

#ifdef PS2_SDL3_WINDOW_TEST
bool test_window_audio_queue();
#endif
