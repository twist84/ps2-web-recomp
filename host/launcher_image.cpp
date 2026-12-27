#include "launcher_image.hpp"

#include "path_text.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>

// The copy that SDL's source comes with, which reports its errors through SDL.
#ifdef _MSC_VER
#pragma warning(push, 0)
// The unused half of it
#pragma warning(disable : 4505)
#endif
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP
#define STBI_NO_STDIO
// Leaves out SDL's changes to that code.
#define STBI_NO_SIMD
// A quarter of a gigabyte once unpacked
#define STBI_MAX_DIMENSIONS 8192
#include <stb_image.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace picture
{
t_surface load(const std::filesystem::path& path)
{
    constexpr std::size_t most_bytes = 64u << 20;
    std::error_code ec;
    const auto bytes = std::filesystem::file_size(path, ec);
    if (ec || bytes == 0 || bytes > most_bytes) { return {}; }
    std::size_t size = 0;
    const std::unique_ptr<void, decltype(&SDL_free)> data(SDL_LoadFile(path_text(path).c_str(), &size), SDL_free);
    if (!data || size > most_bytes) { return {}; }
    const auto* encoded = static_cast<const stbi_uc*>(data.get());
    const int length = static_cast<int>(size);
    int width = 0, height = 0, channels = 0;
    const std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(
        stbi_load_from_memory(encoded, length, &width, &height, &channels, 4), stbi_image_free);
    if (!pixels) { return {}; }
    // The surface has to own its pixels.
    const t_surface borrowed(SDL_CreateSurfaceFrom(width, height, SDL_PIXELFORMAT_RGBA32, pixels.get(), width * 4));
    return t_surface(borrowed ? SDL_DuplicateSurface(borrowed.get()) : nullptr);
}

t_surface shrink(t_surface surface, int width, int height)
{
    if (!surface) { return {}; }
    const float ratio = std::min({1.0f, static_cast<float>(width) / static_cast<float>(surface->w),
                                  static_cast<float>(height) / static_cast<float>(surface->h)});
    const int w = std::max(1, static_cast<int>(std::lround(static_cast<float>(surface->w) * ratio)));
    const int h = std::max(1, static_cast<int>(std::lround(static_cast<float>(surface->h) * ratio)));
    // One big step would skip most pixels. Halving averages them all.
    while (surface && (surface->w != w || surface->h != h))
    {
        surface.reset(SDL_ScaleSurface(surface.get(), std::max(w, surface->w / 2), std::max(h, surface->h / 2), SDL_SCALEMODE_LINEAR));
    }
    return surface;
}
}
