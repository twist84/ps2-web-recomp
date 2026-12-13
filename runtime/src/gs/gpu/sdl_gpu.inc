// Included in gpu.cpp's private namespace to share its GS command stream.
SDL_GPUDevice *g_device = nullptr;
SDL_Window *g_window = nullptr;
SDL_GPUPresentMode g_present_mode = SDL_GPU_PRESENTMODE_VSYNC;
SDL_GPUGraphicsPipeline *g_blit = nullptr;
SDL_GPUBuffer *g_tables = nullptr, *g_data = nullptr, *g_vram = nullptr;
SDL_GPUBuffer *g_clut = nullptr, *g_scratch = nullptr, *g_decoded = nullptr;
SDL_GPUComputePipeline *g_pipelines[kPipelines] = {};
Uint32 g_data_size = 0;
Uint64 g_data_growths = 0;
constexpr Uint32 kGeometricDataLimit = 64u << 20;
constexpr Uint32 kInitialDataSize = 1u << 20;

// Retain ordinary GS uploads, but do not pin save-state-sized allocations.
constexpr Uint32 kRetainedUploadLimit = 4u << 20;
SDL_GPUTransferBuffer *g_upload_staging = nullptr;
Uint32 g_upload_capacity = 0;
Uint64 g_upload_allocations = 0, g_upload_reuses = 0, g_upload_transients = 0;

// SDL_GPU exposes fences but no timestamp queries. Time host calls only.
struct s_host_metric
{
    Uint64 calls = 0;
    Uint64 elapsed_ns = 0;
    Uint64 peak_ns = 0;
    Uint64 bytes = 0;

    void record(Uint64 start, Uint32 size = 0)
    {
        if (start)
        {
            const Uint64 elapsed = SDL_GetTicksNS() - start;
            ++calls;
            elapsed_ns += elapsed;
            peak_ns = std::max(peak_ns, elapsed);
            bytes += size;
        }
    }

    void print(const char *name) const
    {
        if (calls)
        {
            std::fprintf(stderr, "[sdl-gpu] host %s: %llu calls, %.3f ms total, %.3f ms mean, %.3f ms peak",
                         name, static_cast<unsigned long long>(calls), elapsed_ns / 1e6,
                         elapsed_ns / (1e6 * calls), peak_ns / 1e6);
            if (bytes)
            {
                std::fprintf(stderr, ", %.2f MiB", bytes / 1048576.0);
            }
            std::fputc('\n', stderr);
        }
    }
};

bool g_host_profile = false;
s_host_metric g_upload_time, g_readback_time, g_acquire_time, g_present_time;
Uint64 g_presented_frames = 0, g_skipped_frames = 0, g_acquire_failures = 0, g_backpressure_waits = 0;
Uint64 g_backpressure_idle_fallbacks = 0;
std::deque<SDL_GPUFence *> g_submission_fences;
bool g_coalesce_decodes = false;
Uint64 g_compute_passes = 0, g_coalesced_dispatches = 0;
Uint64 g_uniform_bytes = 0;
Uint64 g_readback_submits = 0, g_fused_readbacks = 0;

Uint64 host_start()
{
    return g_host_profile ? SDL_GetTicksNS() : 0;
}

struct s_readback
{
    SDL_GPUTransferBuffer *buffer = nullptr;
    SDL_GPUFence *fence = nullptr;
    Uint32 capacity = 0;
    Uint32 bytes = 0;
    Uint32 serial = 0;
    void *destination = nullptr;
};

s_readback g_sync_readback, g_vram_readback;

struct s_display_readback
{
    s_readback request;
    Uint64 order = 0;
    Uint32 width = 0, height = 0;
};

s_display_readback g_display_readbacks[3];
Uint64 g_display_order = 0;

void release_readback(s_readback &request)
{
    // SDL defers resource destruction until submitted work has completed.
    if (request.fence)
    {
        SDL_ReleaseGPUFence(g_device, request.fence);
    }
    if (request.buffer)
    {
        SDL_ReleaseGPUTransferBuffer(g_device, request.buffer);
    }
    request = {};
}

void discard_display_readbacks()
{
    for (auto &slot : g_display_readbacks)
    {
        release_readback(slot.request);
        slot = {};
    }
    g_display_order = 0;
    g_have_previous = false;
}

