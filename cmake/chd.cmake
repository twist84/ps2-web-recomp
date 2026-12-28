# ps2chd, which unpacks a CHD disc image into an ISO for ps2ctl. Few people need
# it, so libchdr is only downloaded and compiled once one is added.
include(ExternalProject)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

set(PS2_CHD_WORK "${CMAKE_BINARY_DIR}/chd")
set(PS2_CHD_LIBRARIES chdr-static chdr-lzma miniz zstd)
if(MSVC)
    list(TRANSFORM PS2_CHD_LIBRARIES REPLACE "(.+)" "${PS2_CHD_WORK}/install/lib/\\1.lib")
else()
    list(TRANSFORM PS2_CHD_LIBRARIES REPLACE "(.+)" "${PS2_CHD_WORK}/install/lib/lib\\1.a")
endif()
set(PS2_CHD_CONFIG Release)
if(MSVC AND CMAKE_BUILD_TYPE)
    # The C runtimes of debug and release code do not mix.
    set(PS2_CHD_CONFIG ${CMAKE_BUILD_TYPE})
endif()
set(PS2_CHD_OPTIONS
    -DCMAKE_BUILD_TYPE=${PS2_CHD_CONFIG}
    "-DCMAKE_INSTALL_PREFIX=${PS2_CHD_WORK}/install"
    -DCMAKE_INSTALL_LIBDIR=lib
    -DBUILD_SHARED_LIBS=OFF -DINSTALL_STATIC_LIBS=ON -DWITH_LZMA_ASM=OFF)
if(MSVC)
    # This project has no C compiler. A GCC on PATH must not become libchdr's.
    list(APPEND PS2_CHD_OPTIONS "-DCMAKE_C_COMPILER=${CMAKE_CXX_COMPILER}")
endif()
foreach(name IN ITEMS CMAKE_TOOLCHAIN_FILE CMAKE_OSX_ARCHITECTURES CMAKE_OSX_DEPLOYMENT_TARGET
                      CMAKE_OSX_SYSROOT CMAKE_MSVC_RUNTIME_LIBRARY)
    if(${name})
        string(REPLACE ";" "|" value "${${name}}")
        list(APPEND PS2_CHD_OPTIONS "-D${name}=${value}")
    endif()
endforeach()
ExternalProject_Add(ps2_chd_library
    EXCLUDE_FROM_ALL TRUE
    PREFIX "${PS2_CHD_WORK}/project"
    SOURCE_DIR "${PS2_CHD_WORK}/source"
    BINARY_DIR "${PS2_CHD_WORK}/build"
    URL https://github.com/rtissera/libchdr/archive/refs/tags/v0.3.0.tar.gz
    URL_HASH SHA256=313f6bf5537e2494daa3daa8a931a2536fc4f2b8312c07e3c3d5324d2052fa20
    DOWNLOAD_NO_PROGRESS TRUE
    LIST_SEPARATOR "|"
    CMAKE_ARGS ${PS2_CHD_OPTIONS}
    BUILD_BYPRODUCTS ${PS2_CHD_LIBRARIES})

add_executable(ps2chd EXCLUDE_FROM_ALL host/chd_to_iso.cpp)
target_compile_features(ps2chd PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(ps2chd PRIVATE /W4 /WX /permissive-)
else()
    target_compile_options(ps2chd PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
add_dependencies(ps2chd ps2_chd_library)
target_include_directories(ps2chd SYSTEM PRIVATE "${PS2_CHD_WORK}/source/include")
target_link_libraries(ps2chd PRIVATE ${PS2_CHD_LIBRARIES})
