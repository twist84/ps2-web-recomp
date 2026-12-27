#pragma once

#include "../gs.hpp"

#include <cstdint>
#include <vector>

struct SDL_Window;

namespace ps2::gs::gpu {

enum class Mode { off, mirror, primary };

struct DisplaySource {
    std::uint32_t fbp, fbw, psm, dbx, dby, width, height;
    bool halved;
};

struct SurfaceTarget {
    enum Kind { X11, Wayland, Canvas, Win32, Metal } kind;
    void *display;
    std::uint64_t window;
    void *surface;
    const char *selector;
    std::uint32_t width, height;
};

#ifdef PS2_SDL_GPU
bool attach_sdl_window(SDL_Window *window);
void shutdown_sdl_gpu();
void discard_download();
// Cumulative measured host API wall time, or -1 when profiling is disabled.
// Read on the render owner; does not query the GPU or wait for a fence.
double host_api_ms();
// Times presentation waited because the browser queue was full.
std::uint64_t backpressure_waits();
#ifdef PS2_SDL_GPU_TEST
bool test_present_mode_policy();
const char *test_present_mode_name();
void test_start_cache_near_wrap();
std::uint32_t test_cache_entries();
std::uint64_t test_upload_batches();
bool test_upload_staging_reuse();
bool test_pre_dispatch_reordering();
bool test_upload_group_planner();
bool test_decode_coalescing();
bool test_scale2x_decode();
std::uint64_t test_presented_frames();
std::uint64_t test_backpressure_idle_fallbacks();
std::size_t test_tracked_submissions();
bool test_fused_readbacks();
bool test_uniform_batch_payloads();
bool test_compact_uniforms_and_data_growth();
bool test_blit(const DisplaySource &src, std::uint32_t height, std::vector<std::uint32_t> &pixels);
#endif
#endif
Mode mode();
bool init(Mode m);
void draw(const State &s, const Vertex *v, int count);
void image_begin(const State &s);
void image_data(const std::uint8_t *data, std::size_t bytes);
void local_copy(const State &s);
void load_clut(std::uint64_t tex0, std::uint64_t texclut);
void flush();
void texflush();
void wait_idle();
void download(std::uint8_t *memory, std::uint32_t offset = 0, std::uint32_t bytes = kMemorySize);
bool download_async(std::uint8_t *memory, std::uint32_t offset, std::uint32_t bytes, std::uint32_t serial);
bool finish_download(std::uint32_t serial);
void read_state(std::vector<std::uint32_t> &vram, std::uint32_t &scale, std::vector<std::uint32_t> &clut);
void write_state(const std::vector<std::uint32_t> &vram, std::uint32_t scale, const std::vector<std::uint32_t> &clut);
bool display(const DisplaySource &src, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
bool display_async(const DisplaySource &src, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
bool attach_surface(const SurfaceTarget &target);
void resize_surface(std::uint32_t width, std::uint32_t height);
bool has_surface();
bool present(const DisplaySource &src);
// The last presented source again, without advancing the interlaced fields.
bool present_again();
// The last presented picture at the internal resolution, without antialiasing or overlay.
bool capture(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
double busy_ms();
void stats();

}