void release_sdl_gpu()
{
    discard_display_readbacks();
    for (auto *fence : g_submission_fences)
    {
        SDL_ReleaseGPUFence(g_device, fence);
    }
    g_submission_fences.clear();
    release_readback(g_sync_readback);
    release_readback(g_vram_readback);
    if (g_upload_staging)
    {
        SDL_ReleaseGPUTransferBuffer(g_device, g_upload_staging);
        g_upload_staging = nullptr;
        g_upload_capacity = 0;
    }
    if (g_window)
    {
        SDL_ReleaseGPUGraphicsPipeline(g_device, g_blit);
        SDL_ReleaseWindowFromGPUDevice(g_device, g_window);
        g_window = nullptr;
        g_blit = nullptr;
    }
    for (auto *pipeline : g_pipelines)
    {
        if (pipeline)
        {
            SDL_ReleaseGPUComputePipeline(g_device, pipeline);
        }
    }
    for (auto *buffer : {g_tables, g_data, g_cache, g_vram, g_clut, g_scratch, g_decoded})
    {
        if (buffer)
        {
            SDL_ReleaseGPUBuffer(g_device, buffer);
        }
    }
    SDL_DestroyGPUDevice(g_device);
    g_upload_time.print("upload staging");
    g_readback_time.print("readback completion");
    g_acquire_time.print("swapchain acquire");
    g_present_time.print("present submit");
    if (g_host_profile)
    {
        std::fprintf(stderr, "[sdl-gpu] upload staging: %llu retained allocations, %llu reuses, %llu transient allocations\n",
                     static_cast<unsigned long long>(g_upload_allocations),
                     static_cast<unsigned long long>(g_upload_reuses),
                     static_cast<unsigned long long>(g_upload_transients));
        std::fprintf(stderr, "[sdl-gpu] compute: %llu passes, %llu coalesced dispatches\n",
                     static_cast<unsigned long long>(g_compute_passes),
                     static_cast<unsigned long long>(g_coalesced_dispatches));
        std::fprintf(stderr, "[sdl-gpu] pre-operation grouping: %llu independent operations moved\n",
                     static_cast<unsigned long long>(g_reordered_pre_ops));
        std::fprintf(stderr, "[sdl-gpu] batched texture decodes: %llu dispatches avoided\n",
                     static_cast<unsigned long long>(g_batched_decode_jobs));
        std::fprintf(stderr, "[sdl-gpu] command data: %llu growths, %u bytes capacity, %llu uniform payload bytes\n",
                     static_cast<unsigned long long>(g_data_growths), g_data_size,
                     static_cast<unsigned long long>(g_uniform_bytes));
        std::fprintf(stderr, "[sdl-gpu] readbacks: %llu submissions, %llu fused with pending compute\n",
                     static_cast<unsigned long long>(g_readback_submits),
                     static_cast<unsigned long long>(g_fused_readbacks));
        std::fprintf(stderr, "[sdl-gpu] presentation: %llu submitted, %llu skipped, %llu acquisition failures, %llu backpressure waits\n",
                     static_cast<unsigned long long>(g_presented_frames),
                     static_cast<unsigned long long>(g_skipped_frames),
                     static_cast<unsigned long long>(g_acquire_failures),
                     static_cast<unsigned long long>(g_backpressure_waits));
    }
    g_device = nullptr;
}

// Once rendering starts, the sole authoritative copy of VRAM is on the GPU.
void check_gpu(bool ok)
{
    if (!ok)
    {
        std::fprintf(stderr, "[gpu] SDL_GPU command failed: %s\n", SDL_GetError());
        std::abort();
    }
}


void reap_submission_fences()
{
    while (!g_submission_fences.empty() && SDL_QueryGPUFence(g_device, g_submission_fences.front()))
    {
        SDL_ReleaseGPUFence(g_device, g_submission_fences.front());
        g_submission_fences.pop_front();
    }
}

void wait_for_submission_capacity()
{
    reap_submission_fences();
    if (g_submission_fences.empty())
    {
        // Readbacks use their own lifetime fences and are not in this FIFO.
        ++g_backpressure_idle_fallbacks;
        check_gpu(SDL_WaitForGPUIdle(g_device));
        return;
    }

    // GPU submissions are ordered. Retiring the oldest tracked submission
    // also retires earlier work, freeing one in-flight slot without draining
    // newer submissions.
    auto *fence = g_submission_fences.front();
    check_gpu(SDL_WaitForGPUFences(g_device, true, &fence, 1));
    SDL_ReleaseGPUFence(g_device, fence);
    g_submission_fences.pop_front();
    reap_submission_fences();
}

void submit_tracked(SDL_GPUCommandBuffer *cmd)
{
#ifdef __EMSCRIPTEN__
    auto *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    check_gpu(fence != nullptr);
    g_submission_fences.push_back(fence);
#else
    check_gpu(SDL_SubmitGPUCommandBuffer(cmd));
#endif
}

SDL_GPUBuffer *make_buffer(Uint32 bytes, bool writable = false, SDL_GPUBufferUsageFlags extra = 0)
{
    SDL_GPUBufferCreateInfo info{};
    info.size = bytes;
    info.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | extra;
    if (writable)
    {
        info.usage |= SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
    }
    return SDL_CreateGPUBuffer(g_device, &info);
}

struct s_upload
{
    SDL_GPUBufferRegion region;
    const void *source;
};

std::vector<s_upload> g_pending_uploads;
#ifdef PS2_SDL_GPU_TEST
Uint64 g_upload_batches = 0;
#endif

