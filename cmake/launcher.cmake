# ps2launcher, the desktop window around ps2ctl. Nothing here runs until the
# launcher itself is built: only then are Dear ImGui and a small static SDL3
# downloaded and compiled. That SDL is separate from the one with the GPU driver
# that games use, because the launcher is what sets that one up.
include(ExternalProject)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

set(PS2_LAUNCHER_WORK "${CMAKE_BINARY_DIR}/launcher")
set(PS2_IMGUI_DIR "${PS2_LAUNCHER_WORK}/imgui")
set(PS2_LAUNCHER_SDL_DIR "${PS2_LAUNCHER_WORK}/sdl-install")
set(PS2_IMGUI_SOURCES
    imgui.cpp imgui_draw.cpp imgui_tables.cpp imgui_widgets.cpp
    backends/imgui_impl_sdl3.cpp backends/imgui_impl_sdlrenderer3.cpp misc/cpp/imgui_stdlib.cpp)
list(TRANSFORM PS2_IMGUI_SOURCES PREPEND "${PS2_IMGUI_DIR}/")

ExternalProject_Add(ps2_launcher_imgui
    EXCLUDE_FROM_ALL TRUE
    PREFIX "${PS2_LAUNCHER_WORK}/imgui-project"
    SOURCE_DIR "${PS2_IMGUI_DIR}"
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.93.1.tar.gz
    URL_HASH SHA256=ab054563b427b32d3096a1bd975813d355aaabecfeb537f13cfda9d1dedfe2af
    DOWNLOAD_NO_PROGRESS TRUE
    CONFIGURE_COMMAND "" BUILD_COMMAND "" INSTALL_COMMAND ""
    BUILD_BYPRODUCTS ${PS2_IMGUI_SOURCES})

if(MSVC)
    set(PS2_LAUNCHER_SDL_LIBRARY "${PS2_LAUNCHER_SDL_DIR}/lib/SDL3-static.lib")
else()
    set(PS2_LAUNCHER_SDL_LIBRARY "${PS2_LAUNCHER_SDL_DIR}/lib/libSDL3.a")
endif()
set(PS2_LAUNCHER_SDL_CONFIG Release)
if(MSVC AND CMAKE_BUILD_TYPE)
    # The C runtimes of debug and release code do not mix.
    set(PS2_LAUNCHER_SDL_CONFIG ${CMAKE_BUILD_TYPE})
endif()
set(PS2_LAUNCHER_SDL_OPTIONS
    -DCMAKE_BUILD_TYPE=${PS2_LAUNCHER_SDL_CONFIG}
    "-DCMAKE_INSTALL_PREFIX=${PS2_LAUNCHER_SDL_DIR}"
    -DCMAKE_INSTALL_LIBDIR=lib
    -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TESTS=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_EXAMPLES=OFF
    -DSDL_INSTALL_DOCS=OFF
    -DSDL_AUDIO=OFF -DSDL_GPU=OFF -DSDL_CAMERA=OFF -DSDL_HAPTIC=OFF -DSDL_HIDAPI_LIBUSB=OFF
    # Named although they are the defaults, because build folders from before have them off.
    -DSDL_JOYSTICK=ON -DSDL_HIDAPI=ON -DSDL_HIDAPI_JOYSTICK=ON
    -DSDL_POWER=OFF -DSDL_SENSOR=OFF -DSDL_TRAY=OFF)
if(MSVC)
    # This project has no C compiler. A GCC on PATH must not become SDL's.
    list(APPEND PS2_LAUNCHER_SDL_OPTIONS "-DCMAKE_C_COMPILER=${CMAKE_CXX_COMPILER}")
endif()
foreach(name IN ITEMS CMAKE_TOOLCHAIN_FILE CMAKE_OSX_ARCHITECTURES CMAKE_OSX_DEPLOYMENT_TARGET
                      CMAKE_OSX_SYSROOT CMAKE_MSVC_RUNTIME_LIBRARY)
    if(${name})
        list(APPEND PS2_LAUNCHER_SDL_OPTIONS "-D${name}=${${name}}")
    endif()
