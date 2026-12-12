// Included in gpu.cpp's private namespace to share its GS command stream.
SDL_GPUDevice *g_device = nullptr;
SDL_GPUBuffer *g_tables = nullptr, *g_data = nullptr, *g_vram = nullptr;
SDL_GPUBuffer *g_clut = nullptr, *g_scratch = nullptr, *g_decoded = nullptr;
SDL_GPUComputePipeline *g_pipelines[kPipelines] = {};
Uint32 g_data_size = 0;

void release_sdl_gpu()
{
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

SDL_GPUBuffer *make_buffer(Uint32 bytes, bool writable = false)
{
    SDL_GPUBufferCreateInfo info{};
    info.size = bytes;
    info.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ;
    if (writable)
    {
        info.usage |= SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
    }
    return SDL_CreateGPUBuffer(g_device, &info);
}

void transfer(SDL_GPUBuffer *buffer, Uint32 offset, Uint32 bytes, const void *src, void *dst)
{
    if (!bytes)
    {
        return;
    }
    SDL_GPUTransferBufferCreateInfo info{};
    info.size = bytes;
    info.usage = src ? SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD : SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    auto *staging = SDL_CreateGPUTransferBuffer(g_device, &info);
    check_gpu(staging != nullptr);
    if (src)
    {
        void *mapped = SDL_MapGPUTransferBuffer(g_device, staging, false);
        check_gpu(mapped != nullptr);
        std::memcpy(mapped, src, bytes);
        SDL_UnmapGPUTransferBuffer(g_device, staging);
    }
    auto *cmd = SDL_AcquireGPUCommandBuffer(g_device);
    check_gpu(cmd != nullptr);
    SDL_GPUTransferBufferLocation location{staging, 0};
    SDL_GPUBufferRegion region{buffer, offset, bytes};
    auto *copy = SDL_BeginGPUCopyPass(cmd);
    check_gpu(copy != nullptr);
    if (src)
    {
        SDL_UploadToGPUBuffer(copy, &location, &region, false);
        SDL_EndGPUCopyPass(copy);
        check_gpu(SDL_SubmitGPUCommandBuffer(cmd));
    }
    else
    {
        SDL_DownloadFromGPUBuffer(copy, &region, &location);
        SDL_EndGPUCopyPass(copy);
        auto *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
        check_gpu(fence && SDL_WaitForGPUFences(g_device, true, &fence, 1));
        SDL_ReleaseGPUFence(g_device, fence);
        const void *mapped = SDL_MapGPUTransferBuffer(g_device, staging, false);
        check_gpu(mapped != nullptr);
        std::memcpy(dst, mapped, bytes);
        SDL_UnmapGPUTransferBuffer(g_device, staging);
    }
    SDL_ReleaseGPUTransferBuffer(g_device, staging);
}

void write_buffer(SDL_GPUBuffer *buffer, Uint32 offset, const void *src, Uint32 bytes)
{
    transfer(buffer, offset, bytes, src, nullptr);
}

void read_back(SDL_GPUBuffer *buffer, Uint32 bytes, void *dst, Uint32 offset = 0)
{
    transfer(buffer, offset, bytes, nullptr, dst);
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
    g_device = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_WGSL, false, "webgpu");
    if (!g_device)
    {
        std::fprintf(stderr, "[gpu] SDL WebGPU driver unavailable: %s\n", SDL_GetError());
        return false;
    }
    std::vector<std::uint32_t> tables;
    swizzle_tables(tables);
    g_data_size = 1u << 20;
    g_data = make_buffer(g_data_size);
    g_tables = make_buffer(tables.size() * 4);
    g_cache = make_buffer(kCacheWords * 4);
    g_vram = make_buffer(kMemorySize * g_scale * g_scale, true);
    g_clut = make_buffer(kClutSlots * kClutEntries * 4, true);
    g_scratch = make_buffer((g_copy_words + 2 * g_field_words) * 4, true);
    g_decoded = make_buffer(kDecodedWords * 4, true);
    if (!g_data || !g_tables || !g_cache || !g_vram || !g_clut || !g_scratch || !g_decoded || !create_pipelines())
    {
        std::fprintf(stderr, "[gpu] SDL WebGPU initialization failed: %s\n", SDL_GetError());
        release_sdl_gpu();
        return false;
    }
    std::atexit(shutdown_sdl_gpu);
    write_buffer(g_tables, 0, tables.data(), tables.size() * 4);
    g_cache_copy.assign(kCacheWords, 0);
    g_mode = mode;
    std::fprintf(stderr, "[gpu] SDL_GPU WebGPU compute, synchronous display readback\n");
    return true;
}

void submit()
{
    if (g_commands.empty())
    {
        return;
    }
    check_gpu(g_arena.size() <= UINT32_MAX / 4);
    const Uint32 bytes = g_arena.size() * 4;
    if (bytes > g_data_size)
    {
        SDL_ReleaseGPUBuffer(g_device, g_data);
        g_data_size = bytes;
        g_data = make_buffer(bytes);
        check_gpu(g_data != nullptr);
    }
    write_buffer(g_data, 0, g_arena.data(), bytes);
    auto *cmd = SDL_AcquireGPUCommandBuffer(g_device);
    check_gpu(cmd != nullptr);
    SDL_GPUBuffer *inputs[] = {g_tables, g_data, g_cache};
    SDL_GPUStorageBufferReadWriteBinding outputs[4]{};
    outputs[0].buffer = g_vram;
    outputs[1].buffer = g_clut;
    outputs[2].buffer = g_scratch;
    outputs[3].buffer = g_decoded;
    for (const auto &c : g_commands)
    {
        // A later dispatch may consume writes from the previous one.
        auto *pass = SDL_BeginGPUComputePass(cmd, nullptr, 0, outputs, 4);
        check_gpu(pass != nullptr);
        SDL_BindGPUComputePipeline(pass, g_pipelines[c.pipeline]);
        SDL_BindGPUComputeStorageBuffers(pass, 0, inputs, 3);
        SDL_PushGPUComputeUniformData(cmd, 0, g_param_records[c.param].data(), kParamStride);
        SDL_DispatchGPUCompute(pass, c.x, c.y, 1);
        SDL_EndGPUComputePass(pass);
        ++g_dispatches[c.pipeline];
    }
    check_gpu(SDL_SubmitGPUCommandBuffer(cmd));
    ++g_submits;
    g_commands.clear();
    g_command_info.clear();
    ++g_serial;
    g_param_records.clear();
    g_arena.clear();
    g_decoded_used = 0;
    g_clut_loads = 0;
}