SDL_GPUTransferBuffer *create_upload_staging(Uint32 bytes)
{
    SDL_GPUTransferBufferCreateInfo info{};
    info.size = bytes;
    info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    auto *buffer = SDL_CreateGPUTransferBuffer(g_device, &info);
    check_gpu(buffer != nullptr);
    return buffer;
}

SDL_GPUTransferBuffer *acquire_upload_staging(Uint32 bytes)
{
    if (bytes > kRetainedUploadLimit)
    {
        ++g_upload_transients;
        return create_upload_staging(bytes);
    }

    if (g_upload_capacity < bytes)
    {
        // Geometric growth prevents a succession of near-identical allocations.
        Uint32 capacity = std::max(g_upload_capacity, 64u << 10);
        for (; capacity < bytes; capacity *= 2)
        {
        }
        auto *replacement = create_upload_staging(capacity);
        if (g_upload_staging)
        {
            SDL_ReleaseGPUTransferBuffer(g_device, g_upload_staging);
        }
        g_upload_staging = replacement;
        g_upload_capacity = capacity;
        ++g_upload_allocations;
    }
    else
    {
        ++g_upload_reuses;
    }
    return g_upload_staging;
}

void encode_uploads(SDL_GPUCommandBuffer *cmd, const s_upload *uploads, std::size_t count)
{
    if (!count)
    {
        return;
    }
    const Uint64 start = host_start();
    Uint64 total = 0;
    for (std::size_t i = 0; i < count; ++i)
    {
        total += uploads[i].region.size;
    }
    check_gpu(total <= UINT32_MAX);
    const auto bytes = static_cast<Uint32>(total);
    auto *staging = acquire_upload_staging(bytes);
    // SDL cycles the transfer backing when prior commands still reference it.
    // Never cycle the destination: its untouched GS contents must survive.
    auto *mapped = static_cast<Uint8 *>(SDL_MapGPUTransferBuffer(g_device, staging, staging == g_upload_staging));
    check_gpu(mapped != nullptr);
    for (std::size_t i = 0; i < count; ++i)
    {
        std::memcpy(mapped, uploads[i].source, uploads[i].region.size);
        mapped += uploads[i].region.size;
    }
    SDL_UnmapGPUTransferBuffer(g_device, staging);
    auto *copy = SDL_BeginGPUCopyPass(cmd);
    check_gpu(copy != nullptr);
    SDL_GPUTransferBufferLocation location{staging, 0};
    for (std::size_t i = 0; i < count; ++i)
    {
        SDL_UploadToGPUBuffer(copy, &location, &uploads[i].region, false);
        location.offset += uploads[i].region.size;
    }
    SDL_EndGPUCopyPass(copy);
    if (staging != g_upload_staging)
    {
        SDL_ReleaseGPUTransferBuffer(g_device, staging);
    }
    g_upload_time.record(start, bytes);
#ifdef PS2_SDL_GPU_TEST
    ++g_upload_batches;
#endif
}

void write_buffer(SDL_GPUBuffer *buffer, Uint32 offset, const void *src, Uint32 bytes)
{
    if (!bytes)
    {
        return;
    }
    const s_upload upload{{buffer, offset, bytes}, src};
    if (buffer == g_cache)
    {
        // Cache storage is fixed and entries are pinned until this submit.
        // A ring wrap starts another range at offset zero.
        if (!g_pending_uploads.empty())
        {
            auto &last = g_pending_uploads.back().region;
            if (last.offset + last.size == offset)
            {
                last.size += bytes;
                return;
            }
        }
        g_pending_uploads.push_back(upload);
        return;
    }
    auto *cmd = SDL_AcquireGPUCommandBuffer(g_device);
    check_gpu(cmd != nullptr);
    encode_uploads(cmd, &upload, 1);
    submit_tracked(cmd);
}

void start_readbacks(s_readback &request, SDL_GPUCommandBuffer *cmd,
                     const SDL_GPUBufferRegion *regions, std::size_t count,
                     void *destination, Uint32 serial)
{
    Uint64 total = 0;
    for (std::size_t i = 0; i < count; ++i)
    {
        total += regions[i].size;
    }
    check_gpu(total && total <= UINT32_MAX);
    const auto bytes = static_cast<Uint32>(total);
    if (request.fence || request.capacity < bytes)
    {
        release_readback(request);
        SDL_GPUTransferBufferCreateInfo info{};
        info.size = bytes;
        info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        request.buffer = SDL_CreateGPUTransferBuffer(g_device, &info);
        check_gpu(request.buffer != nullptr);
        request.capacity = bytes;
    }
    SDL_GPUTransferBufferLocation location{request.buffer, 0};
    auto *copy = SDL_BeginGPUCopyPass(cmd);
    check_gpu(copy != nullptr);
    for (std::size_t i = 0; i < count; ++i)
    {
        SDL_DownloadFromGPUBuffer(copy, &regions[i], &location);
        location.offset += regions[i].size;
    }
    SDL_EndGPUCopyPass(copy);
    request.fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    check_gpu(request.fence != nullptr);
    ++g_readback_submits;
    request.bytes = bytes;
    request.destination = destination;
    request.serial = serial;
}

