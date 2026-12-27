# Sourced by setup.sh, port.sh and build_web.sh, with ROOT set: picks the GS
# backend and provides the pinned SDL3 with its WebGPU driver that SDL_GPU needs.

# SDL_GPU is the default wherever cmake/setup_sdl_webgpu.cmake can build its SDL.
# SDL turns its WebGPU driver off on macOS, Dawn has no Linux package for other
# processors, and that package needs the libstdc++ of GCC 13, which cxx.sh
# replaces with libc++ on older systems. Those keep wgpu-native.
# Call after sourcing cxx.sh.
default_native_backend() {
  if [ -n "${PS2_NATIVE_GS_BACKEND:-}" ]; then
    echo "$PS2_NATIVE_GS_BACKEND"
  elif [ -n "${PS2_NATIVE_SDL3_DIR:-}" ]; then
    echo sdl
  elif [ "$(uname -s)-$(uname -m)" = Linux-x86_64 ] && [[ " ${cxx_flags[*]} " != *libc++* ]]; then
    echo sdl
  else
    echo wgpu
  fi
}

# Sets sdl_flags to the CMake arguments that find the SDL package for the native
# runner. PS2_NATIVE_SDL3_DIR and PS2_DAWN_DIR name packages of your own.
native_sdl_flags() {
  local sdl="${PS2_NATIVE_SDL3_DIR:-}" dawn="${PS2_DAWN_DIR:-}" cxx=()
  if [ -z "$sdl" ]; then
    [ ${#cxx_flags[@]} -eq 0 ] || cxx=(-DPS2_CXX_COMPILER="${cxx_flags[0]#*=}")
    setup_sdl native "${cxx[@]}"
    sdl=$(< "$ROOT/build/sdl3-native-dir.txt")
    dawn=$(< "$ROOT/build/dawn-dir.txt")
  fi
  sdl_flags=(-DSDL3_DIR="$sdl")
  [ -z "$dawn" ] || sdl_flags+=(-DDawn_DIR="$dawn")
}

# The same for the page, built with the Emscripten SDK in $1. PS2_WEB_SDL3_DIR
# names a wasm package of your own.
web_sdl_flags() {
  local sdl="${PS2_WEB_SDL3_DIR:-}"
  if [ -z "$sdl" ]; then
    setup_sdl web -DPS2_WASM=ON -DPS2_EMSDK="$1"
    sdl=$(< "$ROOT/build/sdl3-web-dir.txt")
  fi
  sdl_flags=(-DSDL3_DIR="$sdl")
}

setup_sdl() {
  local kind=$1 log="$ROOT/build/sdl3-$1.log"
  shift
  mkdir -p "$ROOT/build"
  cmake -DPS2_ROOT="$ROOT" "$@" -DPS2_CHECK_ONLY=ON -P "$ROOT/cmake/setup_sdl_webgpu.cmake" > /dev/null 2>&1 && return
  echo "== building SDL3 with its WebGPU driver ($kind), log in build/sdl3-$kind.log"
  cmake -DPS2_ROOT="$ROOT" "$@" -P "$ROOT/cmake/setup_sdl_webgpu.cmake" > "$log" 2>&1 || {
    tail -30 "$log" >&2
    echo "building SDL3 failed; --gs-backend wgpu (native) or PS2_WEB_GS_BACKEND=wgpu (page) builds without it" >&2
    return 1
  }
}
