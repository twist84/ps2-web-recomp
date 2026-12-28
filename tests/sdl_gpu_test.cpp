#include "gs/gpu/gpu.hpp"
#include "ps2/system.hpp"
#include "ps2/video.hpp"
#include <SDL3/SDL.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif
#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <cstring>

int unavailable()
{
    const char *required = std::getenv("PS2_REQUIRE_SDL_GPU");
#ifdef __EMSCRIPTEN__
    (void)required;
    return 1;
#else
    return required && std::atoi(required) ? 1 : 77;
#endif
}

// Rotate the destinations on each pass. A stale page must not pass simply
// because the same data was uploaded before it entered the texture cache.
bool check_texture_uploads()
{
    namespace gpu = ps2::gs::gpu;
    constexpr unsigned pages = 16;
    constexpr unsigned words = 64 * 32;
    std::vector<std::uint32_t> image(words), result(pages * words);
    gpu::test_start_cache_near_wrap();
    const auto start = gpu::test_upload_batches();
    ps2::gs::State state{};
    state.trxreg = (32ull << 32) | 64;
    for (unsigned pass = 0; pass < 3; ++pass)
    {
        for (unsigned page = 0; page < pages; ++page)
        {
            state.bitbltbuf = (1ull << 48) | (static_cast<std::uint64_t>(page * 32) << 32);
            std::fill(image.begin(), image.end(), 0x80001000u + (page + pass) % pages);
            gpu::image_begin(state);
            gpu::image_data(reinterpret_cast<const std::uint8_t *>(image.data()), words * 4);
        }
        gpu::download(reinterpret_cast<std::uint8_t *>(result.data()), 0, pages * words * 4);
        // The first use stays in the arena, the second inserts all textures
        // across the wrap, and the third reuses them without new cache writes.
        if (gpu::test_cache_entries() != (pass ? pages : 0) ||
            gpu::test_upload_batches() - start != pass + 1)
        {
            std::fprintf(stderr, "Unexpected cache occupancy or staging count on pass %u\n", pass);
            return false;
        }
        for (unsigned i = 0; i < result.size(); ++i)
        {
            const unsigned expected = 0x80001000u + (i / words + pass) % pages;
            if (result[i] != expected)
            {
                std::fprintf(stderr, "Texture upload pass %u word %u: %08x vs %08x\n", pass, i, result[i], expected);
                return false;
            }
        }
    }
    return true;
}

bool check_deferred_downloads()
{
    namespace gpu = ps2::gs::gpu;
    constexpr std::uint32_t guard = 0xfeedfaceu;
    std::vector<std::uint32_t> result(130, guard);
    auto *memory = reinterpret_cast<std::uint8_t *>(result.data());
    // Page zero holds texture 2 from the last upload pass. Capture it and
    // overwrite the source before asking the CPU to consume the snapshot.
    if (!gpu::download_async(memory, 4, 256, 10))
    {
        return false;
    }
    ps2::gs::State state{};
    state.bitbltbuf = 1ull << 48;
    state.trxreg = (32ull << 32) | 64;
    std::vector<std::uint32_t> image(64 * 32, 0x80123456u);
    gpu::image_begin(state);
    gpu::image_data(reinterpret_cast<const std::uint8_t *>(image.data()), image.size() * 4);
    gpu::flush();
    if (gpu::finish_download(11) ||
        !std::all_of(result.begin(), result.end(), [=](auto word) { return word == guard; }) ||
        !gpu::finish_download(10) || gpu::finish_download(10) ||
        result.front() != guard || result[65] != guard ||
        !std::all_of(result.begin() + 1, result.begin() + 65, [](auto word) { return word == 0x80001002u; }))
    {
        std::fprintf(stderr, "Deferred download did not preserve its source snapshot\\n");
        return false;
    }
    // A superseded request must never publish into the abandoned destination.
    std::fill(result.begin(), result.end(), guard);
    if (!gpu::download_async(memory, 4, 256, 12) ||
        !gpu::download_async(memory, 260, 256, 13) ||
        gpu::finish_download(12) || !gpu::finish_download(13) ||
        !std::all_of(result.begin(), result.begin() + 65, [=](auto word) { return word == guard; }) ||
        !std::all_of(result.begin() + 65, result.end() - 1, [](auto word) { return word == 0x80123456u; }) ||
        result.back() != guard)
    {
        std::fprintf(stderr, "Superseded download corrupted the destination\\n");
        return false;
    }
    return true;
}