void start_readback(s_readback &request, SDL_GPUCommandBuffer *cmd, SDL_GPUBuffer *buffer,
                    Uint32 offset, Uint32 bytes, void *destination, Uint32 serial)
{
    const SDL_GPUBufferRegion region{buffer, offset, bytes};
    start_readbacks(request, cmd, &region, 1, destination, serial);
}

template<typename Consume>
void consume_readback_data(s_readback &request, Uint64 start, Consume consume)
{
    SDL_ReleaseGPUFence(g_device, request.fence);
    request.fence = nullptr;
    const void *mapped = SDL_MapGPUTransferBuffer(g_device, request.buffer, false);
    check_gpu(mapped != nullptr);
    consume(static_cast<const Uint8 *>(mapped));
    request.destination = nullptr;
    SDL_UnmapGPUTransferBuffer(g_device, request.buffer);
    g_readback_time.record(start, request.bytes);
}

void consume_readback(s_readback &request, Uint64 start)
{
    consume_readback_data(request, start, [&request](const Uint8 *mapped)
    {
        std::memcpy(request.destination, mapped, request.bytes);
    });
}

void complete_readback(s_readback &request)
{
    const Uint64 start = host_start();
    check_gpu(SDL_WaitForGPUFences(g_device, true, &request.fence, 1));
    consume_readback(request, start);
}

void encode_compute(SDL_GPUCommandBuffer *cmd);

SDL_GPUCommandBuffer *acquire_readback_commands()
{
    auto *cmd = SDL_AcquireGPUCommandBuffer(g_device);
    check_gpu(cmd != nullptr);
    if (!g_commands.empty())
    {
        encode_compute(cmd);
        ++g_fused_readbacks;
    }
    return cmd;
}

void read_back(SDL_GPUBuffer *buffer, Uint32 bytes, void *dst, Uint32 offset = 0)
{
    if (bytes)
    {
        auto *cmd = acquire_readback_commands();
        start_readback(g_sync_readback, cmd, buffer, offset, bytes, dst, 0);
        complete_readback(g_sync_readback);
    }
}

void read_state_buffers(std::vector<Uint32> &vram, std::vector<Uint32> &clut)
{
    const Uint32 vram_bytes = static_cast<Uint32>(vram.size() * sizeof(Uint32));
    const Uint32 clut_bytes = static_cast<Uint32>(clut.size() * sizeof(Uint32));
    const SDL_GPUBufferRegion regions[] = {
        {g_vram, 0, vram_bytes},
        {g_clut, g_clut_slot * kClutEntries * 4, clut_bytes}
    };
    auto *cmd = acquire_readback_commands();
    start_readbacks(g_sync_readback, cmd, regions, 2, nullptr, 0);
    const Uint64 start = host_start();
    check_gpu(SDL_WaitForGPUFences(g_device, true, &g_sync_readback.fence, 1));
    consume_readback_data(g_sync_readback, start, [&](const Uint8 *mapped)
    {
        std::memcpy(vram.data(), mapped, vram_bytes);
        std::memcpy(clut.data(), mapped + vram_bytes, clut_bytes);
    });
}

bool create_pipelines()
{
    // SDL_GPU has no specialization-constant API.
    std::string shader(kGsShader);
    constexpr char scale[] = "override SCALE: u32 = 1u;";
    const auto pos = shader.find(scale);
    if (pos == std::string::npos)
    {
        return SDL_SetError("Missing SCALE declaration in GS shader");
    }
    shader.replace(pos, sizeof(scale) - 1, "const SCALE: u32 = " + std::to_string(g_scale) + "u;");
    SDL_GPUComputePipelineCreateInfo info{};
    info.code = reinterpret_cast<const Uint8 *>(shader.c_str());
    info.code_size = shader.size();
    info.format = SDL_GPU_SHADERFORMAT_WGSL;
    info.num_readonly_storage_buffers = 3;
    info.num_readwrite_storage_buffers = 4;
    info.num_uniform_buffers = 1;
    info.threadcount_z = 1;
    for (int i = 0; i < kPipelines; ++i)
    {
        info.entrypoint = kEntryPoints[i];
        info.threadcount_y = i == kDisplay ? 8 : i == kRaster ? 16 : 1;
        info.threadcount_x = info.threadcount_y > 1 ? info.threadcount_y : i == kLoadClut ? 256 : 64;
        g_pipelines[i] = SDL_CreateGPUComputePipeline(g_device, &info);
        if (!g_pipelines[i])
        {
            return false;
        }
    }
    return true;
}

