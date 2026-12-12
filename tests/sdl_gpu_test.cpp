#include "gs/gpu/gpu.hpp"
#include <SDL3/SDL.h>
#include <algorithm>
#include <cstdlib>
#include <cstdio>

int main()
{
    namespace gpu = ps2::gs::gpu;
    if (!SDL_Init(SDL_INIT_VIDEO))
    {
        std::fprintf(stderr, "%s\n", SDL_GetError());
        return 77;
    }
    std::atexit(SDL_Quit);
    if (!SDL_GPUSupportsShaderFormats(SDL_GPU_SHADERFORMAT_WGSL, "webgpu"))
    {
        std::fprintf(stderr, "SDL WebGPU unavailable: %s\n", SDL_GetError());
        return 77;
    }
    ps2::gs::init();
    if (gpu::mode() != gpu::Mode::primary)
    {
        return 1;
    }

    constexpr std::uint32_t color = 0x00345678;
    std::vector<std::uint32_t> vram(ps2::gs::kMemorySize / 4, color);
    vram[0] = 0x00123456;
    gpu::write_state(vram, 1, {});
    std::vector<std::uint32_t> pixels;
    std::uint32_t width = 0, height = 0;
    if (!gpu::display({0, 1, 0, 0, 0, 13, 9, false}, pixels, width, height) ||
        width != 13 || height != 9 || pixels.size() != 117 ||
        pixels.front() != 0xff123456 ||
        !std::all_of(pixels.begin() + 1, pixels.end(), [](auto pixel) { return pixel == (0xff000000 | color); }))
    {
        std::fprintf(stderr, "SDL WebGPU display readback mismatch\n");
        return 1;
    }
    return 0;
}