endforeach()
ExternalProject_Add(ps2_launcher_sdl_build
    EXCLUDE_FROM_ALL TRUE
    PREFIX "${PS2_LAUNCHER_WORK}/sdl-project"
    # SDL's own CMake code trips over a build folder whose name merely begins
    # with the source folder's, as the default names do.
    SOURCE_DIR "${PS2_LAUNCHER_WORK}/sdl-source"
    BINARY_DIR "${PS2_LAUNCHER_WORK}/sdl-build"
    URL https://github.com/libsdl-org/SDL/releases/download/release-3.4.8/SDL3-3.4.8.tar.gz
    URL_HASH SHA256=e9fff7467fb60f037e6708da18b25560649e4c63edc2a69bb871b960d9cbfbba
    DOWNLOAD_NO_PROGRESS TRUE
    LIST_SEPARATOR "|"
    CMAKE_ARGS ${PS2_LAUNCHER_SDL_OPTIONS}
    BUILD_BYPRODUCTS "${PS2_LAUNCHER_SDL_LIBRARY}")

add_library(ps2_launcher_sdl INTERFACE)
add_dependencies(ps2_launcher_sdl ps2_launcher_sdl_build)
target_include_directories(ps2_launcher_sdl SYSTEM INTERFACE "${PS2_LAUNCHER_SDL_DIR}/include")
target_link_libraries(ps2_launcher_sdl INTERFACE "${PS2_LAUNCHER_SDL_LIBRARY}")
if(WIN32)
    target_link_libraries(ps2_launcher_sdl INTERFACE
        kernel32 user32 gdi32 winmm imm32 ole32 oleaut32 version uuid advapi32 setupapi shell32 dinput8)
elseif(APPLE)
    foreach(framework IN ITEMS Carbon Cocoa CoreFoundation CoreGraphics CoreMedia CoreVideo Foundation ForceFeedback GameController IOKit
                               Metal QuartzCore)
        target_link_libraries(ps2_launcher_sdl INTERFACE "-framework ${framework}")
    endforeach()
    target_link_libraries(ps2_launcher_sdl INTERFACE "-weak_framework UniformTypeIdentifiers" "-weak_framework CoreHaptics" iconv)
else()
    target_link_libraries(ps2_launcher_sdl INTERFACE Threads::Threads m ${CMAKE_DL_LIBS})
endif()

# Dear ImGui keeps its own warnings to itself.
add_library(ps2_launcher_gui STATIC EXCLUDE_FROM_ALL ${PS2_IMGUI_SOURCES})
add_dependencies(ps2_launcher_gui ps2_launcher_imgui)
target_include_directories(ps2_launcher_gui SYSTEM PUBLIC
    "${PS2_IMGUI_DIR}" "${PS2_IMGUI_DIR}/backends" "${PS2_IMGUI_DIR}/misc/cpp")
target_link_libraries(ps2_launcher_gui PUBLIC ps2_launcher_sdl)

function(ps2_launcher_target target)
    target_compile_features(${target} PRIVATE cxx_std_23)
    target_include_directories(${target} PRIVATE host)
    if(WIN32)
        target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /WX /permissive- /utf-8)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
endfunction()

add_executable(ps2launcher WIN32 EXCLUDE_FROM_ALL
    host/launcher.cpp host/launcher_image.cpp host/launcher_notice.cpp host/launcher_process.cpp host/controls.cpp host/patches.cpp)
ps2_launcher_target(ps2launcher)
# For stb_image.h
target_include_directories(ps2launcher SYSTEM PRIVATE "${PS2_LAUNCHER_WORK}/sdl-source/src/video")
add_dependencies(ps2launcher ps2ctl)
target_compile_definitions(ps2launcher PRIVATE
    "PS2_SOURCE_DIR=\"${PS2_SOURCE_DIR_NORMALIZED}\""
    "PS2_CMAKE_PATH=\"${CMAKE_COMMAND}\""
    "PS2_BUILD_TOOL=\"${CMAKE_MAKE_PROGRAM}\""
    "PS2_LAUNCHER_FONTS=\"${PS2_IMGUI_DIR}/misc/fonts\"")
target_link_libraries(ps2launcher PRIVATE ps2_launcher_gui)