bool init_sdl_gpu(Mode mode)
{
    if (!(SDL_WasInit(SDL_INIT_VIDEO) & SDL_INIT_VIDEO) && !SDL_InitSubSystem(SDL_INIT_VIDEO))
    {
        std::fprintf(stderr, "[gpu] SDL video initialization failed: %s\n", SDL_GetError());
        return false;
    }
    const char *uniform_batch = std::getenv("PS2_SDL_GPU_BATCH_UNIFORMS");
    SDL_SetHint("PS2_SDL_GPU_BATCH_UNIFORMS", uniform_batch ? uniform_batch : "1");
    const auto properties = SDL_CreateProperties();
    if (!properties)
    {
        return false;
    }
    SDL_SetBooleanProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_WGSL_BOOLEAN, true);
    SDL_SetBooleanProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, false);
    SDL_SetBooleanProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_PREFERLOWPOWER_BOOLEAN,
                           std::getenv("PS2_GPU_LOW_POWER") != nullptr);
    SDL_SetStringProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_NAME_STRING, "webgpu");
    g_device = SDL_CreateGPUDeviceWithProperties(properties);
    SDL_DestroyProperties(properties);
    if (!g_device)
    {
        std::fprintf(stderr, "[gpu] SDL WebGPU driver unavailable: %s\n", SDL_GetError());
        return false;
    }
    const auto info = SDL_GetGPUDeviceProperties(g_device);
    const char *driver = SDL_GetGPUDeviceDriver(g_device);
    std::fprintf(stderr, "[gpu] SDL_GPU driver: %s; adapter: %s; driver info: %s\n",
                 driver ? driver : "unknown",
                 SDL_GetStringProperty(info, SDL_PROP_GPU_DEVICE_NAME_STRING, "unreported"),
                 SDL_GetStringProperty(info, SDL_PROP_GPU_DEVICE_DRIVER_INFO_STRING, "unreported"));
    std::vector<std::uint32_t> tables;
    swizzle_tables(tables);
    g_data_size = kInitialDataSize;
    g_data = make_buffer(g_data_size);
    g_tables = make_buffer(tables.size() * 4);
    g_cache = make_buffer(kCacheWords * 4);
    g_vram = make_buffer(kMemorySize * g_scale * g_scale, true);
    g_clut = make_buffer(kClutSlots * kClutEntries * 4, true);
    g_scratch = make_buffer((g_copy_words + 2 * g_field_words) * 4, true, SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ);
    g_decoded = make_buffer(kDecodedWords * 4, true);
    if (!g_data || !g_tables || !g_cache || !g_vram || !g_clut || !g_scratch || !g_decoded || !create_pipelines())
    {
        std::fprintf(stderr, "[gpu] SDL WebGPU initialization failed: %s\n", SDL_GetError());
        release_sdl_gpu();
        return false;
    }
    const char *profile = std::getenv("PS2_SDL_GPU_PROFILE");
    g_host_profile = profile && std::atoi(profile) != 0;
    const char *reorder = std::getenv("PS2_SDL_GPU_REORDER_PRE");
    g_reorder_pre = !reorder || std::atoi(reorder) != 0;
    const char *batch = std::getenv("PS2_SDL_GPU_BATCH_DECODES");
    g_batch_decodes = !batch || std::atoi(batch) != 0;
    const char *coalesce = std::getenv("PS2_SDL_GPU_COALESCE_DECODES");
    g_coalesce_decodes = coalesce && std::atoi(coalesce) != 0;
    std::atexit(shutdown_sdl_gpu);
    write_buffer(g_tables, 0, tables.data(), tables.size() * 4);
    g_cache_copy.assign(kCacheWords, 0);
    g_mode = mode;
    std::fprintf(stderr, "[gpu] SDL_GPU WebGPU compute\n");
    return true;
}

Uint32 next_data_capacity(Uint32 current, Uint32 required)
{
    if (required <= current)
    {
        return current;
    }
    // Avoid rounding exceptionally large uploads beyond device binding limits.
    if (required > kGeometricDataLimit)
    {
        return required;
    }
    Uint32 capacity = std::max(current, kInitialDataSize);
    for (; capacity < required; capacity *= 2)
    {
    }
    return capacity;
}

void ensure_data_capacity(Uint32 required)
{
    if (required > g_data_size)
    {
        const Uint32 capacity = next_data_capacity(g_data_size, required);
        auto *replacement = make_buffer(capacity);
        check_gpu(replacement != nullptr);
        SDL_ReleaseGPUBuffer(g_device, g_data);
        g_data = replacement;
        g_data_size = capacity;
        ++g_data_growths;
    }
}