bool check_async_display(unsigned scale)
{
    namespace gpu = ps2::gs::gpu;
    const gpu::DisplaySource first{0, 1, 0, 0, 0, 16, 12, false};
    const gpu::DisplaySource second{32, 1, 0, 0, 0, 9, 7, false};
    std::vector<std::uint32_t> expected_first, expected_second;
    std::uint32_t width = 0, height = 0;
    if (!gpu::display(first, expected_first, width, height) ||
        !gpu::display(second, expected_second, width, height))
    {
        return false;
    }

    std::vector<std::uint32_t> pixels{0xfeedfaceu};
    width = height = 0;
    if (gpu::display_async(first, pixels, width, height) || width || height ||
        pixels != std::vector<std::uint32_t>{0xfeedfaceu})
    {
        std::fprintf(stderr, "Initial async display published before submission\\n");
        return false;
    }

    gpu::wait_idle();
    if (!gpu::display_async(second, pixels, width, height) ||
        width != first.width * scale || height != first.height * scale || pixels != expected_first)
    {
        std::fprintf(stderr, "Async display lost the first frame\\n");
        return false;
    }

    gpu::wait_idle();
    if (!gpu::display_async(first, pixels, width, height) ||
        width != second.width * scale || height != second.height * scale || pixels != expected_second)
    {
        std::fprintf(stderr, "Async display lost the resized frame\\n");
        return false;
    }

    // Restoring state must invalidate the outstanding first-frame copy.
    std::vector<std::uint32_t> restored(ps2::gs::kMemorySize / 4, 0x00112233u);
    gpu::write_state(restored, 1, {});
    if (gpu::display_async(second, pixels, width, height) || pixels != expected_second)
    {
        std::fprintf(stderr, "State restore published an abandoned frame\\n");
        return false;
    }

    gpu::wait_idle();
    if (!gpu::display_async(first, pixels, width, height) ||
        width != second.width * scale || height != second.height * scale ||
        !std::all_of(pixels.begin(), pixels.end(), [](auto word) { return word == 0xff112233u; }))
    {
        std::fprintf(stderr, "Async display did not recover after state restore\\n");
        return false;
    }

    gpu::discard_download();
    return true;
}

