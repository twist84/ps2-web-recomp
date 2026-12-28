#pragma once

#include <cstdint>
#include <vector>

namespace ps2 {

// Queue a state operation from the UI thread. It runs after generated code has
// unwound, on the emulation thread. Only one request may be outstanding.
// The completion callback also runs on the emulation thread.
bool request_state_operation(bool loading, const char *path, void (*complete)(bool loading, bool success));

// The same for a copy of the state in memory, which the caller can write to a
// file while the game goes on. The copy belongs to the caller and may be used
// again: that is faster than a new one.
bool request_state_copy(std::vector<std::uint8_t> *copy, void (*complete)(bool success));

}
