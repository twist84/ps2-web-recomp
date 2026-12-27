#pragma once
#include <array>
#include <cstdint>

namespace ps2 {
// Display-only options, independent of emulated GS state and save states.
// bit 0: edge antialiasing.
void set_video_options(std::uint32_t options);
std::uint32_t video_options();

// Text or marks drawn over the picture, one bit per pixel, rows of kOverlayWidth
// bits with the lowest bit on the left. A height of zero draws nothing. Set it
// on the thread that presents.
inline constexpr std::uint32_t kOverlayWidth = 320, kOverlayHeight = 112;
struct Overlay {
    std::uint32_t width = 0, height = 0;
    std::array<std::uint32_t, kOverlayWidth / 32 * kOverlayHeight> bits{};
};
void set_overlay(const Overlay &overlay);
const Overlay &overlay();
}
