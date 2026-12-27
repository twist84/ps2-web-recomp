#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
EMSDK="${EMSDK:-$ROOT/tools/emsdk}"
EMSDK_VERSION="6.0.11"
web=1
backend=""
while [ $# -gt 0 ]; do
  case "$1" in
    --native-only) web=0 ;;
    --gs-backend) [ $# -ge 2 ] || { echo "--gs-backend needs a value" >&2; exit 2; }; backend="$2"; shift ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
  shift
done
. "$ROOT/scripts/cxx.sh"
. "$ROOT/scripts/sdl.sh"
[ -n "$backend" ] || backend=$(default_native_backend)
case "$backend" in
  sdl|wgpu|software) ;;
  *) echo "invalid native GS backend: $backend (expected sdl, wgpu or software)" >&2; exit 2 ;;
esac

if [ "$web" = 1 ] && [ ! -f "$EMSDK/emsdk_env.sh" ]; then
  echo "== installing the Emscripten SDK $EMSDK_VERSION into $EMSDK"
  mkdir -p "$(dirname "$EMSDK")"
  git clone https://github.com/emscripten-core/emsdk.git "$EMSDK"
  "$EMSDK/emsdk" install "$EMSDK_VERSION"
  "$EMSDK/emsdk" activate "$EMSDK_VERSION"
fi

if [ "$backend" = wgpu ] && [ ! -f "$ROOT/third_party/wgpu-native/lib/libwgpu_native.a" ]; then
  echo "== fetching wgpu-native for the native runner"
  "$ROOT/scripts/fetch_wgpu.sh"
fi
[ "$backend" != sdl ] || native_sdl_flags

# Translation tools do not need a native GPU library.
cmake -S "$ROOT" -B "$ROOT/build/tools" -G Ninja -DCMAKE_BUILD_TYPE=Release "${cxx_flags[@]}" -DPS2_SDL_GPU=OFF -DPS2_NATIVE_WGPU=OFF > /dev/null
ninja -C "$ROOT/build/tools" eerecomp vurecomp
echo "== ready"