static int run_tests(int argc)
{
    namespace gpu = ps2::gs::gpu;
    if (!gpu::test_present_mode_policy())
    {
        std::fprintf(stderr, "SDL_GPU presentation mode selection failed\n");
        return 1;
    }
    // SDL requires its video subsystem even for compute-only GPU devices.
    if (!SDL_Init(SDL_INIT_VIDEO))
    {
        std::fprintf(stderr, "%s\n", SDL_GetError());
        return unavailable();
    }
    std::atexit(SDL_Quit);
    if (!SDL_GPUSupportsShaderFormats(SDL_GPU_SHADERFORMAT_WGSL, "webgpu"))
    {
        std::fprintf(stderr, "SDL WebGPU unavailable: %s\n", SDL_GetError());
        return unavailable();
    }
    ps2::gs::init();
    if (gpu::mode() != gpu::Mode::primary)
    {
        return 1;
    }

    const char *profile = std::getenv("PS2_SDL_GPU_PROFILE");
    const bool profiling = profile && std::atoi(profile) != 0;
    const double host_before = gpu::host_api_ms();
    if ((profiling && host_before < 0.0) || (!profiling && host_before != -1.0))
    {
        std::fprintf(stderr, "SDL_GPU host profiling availability mismatch\n");
        return 1;
    }

    if (!gpu::test_upload_staging_reuse())
    {
        std::fprintf(stderr, "SDL_GPU upload staging reuse or snapshot preservation failed\n");
        return 1;
    }

    if (!gpu::test_upload_group_planner())
    {
        std::fprintf(stderr, "GPU upload group planner regression failed\n");
        return 1;
    }
    if (!gpu::test_decode_coalescing())
    {
        std::fprintf(stderr, "SDL_GPU decode coalescing parity failed\n");
        return 1;
    }

    if (!gpu::test_scale2x_decode())
    {
        std::fprintf(stderr, "SDL_GPU Scale2x decode parity failed\n");
        return 1;
    }
    if (!check_texture_uploads() || !check_deferred_downloads())
    {
        return 1;
    }
    if (!gpu::test_pre_dispatch_reordering())
    {
        std::fprintf(stderr, "SDL_GPU upload/CLUT reordering parity failed\n");
        return 1;
    }
    if (!gpu::test_fused_readbacks())
    {
        std::fprintf(stderr, "SDL_GPU fused readback parity failed\n");
        return 1;
    }
    if (!gpu::test_uniform_batch_payloads())
    {
        std::fprintf(stderr, "SDL_GPU uniform batch payload regression failed\n");
        return 1;
    }
    if (!gpu::test_compact_uniforms_and_data_growth())
    {
        std::fprintf(stderr, "SDL_GPU compact uniform or command-data growth failed\n");
        return 1;
    }
    const double host_after = gpu::host_api_ms();
    if ((profiling && (host_after < host_before || host_after <= 0.0)) ||
        (!profiling && host_after != -1.0))
    {
        std::fprintf(stderr, "SDL_GPU host timing accumulation mismatch\n");
        return 1;
    }
    const char *setting = std::getenv("PS2_SCALE");
    const unsigned scale = setting ? std::clamp(std::atoi(setting), 1, 3) : 1;
    constexpr std::uint32_t color = 0x00345678;
    std::vector<std::uint32_t> vram(ps2::gs::kMemorySize / 4, color);
    vram[0] = 0x00123456;
    // Place the second field on another GS page and mark a separate transfer range.
    std::fill_n(vram.begin() + 2048, 2048, 0x00224466u);
    for (unsigned i = 0; i < 64; ++i)
    {
        vram[4096 + i] = 0x10203040u + i;
    }
    std::uint32_t abandoned = 0;
    if (!gpu::download_async(reinterpret_cast<std::uint8_t *>(&abandoned), 0, 4, 14))
    {
        return 1;
    }
    gpu::write_state(vram, 1, {});
    if (gpu::finish_download(14) || abandoned != 0)
    {
        std::fprintf(stderr, "Loading VRAM retained a pending download\n");
        return 1;
    }
    std::vector<std::uint32_t> copy(4096 + 65, 0xfeedfaceu);
    gpu::download(reinterpret_cast<std::uint8_t *>(copy.data()), 4096 * 4, 64 * 4);
    if (copy[4095] != 0xfeedfaceu || copy.back() != 0xfeedfaceu ||
        !std::equal(copy.begin() + 4096, copy.end() - 1, vram.begin() + 4096))
    {
        std::fprintf(stderr, "Partial VRAM download mismatch at %ux\n", scale);
        return 1;
    }
    std::vector<std::uint32_t> pixels;
    std::uint32_t width = 0, height = 0;
    gpu::DisplaySource src{0, 1, 0, 0, 0, 16, 12, false};
    if (!gpu::display(src, pixels, width, height) || width != 16 * scale || height != 12 * scale)
    {
        std::fprintf(stderr, "SDL WebGPU display dimensions mismatch\n");
        return 1;
    }
    for (unsigned pass = 0; pass < 3; ++pass)
    {
        src.halved = pass != 0;
        src.fbp = pass == 2 ? 32 : 0;
        if (pass && !gpu::test_blit(src, height, pixels))
        {
            std::fprintf(stderr, "SDL WebGPU texture readback failed\n");
            return 1;
        }
        const unsigned stride = pass ? 64 : width;
        const unsigned left = (stride - width) / 2;
        for (unsigned y = 0; y < height; ++y)
        {
            for (unsigned x = 0; x < stride; ++x)
            {
                std::uint32_t expected = 0xff000000;
                if (x >= left && x < left + width)
                {
                    const bool corner = x - left < scale && y < (pass ? 2 : 1) * scale;
                    expected |= corner ? vram[0] : color;
                    if (pass == 2)
                    {
                        const char* no_blend = std::getenv("PS2_NO_DEINTERLACE");
                        expected = no_blend && std::strcmp(no_blend, "0") != 0 ? 0xff224466u :
                                   (corner ? 0xff1a3c5eu : 0xff2b4d6fu);
                    }
                }
                if (pixels.at(y * stride + x) != expected)
                {
                    std::fprintf(stderr, "SDL WebGPU pass %u mismatch at (%u, %u): %08x vs %08x\n",
                                 pass, x, y, pixels[y * stride + x], expected);
                    return 1;
                }
            }
        }
    }
    if (!check_async_display(scale))
    {
        return 1;
    }
    // The display-only AA flag must not change a uniform progressive image.
    // Exercise the real blit shader with both flag values at each scale.
    std::fill(vram.begin(), vram.end(), color);
    gpu::write_state(vram, 1, {});
    src.fbp = 0;
    src.halved = false;
    std::vector<std::uint32_t> aa_off, aa_on;
    ps2::set_video_options(0);
    const bool plain = gpu::test_blit(src, height, aa_off);
    ps2::set_video_options(1);
    const bool smooth = gpu::test_blit(src, height, aa_on);
    ps2::set_video_options(0);
    if (!plain || !smooth || aa_off != aa_on ||
        std::none_of(aa_on.begin(), aa_on.end(), [=](auto pixel) { return pixel == (0xff000000u | color); }))
    {
        std::fprintf(stderr, "SDL_GPU antialiasing flat-image parity failed\n");
        return 1;
    }
    // An overlay darkens a box around its set bits and leaves the rest alone.
    // At this size it is drawn 1:1, 13 pixels from the corner of the picture.
    ps2::Overlay mark;
    mark.width = mark.height = 2;
    mark.bits[0] = 1u;
    mark.bits[ps2::kOverlayWidth / 32] = 2u;
    ps2::set_overlay(mark);
    std::vector<std::uint32_t> marked;
    bool overlay_ok = gpu::test_blit(src, 24, marked) && marked.size() == 64 * 24;
    ps2::set_overlay({});
    for (int y = 0; overlay_ok && y < 24; ++y)
    {
        for (int x = 0; x < 32; ++x)
        {
            const int px = x - 13, py = y - 13;
            const bool box = px >= -5 && px < 7 && py >= -5 && py < 7;
            const bool set = (px == 0 && py == 0) || (px == 1 && py == 1);
            const auto actual = marked[y * 64 + 16 + x];
            const auto expected = 0xff000000u | (set ? 0xffffffu : color);
            if (box && !set)
            {
                for (int shift = 0; shift < 24; shift += 8)
                {
                    const int dark = static_cast<int>((color >> shift) & 0xffu) / 4;
                    overlay_ok = overlay_ok && std::abs(static_cast<int>((actual >> shift) & 0xffu) - dark) <= 1;
                }
            }
            else { overlay_ok = overlay_ok && actual == expected; }
        }
    }
    if (!overlay_ok)
    {
        std::fprintf(stderr, "SDL_GPU overlay mismatch\n");
        return 1;
    }
    // The queued display registers carry CRT mode and PAL state, rather
    // than reading timing state again on the render thread.
    ps2::gs::DisplayRegs regs{};
    const auto disp = [](std::uint32_t rows, std::uint32_t dy, std::uint32_t magv = 1)
    {
        return (std::uint64_t(rows - 1) << 44) | (std::uint64_t(dy) << 12) |
               (std::uint64_t(magv - 1) << 27);
    };
    regs.crt_mode = 0x50u;
    if (ps2::gs::display_height(regs, disp(448, 100)) != 448 ||
        ps2::gs::display_height(regs, disp(600, 100), true) != 480 ||
        ps2::gs::display_height(regs, disp(448, 100, 2)) != 224)
    {
        std::fprintf(stderr, "480p scanout height mismatch\n");
        return 1;
    }
    regs.smode2 = 1;
    if (ps2::gs::display_height(regs, disp(448, 100)) != 0)
    {
        std::fprintf(stderr, "Interlaced 480p was not rejected\n");
        return 1;
    }
    regs.crt_mode = 0;
    regs.smode2 = 0;
    if (ps2::gs::display_height(regs, disp(448, 25)) != 240 ||
        ps2::gs::display_height(regs, disp(448, 25), true) != 448)
    {
        std::fprintf(stderr, "NTSC scanout height mismatch\n");
        return 1;
    }
    regs.pal = true;
    if (ps2::gs::display_height(regs, disp(448, 36)) != 288)
    {
        std::fprintf(stderr, "PAL scanout height mismatch\n");
        return 1;
    }
    // Uniform image: validate the actual viewport at all four aspect ratios.
    const bool saved_wide = ps2::g_options.widescreen;
    const int saved_units = ps2::g_options.wide_units;
    bool aspect_ok = true;
    for (const int units : {12, 16, 21, 32})
    {
        ps2::g_options.widescreen = units != 12;
        ps2::g_options.wide_units = units;
        std::vector<std::uint32_t> aspect_pixels;
        if (!gpu::test_blit(src, 18, aspect_pixels) || aspect_pixels.size() != 64 * 18)
        {
            aspect_ok = false;
            break;
        }
        const int left = (64 - 2 * units) / 2;
        for (int x = 0; x < 64; ++x)
        {
            const auto expected = x >= left && x < 64 - left ? (0xff000000u | color) : 0xff000000u;
            aspect_ok = aspect_ok && aspect_pixels[9 * 64 + x] == expected;
        }
    }
    ps2::g_options.widescreen = saved_wide;
    ps2::g_options.wide_units = saved_units;
    if (!aspect_ok)
    {
        std::fprintf(stderr, "SDL_GPU aspect viewport mismatch\n");
        return 1;
    }
#ifndef __EMSCRIPTEN__
    if (argc > 1)
    {
        SDL_Window *window = SDL_CreateWindow("SDL_GPU presentation test", 320, 240, SDL_WINDOW_RESIZABLE);
        if (!window)
        {
            std::fprintf(stderr, "%s\n", SDL_GetError());
            return unavailable();
        }
        bool ok = gpu::attach_sdl_window(window) && gpu::has_surface();
        if (ok)
        {
            const char *requested = std::getenv("PS2_SDL_GPU_PRESENT_MODE");
            const char *selected = gpu::test_present_mode_name();
            std::fprintf(stderr, "SDL_GPU present mode: %s\n", selected);
            if (requested && std::strcmp(requested, "auto") != 0 &&
                std::strcmp(requested, selected) != 0 && std::strcmp(selected, "vsync") != 0)
            {
                std::fprintf(stderr, "Unexpected SDL_GPU presentation mode\n");
                ok = false;
            }
            const gpu::DisplaySource progressive{0, 1, 0, 0, 0, 13, 9, false};
            const auto check_repeat = [&]
            {
                // Showing an interlaced frame again must not advance its fields,
                // here two pages of different colors.
                std::fill(vram.begin() + 32 * 64, vram.end(), 0x123456u);
                gpu::write_state(vram, 1, {});
                std::vector<std::uint32_t> before, after;
                std::uint32_t w = 0, h = 0;
                const auto presented = gpu::test_presented_frames();
                return gpu::present({0, 1, 0, 0, 0, 13, 18, true}) && gpu::present({32, 1, 0, 0, 0, 13, 18, true}) &&
                       gpu::capture(before, w, h) && w >= 13 && h >= 18 && gpu::present_again() && gpu::present_again() &&
                       gpu::capture(after, w, h) && before == after && gpu::test_presented_frames() == presented + 4;
            };
            const auto present_frame = [&]
            {
                SDL_PumpEvents();
                const auto before = gpu::test_presented_frames();
                if (!gpu::present(progressive)) { return false; }
                gpu::wait_idle();
                return gpu::test_presented_frames() > before;
            };
            ok = ok && present_frame() && check_repeat() && SDL_SetWindowSize(window, 480, 270) &&
                 SDL_SyncWindow(window);
            int actual_w = 0, actual_h = 0;
            ok = ok && SDL_GetWindowSize(window, &actual_w, &actual_h) &&
                 actual_w == 480 && actual_h == 270 && present_frame();
            // Repeated submissions without explicit idle waits exercise driver retirement.
            if (ok && (!requested || std::strcmp(requested, "auto") == 0))
            {
                const auto before = gpu::test_presented_frames();
                for (unsigned frame = 0; frame < 64 && ok; ++frame)
                {
                    SDL_PumpEvents();
                    ok = gpu::present(progressive);
                }
                gpu::wait_idle();
                ok = ok && gpu::test_presented_frames() == before + 64;
            }
            // Exercise transitions only once, in the default presentation policy.
            if (ok && (!requested || std::strcmp(requested, "auto") == 0))
            {
                ok = SDL_SetWindowFullscreen(window, true) && SDL_SyncWindow(window) &&
                     (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) && present_frame() &&
                     SDL_SetWindowFullscreen(window, false) && SDL_SyncWindow(window) &&
                     !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) && present_frame();
                if (ok)
                {
                    const auto before = gpu::test_presented_frames();
                    ok = SDL_HideWindow(window) && SDL_SyncWindow(window) &&
                         gpu::present(progressive) && gpu::test_presented_frames() == before &&
                         SDL_ShowWindow(window) && SDL_SyncWindow(window) && present_frame();
                }
            }
            if (ok)
            {
                ok = gpu::present({0, 1, 0, 0, 0, 13, 18, true});
                gpu::wait_idle();
            }
        }
        gpu::shutdown_sdl_gpu();
        SDL_DestroyWindow(window);
        if (!ok || gpu::has_surface())
        {
            std::fprintf(stderr, "SDL swapchain test failed: %s\n", SDL_GetError());
            return 1;
        }
    }
