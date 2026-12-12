cmake_minimum_required(VERSION 3.20)
# Exact pinned SDL edits; keep fence checks and survivor ordering unchanged.
function(ps2_patch_sdl_retirement source)
    set(driver "${source}/src/gpu/webgpu/SDL_gpu_webgpu.c")
    file(READ "${driver}" contents)
    set(old [====[static void WEBGPU_INTERNAL_CheckSubmittedCommandBuffers(WebGPURenderer *renderer)
{
    // We create a new buffer to store the non-completed command buffers.
    // Unoptimized? Yes.
    // Do I care? No.
    WebGPUSubmittedCommandBuffer **notCompleted = NULL;
    Uint32 notCompletedCapacity = 0;
    Uint32 notCompletedCount = 0;

    if (renderer->submittedCommandBufferCount == 0) {
        return;
    }

    for (int i = renderer->submittedCommandBufferCount; i-- > 0;) {
        WebGPUSubmittedCommandBuffer *current = renderer->submittedCommandBuffers[i];

        if (current == NULL) {
            SDL_LogError(SDL_LOG_CATEGORY_GPU, "Submitted command buffer is NULL!");
            continue;
        }

        if (!WEBGPU_INTERNAL_QueryFence(renderer, current->fence)) {
            // Still not done, let's shove it into notCompleted.
            WEBGPU_INTERNAL_InsertElementIntoArray(notCompleted, notCompletedCapacity, notCompletedCount, WebGPUSubmittedCommandBuffer *, current);
        } else {
            WEBGPU_INTERNAL_QueueSubmittedCommandBufferForRelease(renderer, current);
        }
    }

    // By now, all of the entries within submittedCommandBuffers should either have been queued for
    // release, or moved to notCompleted. We'll free submittedCommandBuffers and replace it with notCompleted.
    SDL_free(renderer->submittedCommandBuffers);
    renderer->submittedCommandBufferCapacity = notCompletedCapacity;
    renderer->submittedCommandBufferCount = notCompletedCount;
    renderer->submittedCommandBuffers = notCompleted;
}
]====])
    set(fixed [====[static void WEBGPU_INTERNAL_CheckSubmittedCommandBuffers(WebGPURenderer *renderer)
{
    // Scan in the original reverse order. Compact survivors into the already
    // visited suffix, then reverse that suffix to reproduce the original
    // replacement array's order exactly. Keep the allocated capacity.
    Uint32 count = renderer->submittedCommandBufferCount;
    Uint32 write = count;
    for (Uint32 i = count; i-- > 0;) {
        WebGPUSubmittedCommandBuffer *current = renderer->submittedCommandBuffers[i];
        if (current == NULL) {
            SDL_LogError(SDL_LOG_CATEGORY_GPU, "Submitted command buffer is NULL!");
            continue;
        }
        if (!WEBGPU_INTERNAL_QueryFence(renderer, current->fence)) {
            renderer->submittedCommandBuffers[--write] = current;
        } else {
            WEBGPU_INTERNAL_QueueSubmittedCommandBufferForRelease(renderer, current);
        }
    }
    Uint32 remaining = count - write;
    for (Uint32 i = 0; i < remaining / 2; ++i) {
        WebGPUSubmittedCommandBuffer *tmp = renderer->submittedCommandBuffers[write + i];
        renderer->submittedCommandBuffers[write + i] = renderer->submittedCommandBuffers[count - 1 - i];
        renderer->submittedCommandBuffers[count - 1 - i] = tmp;
    }
    if (remaining && write) {
        SDL_memmove(renderer->submittedCommandBuffers, renderer->submittedCommandBuffers + write,
                    remaining * sizeof(*renderer->submittedCommandBuffers));
    }
    renderer->submittedCommandBufferCount = remaining;
}
]====])
    string(FIND "${contents}" "${fixed}" fixed_position)
    if(fixed_position EQUAL -1)
        string(FIND "${contents}" "${old}" old_position)
        if(old_position EQUAL -1)
            message(FATAL_ERROR "Unexpected pinned SDL retirement source at edit 1")
        endif()
        string(REPLACE "${old}" "${fixed}" contents "${contents}")
    endif()
    set(old [====[    WebGPUQueuedDestroy **newQueuedDestroys = NULL;
    Uint32 newQueuedDestroysCapacity = 0;
    Uint32 newQueuedDestroysCount = 0;]====])
    set(fixed [====[    // Retain the destruction queue allocation and compact in original order.
    Uint32 remaining = 0;]====])
    string(FIND "${contents}" "${fixed}" fixed_position)
    if(fixed_position EQUAL -1)
        string(FIND "${contents}" "${old}" old_position)
        if(old_position EQUAL -1)
            message(FATAL_ERROR "Unexpected pinned SDL retirement source at edit 2")
        endif()
        string(REPLACE "${old}" "${fixed}" contents "${contents}")
    endif()
    set(old [====[                WEBGPU_INTERNAL_InsertElementIntoArray(newQueuedDestroys, newQueuedDestroysCapacity,
                                                       newQueuedDestroysCount, WebGPUQueuedDestroy *, current);]====])
    set(fixed [====[                renderer->queuedDestroys[remaining++] = current;]====])
    string(FIND "${contents}" "${fixed}" fixed_position)
    if(fixed_position EQUAL -1)
        string(FIND "${contents}" "${old}" old_position)
        if(old_position EQUAL -1)
            message(FATAL_ERROR "Unexpected pinned SDL retirement source at edit 3")
        endif()
        string(REPLACE "${old}" "${fixed}" contents "${contents}")
    endif()
    set(old [====[        SDL_free(renderer->queuedDestroys);

        renderer->queuedDestroyCapacity = newQueuedDestroysCapacity;
        renderer->queuedDestroyCount = newQueuedDestroysCount;
        renderer->queuedDestroys = newQueuedDestroys;]====])
    set(fixed [====[        renderer->queuedDestroyCount = remaining;]====])
    string(FIND "${contents}" "${fixed}" fixed_position)
    if(fixed_position EQUAL -1)
        string(FIND "${contents}" "${old}" old_position)
        if(old_position EQUAL -1)
            message(FATAL_ERROR "Unexpected pinned SDL retirement source at edit 4")
        endif()
        string(REPLACE "${old}" "${fixed}" contents "${contents}")
    endif()
    set(old [====[    SDL_free(renderer->submittedCommandBuffers);
    SDL_free(renderer);]====])
    set(fixed [====[    SDL_free(renderer->submittedCommandBuffers);
    SDL_free(renderer->queuedDestroys);
    SDL_free(renderer);]====])
    string(FIND "${contents}" "${fixed}" fixed_position)
    if(fixed_position EQUAL -1)
        string(FIND "${contents}" "${old}" old_position)
        if(old_position EQUAL -1)
            message(FATAL_ERROR "Unexpected pinned SDL retirement source at edit 5")
        endif()
        string(REPLACE "${old}" "${fixed}" contents "${contents}")
    endif()
    file(WRITE "${driver}" "${contents}")
    message(STATUS "Pinned SDL WebGPU retirement compaction v1 applied")
endfunction()

if(DEFINED PS2_SDL_SOURCE)
    ps2_patch_sdl_retirement("${PS2_SDL_SOURCE}")
endif()