void encode_compute(SDL_GPUCommandBuffer *cmd)
{
    if (g_commands.empty())
    {
        return;
    }
    check_gpu(g_arena.size() <= UINT32_MAX / 4);
    const Uint32 bytes = g_arena.size() * 4;
    ensure_data_capacity(bytes);
    if (bytes)
    {
        g_pending_uploads.push_back({{g_data, 0, bytes}, g_arena.data()});
    }
    SDL_GPUBuffer *inputs[] = {g_tables, g_data, g_cache};
    SDL_GPUStorageBufferReadWriteBinding outputs[4]{};
    outputs[0].buffer = g_vram;
    outputs[1].buffer = g_clut;
    outputs[2].buffer = g_scratch;
    outputs[3].buffer = g_decoded;
    // SDL's WebGPU backend reserves 1 MiB per uniform slot per command buffer.
    constexpr std::size_t max_dispatches = (1u << 20) / kParamStride;
    SDL_GPUCommandBuffer *last = cmd;
    SDL_GPUComputePass *pass = nullptr;
    Uint64 decode_end = 0;
    for (std::size_t i = 0; i < g_commands.size(); ++i)
    {
        if (i % max_dispatches == 0 && g_commands.size() - i > max_dispatches)
        {
            cmd = SDL_AcquireGPUCommandBuffer(g_device);
            check_gpu(cmd != nullptr);
        }
        if (i == 0)
        {
            // Upload before the first consumer, even when dispatches span buffers.
            encode_uploads(cmd, g_pending_uploads.data(), g_pending_uploads.size());
            g_pending_uploads.clear();
        }
        const auto &c = g_commands[i];
        const auto &params = g_param_records[c.param];
        // Decode reads VRAM/CLUT and writes only decoded[params[1]..+params[2]).
        // SDL does not guarantee ordered overlapping writes within a pass.
        // Only monotonically increasing, disjoint decode ranges can share one.
        const Uint64 end = static_cast<Uint64>(params[1]) + params[2];
        const bool decode = g_coalesce_decodes && !g_texture_upscale && c.pipeline == kDecode && !params[3] &&
                            params[2] && end <= kDecodedWords;
        if (pass && (!decode || params[1] < decode_end))
        {
            SDL_EndGPUComputePass(pass);
            pass = nullptr;
        }
        if (!pass)
        {
            pass = SDL_BeginGPUComputePass(cmd, nullptr, 0, outputs, 4);
            check_gpu(pass != nullptr);
            SDL_BindGPUComputePipeline(pass, g_pipelines[c.pipeline]);
            SDL_BindGPUComputeStorageBuffers(pass, 0, inputs, 3);
            ++g_compute_passes;
        }
        else
        {
            ++g_coalesced_dispatches;
        }
        SDL_PushGPUComputeUniformData(cmd, 0, params.data(), sizeof params);
        g_uniform_bytes += sizeof params;
        SDL_DispatchGPUCompute(pass, c.x, c.y, c.z);
        ++g_dispatches[c.pipeline];
        decode_end = end;
        if (!decode || (i + 1) % max_dispatches == 0 || i + 1 == g_commands.size())
        {
            SDL_EndGPUComputePass(pass);
            pass = nullptr;
        }
        if ((i + 1) % max_dispatches == 0 && cmd != last)
        {
            submit_tracked(cmd);
            ++g_submits;
            cmd = last;
        }
    }
    ++g_submits;
    g_commands.clear();
    g_command_info.clear();
    ++g_serial;
    g_param_records.clear();
    g_arena.clear();
    g_decoded_used = 0;
    g_clut_loads = 0;
}

void submit()
{
    if (!g_commands.empty())
    {
        auto *cmd = SDL_AcquireGPUCommandBuffer(g_device);
        check_gpu(cmd != nullptr);
        encode_compute(cmd);
        submit_tracked(cmd);
    }
}

SDL_GPUShader *create_blit_shader(SDL_GPUShaderStage stage)
{
    SDL_GPUShaderCreateInfo info{};
    info.code = reinterpret_cast<const Uint8 *>(kBlitShader);
    info.code_size = std::strlen(kBlitShader);
    info.format = SDL_GPU_SHADERFORMAT_WGSL;
    info.stage = stage;
    info.entrypoint = "vs";
    if (stage == SDL_GPU_SHADERSTAGE_FRAGMENT)
    {
        info.entrypoint = "fs";
        info.num_storage_buffers = 1;
        info.num_uniform_buffers = 1;
    }
    return SDL_CreateGPUShader(g_device, &info);
}

SDL_GPUGraphicsPipeline *create_blit_pipeline(SDL_GPUTextureFormat format)
{
    SDL_GPUGraphicsPipeline *pipeline = nullptr;
    SDL_GPUColorTargetDescription target{};
    target.format = format;
    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.target_info.num_color_targets = 1;
    info.target_info.color_target_descriptions = &target;
    info.vertex_shader = create_blit_shader(SDL_GPU_SHADERSTAGE_VERTEX);
    if (info.vertex_shader)
    {
        info.fragment_shader = create_blit_shader(SDL_GPU_SHADERSTAGE_FRAGMENT);
        if (info.fragment_shader)
        {
            pipeline = SDL_CreateGPUGraphicsPipeline(g_device, &info);
            SDL_ReleaseGPUShader(g_device, info.fragment_shader);
        }
        SDL_ReleaseGPUShader(g_device, info.vertex_shader);
    }
    return pipeline;
}

