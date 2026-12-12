cmake_minimum_required(VERSION 3.20)
# Exact pinned SDL WebGPU source edits. Apply before native or wasm builds.
function(ps2_patch_sdl_uniforms source)
    set(driver "${source}/src/gpu/webgpu/SDL_gpu_webgpu.c")
    file(READ "${driver}" contents)
    set(old [====[    size_t totalUniformDataLen;]====])
    set(fixed [====[    size_t totalUniformDataLen;

    // PS2 compute uniform batching: only slot zero, 48-byte records.
    bool ps2BatchComputeUniforms;
    Uint8 *ps2ComputeUniformData;
    Uint32 ps2ComputeUniformUsed;
    Uint32 ps2ComputeUniformCapacity;]====])
    string(FIND "${contents}" "${fixed}" fixed_position)
    if(fixed_position EQUAL -1)
        string(FIND "${contents}" "${old}" old_position)
        if(old_position EQUAL -1)
            message(FATAL_ERROR "Unexpected pinned SDL uniform source at edit 1")
        endif()
        string(REPLACE "${old}" "${fixed}" contents "${contents}")
    endif()
    set(old [====[    wrapper->renderer = (WebGPURenderer *)device;

    wrapper->encoder]====])
    set(fixed [====[    wrapper->renderer = (WebGPURenderer *)device;
    wrapper->ps2BatchComputeUniforms = SDL_GetHintBoolean("PS2_SDL_GPU_BATCH_UNIFORMS", false);

    wrapper->encoder]====])
    string(FIND "${contents}" "${fixed}" fixed_position)
    if(fixed_position EQUAL -1)
        string(FIND "${contents}" "${old}" old_position)
        if(old_position EQUAL -1)
            message(FATAL_ERROR "Unexpected pinned SDL uniform source at edit 2")
        endif()
        string(REPLACE "${old}" "${fixed}" contents "${contents}")
    endif()
    set(old [====[    SDL_free(cmdBuf->queuedUniformUploads);
    SDL_free(cmdBuf);]====])
    set(fixed [====[    SDL_free(cmdBuf->queuedUniformUploads);
    SDL_free(cmdBuf->ps2ComputeUniformData);
    SDL_free(cmdBuf);]====])
    string(FIND "${contents}" "${fixed}" fixed_position)
    if(fixed_position EQUAL -1)
        string(FIND "${contents}" "${old}" old_position)
        if(old_position EQUAL -1)
            message(FATAL_ERROR "Unexpected pinned SDL uniform source at edit 3")
        endif()
        string(REPLACE "${old}" "${fixed}" contents "${contents}")
    endif()
    set(old [====[static void WEBGPU_PushComputeUniformData(SDL_GPUCommandBuffer *commandBuffer, Uint32 slotIndex, const void *data, Uint32 length)]====])
    set(fixed [====[// PS2 supplies complete 48-byte records. Offsets remain 256-byte aligned;
// unused padding is zeroed, never read by the GS shader. If allocation or
// the record shape differs, keep the original upload path for this buffer.
static bool PS2_WEBGPU_PackComputeUniform(WebGPUCommandBuffer *cmdBuf, Uint32 slotIndex, const void *data, Uint32 length)
{
    if (slotIndex != 0 || !cmdBuf->ps2BatchComputeUniforms) {
        return false;
    }
    if (length != 48) {
        cmdBuf->ps2BatchComputeUniforms = false;
        return false;
    }
    Uint32 offset = cmdBuf->computeStageBinds.currentUniformWriteOffsets[0];
    Uint32 end = offset + length;
    if (offset < cmdBuf->ps2ComputeUniformUsed || end > DEFAULT_UNIFORM_BUFFER_SIZE) {
        cmdBuf->ps2BatchComputeUniforms = false;
        return false;
    }
    if (end > cmdBuf->ps2ComputeUniformCapacity) {
        Uint32 capacity = SDL_max(cmdBuf->ps2ComputeUniformCapacity, 4096u);
        while (capacity < end) {
            capacity *= 2;
        }
        Uint8 *replacement = SDL_realloc(cmdBuf->ps2ComputeUniformData, capacity);
        if (!replacement) {
            cmdBuf->ps2BatchComputeUniforms = false;
            return false;
        }
        cmdBuf->ps2ComputeUniformData = replacement;
        cmdBuf->ps2ComputeUniformCapacity = capacity;
    }
    SDL_memset(cmdBuf->ps2ComputeUniformData + cmdBuf->ps2ComputeUniformUsed, 0,
               offset - cmdBuf->ps2ComputeUniformUsed);
    SDL_memcpy(cmdBuf->ps2ComputeUniformData + offset, data, length);
    cmdBuf->ps2ComputeUniformUsed = end;
    return true;
}

static void WEBGPU_PushComputeUniformData(SDL_GPUCommandBuffer *commandBuffer, Uint32 slotIndex, const void *data, Uint32 length)]====])
    string(FIND "${contents}" "${fixed}" fixed_position)
    if(fixed_position EQUAL -1)
        string(FIND "${contents}" "${old}" old_position)
        if(old_position EQUAL -1)
            message(FATAL_ERROR "Unexpected pinned SDL uniform source at edit 4")
        endif()
        string(REPLACE "${old}" "${fixed}" contents "${contents}")
    endif()
    set(old [====[    WebGPUQueuedUniformDataUpload upload = {
        .data = SDL_malloc(length),
        .length = length,
        .offset = cmdBuf->computeStageBinds.currentUniformWriteOffsets[slotIndex],
        .slot = (MAX_UNIFORM_BUFFERS_PER_STAGE * 2) + slotIndex,
    };

    SDL_memcpy(upload.data, data, length);

    WEBGPU_INTERNAL_InsertElementIntoArray(cmdBuf->queuedUniformUploads, cmdBuf->queuedUniformUploadCapacity,
                                           cmdBuf->numQueuedUniformUploads, WebGPUQueuedUniformDataUpload, upload);]====])
    set(fixed [====[    if (!PS2_WEBGPU_PackComputeUniform(cmdBuf, slotIndex, data, length)) {
        WebGPUQueuedUniformDataUpload upload = {
            .data = SDL_malloc(length),
            .length = length,
            .offset = cmdBuf->computeStageBinds.currentUniformWriteOffsets[slotIndex],
            .slot = (MAX_UNIFORM_BUFFERS_PER_STAGE * 2) + slotIndex,
        };

        SDL_memcpy(upload.data, data, length);

        WEBGPU_INTERNAL_InsertElementIntoArray(cmdBuf->queuedUniformUploads, cmdBuf->queuedUniformUploadCapacity,
                                               cmdBuf->numQueuedUniformUploads, WebGPUQueuedUniformDataUpload, upload);
    }]====])
    string(FIND "${contents}" "${fixed}" fixed_position)
    if(fixed_position EQUAL -1)
        string(FIND "${contents}" "${old}" old_position)
        if(old_position EQUAL -1)
            message(FATAL_ERROR "Unexpected pinned SDL uniform source at edit 5")
        endif()
        string(REPLACE "${old}" "${fixed}" contents "${contents}")
    endif()
    set(old [====[static void WEBGPU_INTERNAL_UploadQueuedUniformData(WebGPUCommandBuffer *cmdBuf)
{]====])
    set(fixed [====[static void WEBGPU_INTERNAL_UploadQueuedUniformData(WebGPUCommandBuffer *cmdBuf)
{
    // All writes to the packed prefix precede the fallback records for this
    // slot. Other stage/slot buffers are independent. The queue ordering
    // relative to the command buffer submission is unchanged.
    if (cmdBuf->ps2ComputeUniformUsed) {
        wgpuQueueWriteBuffer(cmdBuf->queue,
                             cmdBuf->renderer->uniformBuffers[MAX_UNIFORM_BUFFERS_PER_STAGE * 2]->activeBuffer->buffer,
                             0, cmdBuf->ps2ComputeUniformData, cmdBuf->ps2ComputeUniformUsed);
    }]====])
    string(FIND "${contents}" "${fixed}" fixed_position)
    if(fixed_position EQUAL -1)
        string(FIND "${contents}" "${old}" old_position)
        if(old_position EQUAL -1)
            message(FATAL_ERROR "Unexpected pinned SDL uniform source at edit 6")
        endif()
        string(REPLACE "${old}" "${fixed}" contents "${contents}")
    endif()
    set(old [====[    if (!cmdBuf) {
        SDL_free(commandBuffer);
        SDL_UnlockMutex(renderer->submittingCommandBufferLock);]====])
    set(fixed [====[    if (!cmdBuf) {
        WEBGPU_INTERNAL_FreeCommandBuffer(wrapper);
        SDL_UnlockMutex(renderer->submittingCommandBufferLock);]====])
    string(FIND "${contents}" "${fixed}" fixed_position)
    if(fixed_position EQUAL -1)
        string(FIND "${contents}" "${old}" old_position)
        if(old_position EQUAL -1)
            message(FATAL_ERROR "Unexpected pinned SDL uniform source at edit 7")
        endif()
        string(REPLACE "${old}" "${fixed}" contents "${contents}")
    endif()
    file(WRITE "${driver}" "${contents}")
    message(STATUS "Pinned SDL WebGPU compute uniform batching v1 applied")
endfunction()

if(DEFINED PS2_SDL_SOURCE)
    ps2_patch_sdl_uniforms("${PS2_SDL_SOURCE}")
endif()
