# Stage compiler dependencies beside each native SDL_GPU executable, even
# if the linker is already up to date. External packages may supply a path.
function(ps2_deploy_dawn_runtime target)
    if(NOT WIN32 OR NOT PS2_SDL_GPU OR EMSCRIPTEN)
        return()
    endif()
    set(PS2_DAWN_RUNTIME_DIR "${CMAKE_SOURCE_DIR}/build/sdl3-webgpu/native-runtime"
        CACHE PATH "Dawn Windows shader compiler runtime directory")
    set(dawn_runtime_files)
    foreach(dll IN ITEMS dxcompiler.dll dxil.dll d3dcompiler_47.dll)
        if(NOT EXISTS "${PS2_DAWN_RUNTIME_DIR}/${dll}")
            message(FATAL_ERROR "Missing ${PS2_DAWN_RUNTIME_DIR}/${dll}; run cmake/setup_sdl_webgpu.cmake or set PS2_DAWN_RUNTIME_DIR")
        endif()
        list(APPEND dawn_runtime_files "${PS2_DAWN_RUNTIME_DIR}/${dll}")
    endforeach()
    add_custom_target(${target}_dawn_runtime
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${target}>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${dawn_runtime_files} "$<TARGET_FILE_DIR:${target}>"
        DEPENDS ${dawn_runtime_files} VERBATIM)
    add_dependencies(${target} ${target}_dawn_runtime)
endfunction()
