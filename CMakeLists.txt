cmake_minimum_required(VERSION 3.20)
project(ps2-web-recomp CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Microsoft's headers call getenv, fopen and other standard functions deprecated and offer
# replacements only they have. The generated code of a game uses none of them. A definition
# for every target would compile it all again.
function(ps2_allow_standard_c target)
    if(WIN32)
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
endfunction()

function(ps2_apply_warnings target)
    ps2_allow_standard_c(${target})
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif()
endfunction()

find_package(Threads REQUIRED)

set(PS2_GENERATED "" CACHE PATH "Folder with the C++ generated for a game")

if(EMSCRIPTEN)
    add_compile_options(-msimd128 -mtail-call -fwasm-exceptions -sWASM_LEGACY_EXCEPTIONS=0 -pthread)
    add_link_options(-msimd128 -mtail-call -fwasm-exceptions -sWASM_LEGACY_EXCEPTIONS=0 -pthread)
endif()

if(NOT EMSCRIPTEN)
    add_executable(ps2ctl host/cli.cpp host/capture_view.cpp host/code_windows.cpp host/core_elf.cpp host/disc_image.cpp host/patches.cpp host/regression.cpp host/web_server.cpp)
    target_compile_features(ps2ctl PRIVATE cxx_std_23)
    file(TO_CMAKE_PATH "${CMAKE_SOURCE_DIR}" PS2_SOURCE_DIR_NORMALIZED)
    target_compile_definitions(ps2ctl PRIVATE "PS2_SOURCE_DIR=\"${PS2_SOURCE_DIR_NORMALIZED}\"")
    target_link_libraries(ps2ctl PRIVATE Threads::Threads)
    if(MSVC)
        target_compile_options(ps2ctl PRIVATE /W4 /WX /permissive-)
    else()
        target_compile_options(ps2ctl PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
    if(WIN32)
        target_link_libraries(ps2ctl PRIVATE ws2_32)
    endif()
    # The builds of single games never need the launcher.
    if(NOT PS2_GENERATED)
        include(cmake/launcher.cmake)
        include(cmake/chd.cmake)
    endif()

    add_executable(eerecomp
        recomp/main.cpp
        recomp/r5900.cpp
        recomp/elf.cpp
        recomp/analysis.cpp
        recomp/codegen.cpp
        recomp/snr2.cpp)
    ps2_apply_warnings(eerecomp)

    add_executable(eetemplates recomp/templates.cpp)
    ps2_apply_warnings(eetemplates)

    find_package(ZLIB)
    if(ZLIB_FOUND)
        target_link_libraries(ps2ctl PRIVATE ZLIB::ZLIB)
        target_compile_definitions(ps2ctl PRIVATE PS2CTL_HAS_ZLIB)
        add_executable(mgs_stages recomp/mgs_stages.cpp)
        target_link_libraries(mgs_stages PRIVATE ZLIB::ZLIB)
    endif()

    add_executable(vujit_dump recomp/vujit_dump.cpp runtime/src/vu_jit.cpp)
    target_include_directories(vujit_dump PRIVATE runtime/include runtime/src)
    ps2_allow_standard_c(vujit_dump)
    add_executable(vurecomp recomp/vurecomp.cpp)
    target_include_directories(vurecomp PRIVATE runtime/include)
    ps2_apply_warnings(vurecomp)
endif()

add_library(ps2runtime STATIC
    runtime/src/memory.cpp
    runtime/src/dispatch.cpp
    runtime/src/interp.cpp
    recomp/r5900.cpp
    runtime/src/system.cpp
    runtime/src/kernel.cpp
    runtime/src/hw.cpp
    runtime/src/cop.cpp
    runtime/src/disc.cpp
    runtime/src/dmac.cpp
    runtime/src/vif.cpp
    runtime/src/vu_micro.cpp
    runtime/src/vu_jit.cpp
    runtime/src/vu_jit_web.cpp
    runtime/src/ipu/ipu.cpp
    runtime/src/gs/gs.cpp
    runtime/src/gs/gif.cpp
    runtime/src/gs/queue.cpp
    runtime/src/gs/raster.cpp
    runtime/src/iop/cpu.cpp
    runtime/src/iop/kernel.cpp
    runtime/src/iop/libs.cpp
    runtime/src/iop/hw.cpp
    runtime/src/iop/spu2.cpp
    runtime/src/iop/sio2.cpp
    runtime/src/iop/io.cpp
    runtime/src/iop/cdvd.cpp
    runtime/src/iop/sif.cpp
    runtime/src/iop/cdvdfsv.cpp)
target_include_directories(ps2runtime PUBLIC runtime/include)
target_include_directories(ps2runtime PRIVATE recomp)
ps2_apply_warnings(ps2runtime)
if(WIN32)
    target_compile_definitions(ps2runtime PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

include(cmake/deploy_dawn_runtime.cmake)
include(cmake/gs_backend.cmake)
if(NOT PS2_GS_BACKEND STREQUAL "software")
    # A backend switch must regenerate bindings and the parameter layout,
    # even with build tools that do not track custom-command arguments.
    set(PS2_SHADER_CONFIG "${CMAKE_BINARY_DIR}/gs_shader_config.txt")
    file(CONFIGURE OUTPUT "${PS2_SHADER_CONFIG}" CONTENT "SDL_GPU=@PS2_SDL_GPU@\n" @ONLY)
    set(PS2_GS_WGSL "${CMAKE_BINARY_DIR}/gs_wgsl.cpp")
    add_custom_command(OUTPUT "${PS2_GS_WGSL}"
        COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/src/gs/gpu/gs.wgsl -DOUT=${PS2_GS_WGSL} -DSDL_GPU=${PS2_SDL_GPU} -DNAME=kGsShader -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS runtime/src/gs/gpu/gs.wgsl cmake/embed.cmake "${PS2_SHADER_CONFIG}")
    set(PS2_BLIT_WGSL "${CMAKE_BINARY_DIR}/blit_wgsl.cpp")
    add_custom_command(OUTPUT "${PS2_BLIT_WGSL}"
        COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/src/gs/gpu/blit.wgsl -DOUT=${PS2_BLIT_WGSL} -DSDL_GPU=${PS2_SDL_GPU} -DNAME=kBlitShader -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS runtime/src/gs/gpu/blit.wgsl cmake/embed.cmake "${PS2_SHADER_CONFIG}")
    target_sources(ps2runtime PRIVATE runtime/src/gs/gpu/gpu.cpp "${PS2_GS_WGSL}" "${PS2_BLIT_WGSL}")
    target_compile_definitions(ps2runtime PUBLIC PS2_GPU)
    if(PS2_GS_BACKEND STREQUAL "sdl")
        target_compile_definitions(ps2runtime PUBLIC PS2_SDL_GPU)
        target_link_libraries(ps2runtime PUBLIC SDL3::SDL3)
    elseif(PS2_GS_BACKEND STREQUAL "web")
        target_compile_options(ps2runtime PUBLIC --use-port=emdawnwebgpu)
        target_link_options(ps2runtime PUBLIC --use-port=emdawnwebgpu)
    else()
        target_include_directories(ps2runtime PRIVATE "${PS2_WGPU_DIR}/include")
        if(WIN32)
            set(PS2_WGPU_DLL "${PS2_WGPU_DIR}/lib/wgpu_native.dll")
            if(NOT EXISTS "${PS2_WGPU_DLL}")
                message(FATAL_ERROR "Missing ${PS2_WGPU_DLL}")
            endif()
            target_link_libraries(ps2runtime PUBLIC "${PS2_WGPU_LIBRARY}")
        else()
            target_link_libraries(ps2runtime PUBLIC "${PS2_WGPU_LIBRARY}" dl pthread m)
        endif()
        if(APPLE)
            target_link_libraries(ps2runtime PUBLIC "-framework Metal" "-framework QuartzCore" "-framework Foundation" "-framework CoreFoundation" "-framework IOKit" "-framework IOSurface" objc)
        endif()
    endif()
endif()

option(PS2_BUILD_TESTS "Build synthetic runtime tests (no game data required)" OFF)
if(EMSCRIPTEN AND PS2_SDL_GPU AND PS2_BUILD_TESTS)
    # Run the same offscreen regressions in a browser, without game data.
    target_compile_definitions(ps2runtime PRIVATE PS2_SDL_GPU_TEST)
    add_executable(sdl_gpu_web_test tests/sdl_gpu_test.cpp)
    target_compile_definitions(sdl_gpu_web_test PRIVATE PS2_SDL_GPU_TEST)
    target_include_directories(sdl_gpu_web_test PRIVATE runtime/src)
    target_link_libraries(sdl_gpu_web_test PRIVATE ps2runtime)
    target_link_options(sdl_gpu_web_test PRIVATE -sJSPI -sALLOW_MEMORY_GROWTH=1
        -sINITIAL_MEMORY=268435456 -sSTACK_SIZE=16777216 -sENVIRONMENT=web -sEXIT_RUNTIME=1)
    set_target_properties(sdl_gpu_web_test PROPERTIES SUFFIX ".html")
    add_executable(sdl_gpu_web_present_test tests/sdl_gpu_test.cpp)
    target_compile_definitions(sdl_gpu_web_present_test PRIVATE PS2_SDL_GPU_TEST PS2_SDL_GPU_WEB_PRESENT_TEST)
    target_include_directories(sdl_gpu_web_present_test PRIVATE runtime/src)
    target_link_libraries(sdl_gpu_web_present_test PRIVATE ps2runtime)
    target_link_options(sdl_gpu_web_present_test PRIVATE -sJSPI -sALLOW_MEMORY_GROWTH=1
        -sINITIAL_MEMORY=268435456 -sSTACK_SIZE=16777216 -sENVIRONMENT=web -sEXIT_RUNTIME=1)
    set_target_properties(sdl_gpu_web_present_test PROPERTIES SUFFIX ".html")
endif()
if(NOT EMSCRIPTEN AND (PS2_GENERATED OR PS2_BUILD_TESTS))
    find_package(SDL3 3.2 CONFIG QUIET)
    if(NOT TARGET SDL3::SDL3)
        message(STATUS "SDL3 development files unavailable, building headless only")
    endif()
endif()
if(PS2_BUILD_TESTS AND NOT EMSCRIPTEN)
    enable_testing()
    target_compile_definitions(ps2runtime PRIVATE PS2_IOP_RUNTIME_TEST)
    add_executable(iop_runtime_test tests/iop_runtime_test.cpp)
    target_compile_definitions(iop_runtime_test PRIVATE PS2_IOP_RUNTIME_TEST)
    target_include_directories(iop_runtime_test PRIVATE runtime/src)
    target_link_libraries(iop_runtime_test PRIVATE ps2runtime)
    ps2_deploy_dawn_runtime(iop_runtime_test)
    add_test(NAME iop_runtime COMMAND iop_runtime_test)
    add_executable(launcher_output_test tests/launcher_output_test.cpp)
    target_include_directories(launcher_output_test PRIVATE host)
    add_test(NAME launcher_output COMMAND launcher_output_test)
    add_executable(launcher_progress_test tests/launcher_progress_test.cpp)
    ps2_apply_warnings(launcher_progress_test)
    add_test(NAME launcher_progress COMMAND launcher_progress_test)
    add_executable(launcher_report_test tests/launcher_report_test.cpp)
    ps2_apply_warnings(launcher_report_test)
    add_test(NAME launcher_report COMMAND launcher_report_test)
    add_executable(launcher_storage_test tests/launcher_storage_test.cpp)
    ps2_apply_warnings(launcher_storage_test)
    add_test(NAME launcher_storage COMMAND launcher_storage_test)
    if(TARGET ps2_launcher_sdl)
        add_executable(launcher_process_test tests/launcher_process_test.cpp host/launcher_process.cpp)
        ps2_launcher_target(launcher_process_test)
        target_link_libraries(launcher_process_test PRIVATE ps2_launcher_sdl)
        add_test(NAME launcher_process COMMAND launcher_process_test)
        set_tests_properties(launcher_output launcher_progress launcher_storage launcher_process PROPERTIES TIMEOUT 60)
    endif()
    if(PS2_SDL_GPU)
        target_compile_definitions(ps2runtime PRIVATE PS2_SDL_GPU_TEST)
        add_executable(sdl_gpu_test tests/sdl_gpu_test.cpp)
        target_compile_definitions(sdl_gpu_test PRIVATE PS2_SDL_GPU_TEST)
        ps2_allow_standard_c(sdl_gpu_test)
        target_include_directories(sdl_gpu_test PRIVATE runtime/src)
        target_link_libraries(sdl_gpu_test PRIVATE ps2runtime)
        ps2_deploy_dawn_runtime(sdl_gpu_test)
        foreach(scale IN ITEMS 1 2 3)
            add_test(NAME sdl_gpu_${scale}x COMMAND sdl_gpu_test)
            set_tests_properties(sdl_gpu_${scale}x PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77
                ENVIRONMENT "SDL_VIDEO_DRIVER=dummy;PS2_GS=gpu;PS2_SCALE=${scale}")
        endforeach()
        set_property(TEST sdl_gpu_1x APPEND PROPERTY ENVIRONMENT "PS2_SDL_GPU_PROFILE=1")
        add_test(NAME sdl_gpu_present COMMAND sdl_gpu_test --present)
        set_tests_properties(sdl_gpu_present PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77
            ENVIRONMENT "PS2_GS=gpu;PS2_SCALE=1;PS2_SDL_GPU_PRESENT_MODE=auto")
        foreach(mode IN ITEMS vsync immediate mailbox)
            add_test(NAME sdl_gpu_present_${mode} COMMAND sdl_gpu_test --present)
            set_tests_properties(sdl_gpu_present_${mode} PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77
                ENVIRONMENT "PS2_GS=gpu;PS2_SCALE=1;PS2_SDL_GPU_PRESENT_MODE=${mode}")
        endforeach()
    endif()
    if(TARGET SDL3::SDL3)
        add_executable(sdl3_window_test tests/sdl3_window_test.cpp host/window.cpp host/player.cpp host/controls.cpp)
        target_compile_definitions(sdl3_window_test PRIVATE PS2_SDL3_WINDOW_TEST)
        target_include_directories(sdl3_window_test PRIVATE host)
        ps2_allow_standard_c(sdl3_window_test)
        target_link_libraries(sdl3_window_test PRIVATE ps2runtime SDL3::SDL3)
        if(WIN32)
            target_link_libraries(sdl3_window_test PRIVATE psapi)
        endif()
        ps2_deploy_dawn_runtime(sdl3_window_test)
        add_test(NAME sdl3_window COMMAND sdl3_window_test)
        set_tests_properties(sdl3_window PROPERTIES ENVIRONMENT
            "SDL_VIDEO_DRIVER=dummy;SDL_AUDIO_DRIVER=dummy;SDL_RENDER_DRIVER=software;PS2_ONE_THREAD=1;PS2_SDL_RENDERER=1")
    endif()
    foreach(name IN ITEMS sif_scratchpad kernel_exit_delete_thread gt3_initialization gt3_state vu_clip_flag)
        add_executable(${name}_test tests/${name}_test.cpp)
        target_include_directories(${name}_test PRIVATE runtime/src)
        target_link_libraries(${name}_test PRIVATE ps2runtime)
        add_test(NAME ${name} COMMAND ${name}_test)
    endforeach()
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME workbench COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/workbench_test.py" "$<TARGET_FILE:ps2ctl>")
    endif()
endif()

if(PS2_GENERATED)
    file(GLOB PS2_UNITS CONFIGURE_DEPENDS "${PS2_GENERATED}/*.cpp")
    add_library(ps2game STATIC ${PS2_UNITS})
    target_include_directories(ps2game PRIVATE "${PS2_GENERATED}")
    target_link_libraries(ps2game PUBLIC ps2runtime)
    target_compile_options(ps2game PRIVATE -Wno-unused-label -Wno-unused-variable)
    set(PS2_GAME_FLAGS "" CACHE STRING "Extra compiler flags for the translated game code, e.g. -O1 for a faster build")
    separate_arguments(PS2_GAME_FLAGS_LIST NATIVE_COMMAND "${PS2_GAME_FLAGS}")
    target_compile_options(ps2game PRIVATE ${PS2_GAME_FLAGS_LIST})

    if(EMSCRIPTEN)
        set(PS2_WEB_ELF "" CACHE FILEPATH "Game executable preloaded as /game/core.elf")
        set(PS2_WEB_BOOT_FILE "" CACHE FILEPATH "Text file holding the argv[0] the game sees, preloaded as /game/boot.txt")
        set(PS2_WEB_PATCHES "" CACHE FILEPATH "Patch list the runtime writes into memory, preloaded as /game/patches.txt")
        add_executable(ps2web host/web.cpp)
        if(PS2_WEB_BOOT_FILE)
            target_link_options(ps2web PRIVATE "SHELL:--preload-file \"${PS2_WEB_BOOT_FILE}@/game/boot.txt\"")
        endif()
        if(PS2_WEB_PATCHES)
            target_link_options(ps2web PRIVATE "SHELL:--preload-file \"${PS2_WEB_PATCHES}@/game/patches.txt\"")
        endif()
        target_link_libraries(ps2web PRIVATE ps2game ps2runtime)
        if(PS2_SDL_GPU)
            set(PS2_WEB_SDL_GPU_JS true)
        else()
            set(PS2_WEB_SDL_GPU_JS false)
        endif()
        set(PS2_WEB_SHELL "${CMAKE_CURRENT_BINARY_DIR}/ps2web-shell.html")
        configure_file(web/shell.html "${PS2_WEB_SHELL}" @ONLY)
        target_link_options(ps2web PRIVATE --profiling-funcs -sJSPI -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=268435456 -sPTHREAD_POOL_SIZE=2 -sALLOW_TABLE_GROWTH=1 -lidbfs.js -sSTACK_SIZE=16777216 -sENVIRONMENT=web
            -sEXPORTED_FUNCTIONS=_main,_ps2web_pad,_ps2web_pad_connected,_ps2web_resize,_ps2web_gpu_ms,_ps2web_gpu_host_ms,_ps2web_frames,_ps2web_primitives,_ps2web_audio_ring,_ps2web_audio_queued_ms,_ps2web_idle_ms,_ps2web_vu_interpreted,_ps2web_quick_state,_ps2web_video_options,_ps2web_stream
            -sEXPORTED_RUNTIME_METHODS=callMain,addRunDependency,removeRunDependency,HEAPU8,ENV
            --shell-file "${PS2_WEB_SHELL}" --preload-file ${PS2_WEB_ELF}@/game/core.elf)
        set_target_properties(ps2web PROPERTIES SUFFIX ".html" LINK_DEPENDS "${PS2_WEB_SHELL};${PS2_WEB_ELF};${PS2_WEB_PATCHES};${PS2_WEB_BOOT_FILE}")
        return()
    endif()

    add_executable(ps2run host/main.cpp)
    ps2_allow_standard_c(ps2run)
    if(WIN32)
        target_link_libraries(ps2run PRIVATE psapi)
        ps2_deploy_dawn_runtime(ps2run)
        if(DEFINED PS2_WGPU_DLL AND NOT PS2_SDL_GPU)
            add_custom_command(TARGET ps2run POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PS2_WGPU_DLL}" "$<TARGET_FILE_DIR:ps2run>" VERBATIM)
        endif()
    endif()
    target_link_libraries(ps2run PRIVATE ps2game ps2runtime)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        target_sources(ps2run PRIVATE host/profile.cpp)
        target_compile_definitions(ps2run PRIVATE PS2_PROFILE)
    endif()
    if(TARGET SDL3::SDL3)
        target_sources(ps2run PRIVATE host/window.cpp host/player.cpp host/controls.cpp)
        target_compile_definitions(ps2run PRIVATE PS2_WINDOW)
        target_link_libraries(ps2run PRIVATE SDL3::SDL3)
        set(PS2_SDL3_ENABLED ON CACHE BOOL "Native SDL3 window support" FORCE)
        if(WIN32 AND TARGET SDL3::SDL3-shared)
            get_target_property(PS2_SDL3_TYPE SDL3::SDL3 TYPE)
            if(PS2_SDL3_TYPE STREQUAL "SHARED_LIBRARY")
                add_custom_command(TARGET ps2run POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:SDL3::SDL3>" "$<TARGET_FILE_DIR:ps2run>" VERBATIM)
            endif()
        endif()
    else()
        set(PS2_SDL3_ENABLED OFF CACHE BOOL "Native SDL3 window support" FORCE)
    endif()
endif()
