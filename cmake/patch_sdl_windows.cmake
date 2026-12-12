# Apply the two known Windows defects in pinned SDL b08d543 only.
# The caller validates the source revision before invoking this function.
function(ps2_patch_windows_sdl source)
    set(driver "${source}/src/gpu/webgpu/SDL_gpu_webgpu.c")
    file(READ "${driver}" contents)
    set(old [=[    WGPUCommandBuffer cmdBuf = wgpuCommandEncoderFinish((((WebGPUCommandBuffer *)commandBuffer)->encoder), &(WGPUCommandBufferDescriptor)WGPU_COMMAND_BUFFER_DESCRIPTOR_INIT);]=])
    set(fixed [=[    WGPUCommandBufferDescriptor descriptor = WGPU_COMMAND_BUFFER_DESCRIPTOR_INIT;
    WGPUCommandBuffer cmdBuf = wgpuCommandEncoderFinish((((WebGPUCommandBuffer *)commandBuffer)->encoder), &descriptor);]=])
    string(FIND "${contents}" "${old}" old_position)
    string(FIND "${contents}" "${fixed}" fixed_position)
    if(NOT old_position EQUAL -1 AND fixed_position EQUAL -1)
        string(REPLACE "${old}" "${fixed}" contents "${contents}")
        file(WRITE "${driver}" "${contents}")
        message(STATUS "Applied pinned SDL clang-cl WebGPU descriptor fix")
    elseif(NOT old_position EQUAL -1 OR fixed_position EQUAL -1)
        message(FATAL_ERROR "Unexpected SDL WebGPU descriptor source; refusing to patch")
    endif()

    # The pinned Windows surface callback returns a handle as bool without
    # assigning the output parameter. SDL then queries a null surface.
    set(driver "${source}/src/video/windows/SDL_windowswgpu_dawn.cpp")
    file(READ "${driver}" contents)
    set(old [=[    return wgpuInstanceCreateSurface(instance, &desc);]=])
    set(fixed [=[    *surface = wgpuInstanceCreateSurface(instance, &desc);
    return *surface != NULL;]=])
    string(FIND "${contents}" "${old}" old_position)
    string(FIND "${contents}" "${fixed}" fixed_position)
    if(NOT old_position EQUAL -1 AND fixed_position EQUAL -1)
        string(REPLACE "${old}" "${fixed}" contents "${contents}")
        file(WRITE "${driver}" "${contents}")
        message(STATUS "Applied pinned SDL Windows WebGPU surface output fix")
    elseif(NOT old_position EQUAL -1 OR fixed_position EQUAL -1)
        message(FATAL_ERROR "Unexpected SDL Windows WebGPU surface source; refusing to patch")
    endif()
endfunction()
