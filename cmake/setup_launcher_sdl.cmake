cmake_minimum_required(VERSION 3.20)
# Preserve the launcher's existing managed package and receipt paths.
if(NOT DEFINED PS2_ROOT)
    message(FATAL_ERROR "PS2_ROOT is required")
endif()
set(PS2_SDL_WORK_DIR "${PS2_ROOT}/build/workbench")
include("${CMAKE_CURRENT_LIST_DIR}/setup_sdl_webgpu.cmake")