const char *present_mode_name(SDL_GPUPresentMode mode)
{
    switch (mode)
    {
        case SDL_GPU_PRESENTMODE_MAILBOX: return "mailbox";
        case SDL_GPU_PRESENTMODE_IMMEDIATE: return "immediate";
        default: return "vsync";
    }
}

// Negotiate before creating the blit pipeline: changing swapchain parameters
// can also change the target format. Retain SDR's non-linear pixel encoding.
template<typename TryMode>
SDL_GPUPresentMode select_present_mode(const char *setting, TryMode try_mode)
{
    if (setting && std::strcmp(setting, "vsync") == 0)
    {
        return SDL_GPU_PRESENTMODE_VSYNC;
    }
    if (setting && std::strcmp(setting, "mailbox") == 0)
    {
        return try_mode(SDL_GPU_PRESENTMODE_MAILBOX) ? SDL_GPU_PRESENTMODE_MAILBOX : SDL_GPU_PRESENTMODE_VSYNC;
    }
    if (setting && std::strcmp(setting, "immediate") == 0)
    {
        return try_mode(SDL_GPU_PRESENTMODE_IMMEDIATE) ? SDL_GPU_PRESENTMODE_IMMEDIATE : SDL_GPU_PRESENTMODE_VSYNC;
    }

    // Match the direct WebGPU backend's preference, but retain the default
    // VSync swapchain if either capability probing or configuration fails.
    for (const auto mode : {SDL_GPU_PRESENTMODE_MAILBOX, SDL_GPU_PRESENTMODE_IMMEDIATE})
    {
        if (try_mode(mode))
        {
            return mode;
        }
    }
    return SDL_GPU_PRESENTMODE_VSYNC;
}

bool claim_window(SDL_Window *window)
{
    std::fprintf(stderr, "[gpu] Claiming SDL_GPU window...\n");
    if (!SDL_ClaimWindowForGPUDevice(g_device, window))
    {
        return false;
    }
    std::fprintf(stderr, "[gpu] SDL_GPU window claimed\n");
#ifdef __EMSCRIPTEN__
    // Browser compositors own presentation timing. Do not request native modes.
    const char *setting = "vsync";
#else
    const char *setting = std::getenv("PS2_SDL_GPU_PRESENT_MODE");
#endif
    if (setting && std::strcmp(setting, "auto") != 0 && std::strcmp(setting, "vsync") != 0 &&
        std::strcmp(setting, "mailbox") != 0 && std::strcmp(setting, "immediate") != 0)
    {
        std::fprintf(stderr, "[gpu] Unknown SDL_GPU presentation mode '%s', using auto\n", setting);
        setting = nullptr;
    }

    bool usable = true;
    g_present_mode = select_present_mode(setting, [window, &usable](SDL_GPUPresentMode mode)
    {
        if (!usable || !SDL_WindowSupportsGPUPresentMode(g_device, window, mode))
        {
            return false;
        }
        if (!SDL_SetGPUSwapchainParameters(g_device, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, mode))
        {
            std::fprintf(stderr, "[gpu] SDL_GPU %s presentation unavailable: %s\n",
                         present_mode_name(mode), SDL_GetError());
            // A failed reconfiguration is not assumed to preserve the surface.
            // Re-establish the known default before trying another mode.
            usable = SDL_SetGPUSwapchainParameters(g_device, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR,
                                                    SDL_GPU_PRESENTMODE_VSYNC);
            return false;
        }
        return true;
    });
    if (!usable)
    {
        SDL_ReleaseWindowFromGPUDevice(g_device, window);
        return SDL_SetError("Unable to restore SDL_GPU VSync swapchain");
    }
    std::fprintf(stderr, "[gpu] Creating SDL_GPU swapchain blit pipeline...\n");
    g_blit = create_blit_pipeline(SDL_GetGPUSwapchainTextureFormat(g_device, window));
    if (!g_blit)
    {
        SDL_ReleaseWindowFromGPUDevice(g_device, window);
        return false;
    }
    g_window = window;
    std::fprintf(stderr, "[gpu] SDL_GPU direct swapchain presentation (%s)\n", present_mode_name(g_present_mode));
    return true;
}