#else
    (void)argc;
#ifdef PS2_SDL_GPU_WEB_PRESENT_TEST
    auto *window = SDL_CreateWindow("SDL_GPU browser presentation", 320, 240, 0);
    if (!window || !SDL_SetWindowSize(window, 320, 240) || !gpu::attach_sdl_window(window))
    {
        std::fprintf(stderr, "SDL_GPU browser canvas claim failed: %s\n", SDL_GetError());
        return 1;
    }
    for (int pass = 0; pass < 2; ++pass)
    {
        const int w = pass ? 480 : 320, h = pass ? 270 : 240;
        if (!SDL_SetWindowSize(window, w, h))
        {
            return 1;
        }
        SDL_PumpEvents();
        int actual_w = 0, actual_h = 0;
        if (!SDL_GetWindowSizeInPixels(window, &actual_w, &actual_h) ||
            actual_w != w || actual_h != h)
        {
            return 1;
        }
        std::fprintf(stderr, "SDL_GPU browser presenting at %dx%d\n", actual_w, actual_h);
        // Submit well beyond the WebGPU backend's in-flight frame limit
        // without manually waiting between frames. The presentation path must
        // apply back-pressure itself rather than silently dropping frames or
        // building an unbounded queue of compute-only submissions.
        gpu::wait_idle();
        if (pass == 0)
        {
            // Saturate the browser driver's in-flight command-buffer queue
            // with compute-only work before any presentation fence exists.
            ps2::gs::State transfer{};
            transfer.bitbltbuf = (8ull << 16) | (256ull << 32) | (8ull << 48);
            transfer.trxreg = (512ull << 32) | 512ull;
            for (unsigned submission = 0; submission < 8; ++submission)
            {
                gpu::local_copy(transfer);
                gpu::flush();
            }
        }
        const auto idle_fallbacks_before = gpu::test_backpressure_idle_fallbacks();
        const auto before = gpu::test_presented_frames();
        const auto waits_before = gpu::backpressure_waits();
        for (unsigned frame = 0; frame < 64; ++frame)
        {
            SDL_PumpEvents();
            if (!gpu::present({0, 1, 0, 0, 0, 13, 9, false}))
            {
                std::fprintf(stderr, "SDL_GPU browser presentation failed at stress frame %u: %s\n",
                             frame, SDL_GetError());
                return 1;
            }
        }
        gpu::wait_idle();
        if (gpu::test_presented_frames() != before + 64 || gpu::backpressure_waits() == waits_before ||
            gpu::test_backpressure_idle_fallbacks() != idle_fallbacks_before)
        {
            std::fprintf(stderr, "SDL_GPU browser back-pressure stress submitted %llu of 64 frames\n",
                         static_cast<unsigned long long>(gpu::test_presented_frames() - before));
            return 1;
        }
        // Copy mode never presents, so submitting alone must retire old fences.
        ps2::gs::State copy{};
        copy.bitbltbuf = (8ull << 16) | (256ull << 32) | (8ull << 48);
        copy.trxreg = (64ull << 32) | 64ull;
        gpu::local_copy(copy);
        gpu::flush();
        if (gpu::test_tracked_submissions() != 1)
        {
            std::fprintf(stderr, "SDL_GPU browser kept %zu submission fences after going idle\n",
                         gpu::test_tracked_submissions());
            return 1;
        }
    }
    std::fprintf(stderr, "SDL_GPU browser presentation submissions complete; releasing device\n");
    gpu::shutdown_sdl_gpu();
    SDL_DestroyWindow(window);
    std::fprintf(stderr, "SDL_GPU browser presentation and resize passed\n");
#else
    gpu::shutdown_sdl_gpu();
    std::fprintf(stderr, "SDL_GPU browser offscreen regressions passed\n");
#endif
#endif
    return 0;
}

int main(int argc, char **)
{
    const int result = run_tests(argc);
#ifdef __EMSCRIPTEN__
    EM_ASM({ console.log("SDL_GPU_BROWSER_RESULT=" + $0); }, result);
#endif
    return result;
}
