#pragma once

#include <SDL3/SDL.h>

#include <filesystem>
#include <memory>

// Pictures for the launcher. SDL itself reads neither JPEG nor every BMP.
namespace picture
{
struct s_destroy
{
    void operator()(SDL_Surface* surface) const { SDL_DestroySurface(surface); }
};
using t_surface = std::unique_ptr<SDL_Surface, s_destroy>;

// Reads a PNG, JPEG or BMP. Empty when it is none of them, damaged or enormous.
t_surface load(const std::filesystem::path& path);

// Makes a picture small enough for the given size and keeps its shape. It never grows.
t_surface shrink(t_surface surface, int width, int height);
}