void encode_blit(SDL_GPUCommandBuffer *cmd, SDL_GPUGraphicsPipeline *pipeline,
                 SDL_GPUTexture *texture, Uint32 width, Uint32 height, const DisplaySource &src)
{
    const auto blit = queue_display(src, width, height);
    encode_compute(cmd);
    SDL_GPUColorTargetInfo target{};
    target.texture = texture;
    target.clear_color.a = 1.0f;
    target.load_op = SDL_GPU_LOADOP_CLEAR;
    target.store_op = SDL_GPU_STOREOP_STORE;
    auto *pass = SDL_BeginGPURenderPass(cmd, &target, 1, nullptr);
    check_gpu(pass != nullptr);
    const float w = static_cast<float>(width), h = static_cast<float>(height);
    const float aspect = g_options.display_aspect();
    const float vw = std::min(w, h * aspect), vh = vw / aspect;
    const SDL_GPUViewport viewport{(w - vw) * 0.5f, (h - vh) * 0.5f, vw, vh, 0.0f, 1.0f};
    SDL_SetGPUViewport(pass, &viewport);
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    SDL_BindGPUFragmentStorageBuffers(pass, 0, &g_scratch, 1);
    SDL_PushGPUFragmentUniformData(cmd, 0, blit.data(), sizeof blit);
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
}

bool present_sdl(const DisplaySource &src)
{
#ifdef __EMSCRIPTEN__
    reap_submission_fences();
#endif
    if ((SDL_GetWindowFlags(g_window) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)) ||
        static_cast<Uint64>(src.width) * src.height * g_scale * g_scale > g_copy_words + 2 * g_field_words)
    {
        ++g_skipped_frames;
        flush();
        g_have_previous = false;
        return true;
    }

    auto *cmd = SDL_AcquireGPUCommandBuffer(g_device);
    check_gpu(cmd != nullptr);
    SDL_GPUTexture *texture = nullptr;
    Uint32 width = 0, height = 0;
    const Uint64 acquire_start = host_start();
    // Keep the driver's bounded in-flight queue even in immediate mode.
    // The emulation thread already paces audio/system time independently.
#ifdef __EMSCRIPTEN__
    // Avoid a blocking acquire on a hidden/throttled browser tab.
    const bool acquired = SDL_AcquireGPUSwapchainTexture(cmd, g_window, &texture, &width, &height);
#else
    const bool acquired = SDL_WaitAndAcquireGPUSwapchainTexture(cmd, g_window, &texture, &width, &height);
#endif
    g_acquire_time.record(acquire_start);
    if (!acquired)
    {
        ++g_acquire_failures;
        std::fprintf(stderr, "[gpu] SDL swapchain acquisition failed: %s\n", SDL_GetError());
        SDL_CancelGPUCommandBuffer(cmd);
        flush();
        g_have_previous = false;
        return false;
    }
    if (!texture || !width || !height)
    {
        if (texture)
        {
            ++g_skipped_frames;
            // No render target, but preserve guest compute and avoid an empty submit.
            // A non-null texture must always be submitted, never cancelled.
            flush_all();
            encode_compute(cmd);
            submit_tracked(cmd);
            flush();
            g_have_previous = false;
            return true;
        }

        // SDL's WebGPU driver returns success with a null texture when its
        // two-command-buffer in-flight limit is reached. Ordinary compute and
        // upload submissions count toward that limit too, so one fence wait
        // may not be enough. Retire submissions in order and retry this frame
        // until the driver can provide a swapchain texture.
        check_gpu(SDL_CancelGPUCommandBuffer(cmd));
#ifdef __EMSCRIPTEN__
        for (;;)
        {
            ++g_backpressure_waits;
            wait_for_submission_capacity();

            cmd = SDL_AcquireGPUCommandBuffer(g_device);
            check_gpu(cmd != nullptr);
            texture = nullptr;
            width = 0;
            height = 0;
            const bool retry_acquired = SDL_AcquireGPUSwapchainTexture(cmd, g_window, &texture, &width, &height);
            if (!retry_acquired)
            {
                ++g_acquire_failures;
                std::fprintf(stderr, "[gpu] SDL swapchain acquisition failed after back-pressure wait: %s\\n",
                             SDL_GetError());
                if (texture)
                {
                    // A non-null swapchain texture must be submitted, never cancelled.
                    ++g_skipped_frames;
                    flush_all();
                    encode_compute(cmd);
                    submit_tracked(cmd);
                    flush();
                }
                else
                {
                    check_gpu(SDL_CancelGPUCommandBuffer(cmd));
                    flush();
                }
                g_have_previous = false;
                return false;
            }
            if (texture && width && height)
            {
                break;
            }
            if (texture)
            {
                // A non-null swapchain texture must be submitted, never cancelled.
                ++g_skipped_frames;
                flush_all();
                encode_compute(cmd);
                submit_tracked(cmd);
                flush();
                g_have_previous = false;
                return true;
            }
            // A successful acquisition with no texture is back-pressure.
            // Cancel the empty command buffer and keep waiting for capacity.
            check_gpu(SDL_CancelGPUCommandBuffer(cmd));
        }
#else
        flush();
        g_have_previous = false;
        return true;
#endif
    }

    encode_blit(cmd, g_blit, texture, width, height, src);
    const Uint64 submit_start = host_start();
    submit_tracked(cmd);
    g_present_time.record(submit_start);
    ++g_presented_frames;
    return true;
}
