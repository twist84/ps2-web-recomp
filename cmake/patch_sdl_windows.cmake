# Apply the Windows fixes in pinned SDL b08d543 only.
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

    # Native and wasm builds share this source checkout. Preserve the
    # unrestricted browser request and use the ordered probe only on Windows.
    configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/sdl_windows_probe.inc"
        "${source}/src/gpu/webgpu/ps2_windows_probe.inc" COPYONLY)
    if(NOT contents MATCHES "ps2_windows_probe.inc")
        macro(replace_probe old_text new_text)
            string(FIND "${contents}" "${old_text}" pos)
            if(pos EQUAL -1)
                message(FATAL_ERROR "Unexpected SDL adapter probe: ${old_text}")
            endif()
            string(REPLACE "${old_text}" "${new_text}" contents "${contents}")
        endmacro()
        replace_probe("WGPUAdapter *adapter, bool preferLowPower)"
                      "WGPUAdapter *adapter, bool preferLowPower, WGPUBackendType backend, char **failure)")
        replace_probe("    adapterReqOptions.powerPreference ="
                      "    adapterReqOptions.backendType = backend;\n    adapterReqOptions.powerPreference =")
        replace_probe("WEBGPU_INTERNAL_RequestDevice(WebGPURenderer *renderer)"
                      "WEBGPU_INTERNAL_RequestDevice(WebGPURenderer *renderer, char **failure)")
        foreach(output IN ITEMS "adapter" "&renderer->device")
            string(REGEX REPLACE "(\\.userdata1 = ${output},[ \t\n]+\\.userdata2 = )NULL" "\\1failure" contents "${contents}")
            if(NOT contents MATCHES "userdata1 = ${output},[ \t\n]+\\.userdata2 = failure")
                message(FATAL_ERROR "Unexpected SDL WebGPU callback for ${output}")
            endif()
        endforeach()
        foreach(kind IN ITEMS adapter device)
            replace_probe("    } else {\n        SDL_LogError(SDL_LOG_CATEGORY_GPU, \"Requesting WebGPU ${kind} failed!"
                          "    } else if (unused) {\n        if (message.data) {\n            *(char **)unused = message.length == WGPU_STRLEN ? SDL_strdup(message.data) : SDL_strndup(message.data, message.length);\n        }\n    } else {\n        SDL_LogError(SDL_LOG_CATEGORY_GPU, \"Requesting WebGPU ${kind} failed!")
        endforeach()
        replace_probe("static bool WEBGPU_PrepareDriver("
                      "#ifdef _WIN32\n#include \"ps2_windows_probe.inc\"\n#endif\n\nstatic bool WEBGPU_PrepareDriver(")
        replace_probe("    WEBGPU_INTERNAL_RequestAdapter(instance, &adapter, false);"
                      [=[#ifdef _WIN32
    PS2_TryWebGPUBackends(instance, &adapter, false, clipDistances, NULL);
#else
    WEBGPU_INTERNAL_RequestAdapter(instance, &adapter, false, WGPUBackendType_Undefined, NULL);
#endif]=])
        replace_probe("    WEBGPU_INTERNAL_RequestAdapter(renderer->instance, &renderer->adapter, renderer->preferLowPower);"
                      [=[#ifdef _WIN32
    PS2_TryWebGPUBackends(renderer->instance, &renderer->adapter, renderer->preferLowPower, renderer->clipDistance, renderer);
#else
    WEBGPU_INTERNAL_RequestAdapter(renderer->instance, &renderer->adapter, renderer->preferLowPower, WGPUBackendType_Undefined, NULL);
#endif]=])
        replace_probe("    WEBGPU_INTERNAL_RequestDevice(renderer);"
                      "#ifndef _WIN32\n    WEBGPU_INTERNAL_RequestDevice(renderer, NULL);\n#endif")
        file(WRITE "${driver}" "${contents}")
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
