// Inserted into pinned SDL's WebGPU driver by patch_sdl_windows.cmake.
// WaitAnyOnly callbacks finish before the probe returns. Keep diagnostics local
// to this request so successful fallbacks do not hide unrelated runtime errors.
static bool PS2_TryWebGPUBackends(WGPUInstance instance, WGPUAdapter *adapter,
                                  bool lowPower, bool clipDistances, WebGPURenderer *renderer)
{
    static const struct
    {
        WGPUBackendType type;
        const char *name;
    } backends[] = {
        { WGPUBackendType_D3D12, "D3D12" },
        { WGPUBackendType_D3D11, "D3D11" },
        { WGPUBackendType_OpenGL, "OpenGL" },
        { WGPUBackendType_OpenGLES, "OpenGL ES" },
        // Dawn loads vulkan-1.dll during discovery and can log before the
        // request callback. Only probe it once other backends are exhausted.
        { WGPUBackendType_Vulkan, "Vulkan" }
    };
    char *errors[SDL_arraysize(backends)] = { NULL };
    bool success = false;
    for (size_t i = 0; i < SDL_arraysize(backends); ++i)
    {
        WEBGPU_INTERNAL_RequestAdapter(instance, adapter, lowPower, backends[i].type, &errors[i]);
        if (!*adapter)
        {
            continue;
        }

        bool supported = !clipDistances || wgpuAdapterHasFeature(*adapter, WGPUFeatureName_ClipDistances);
        for (size_t j = 0; supported && j < SDL_arraysize(WEBGPU_INTERNAL_RequiredFeatures); ++j)
        {
            supported = wgpuAdapterHasFeature(*adapter, WEBGPU_INTERNAL_RequiredFeatures[j]);
        }
        if (!supported)
        {
            errors[i] = SDL_strdup("missing required SDL GPU features");
        }
        else
        {
            if (renderer)
            {
                WEBGPU_INTERNAL_RequestDevice(renderer, &errors[i]);
            }
            if (!renderer || renderer->device)
            {
                success = true;
                break;
            }
        }
        wgpuAdapterRelease(*adapter);
        *adapter = NULL;
    }
    for (size_t i = 0; i < SDL_arraysize(backends); ++i)
    {
        if (!success)
        {
            SDL_LogWarn(SDL_LOG_CATEGORY_GPU, "WebGPU %s: %s", backends[i].name,
                        errors[i] ? errors[i] : "unavailable");
        }
        SDL_free(errors[i]);
    }
    return success;
}
