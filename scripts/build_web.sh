#!/bin/bash
# Builds the web version of a recompiled game into build/web-<game>.
# usage: scripts/build_web.sh <game folder under games/> [emsdk dir]
# The page draws through SDL_GPU, with a wasm SDL package built on first use or
# taken from PS2_WEB_SDL3_DIR. PS2_WEB_GS_BACKEND=wgpu builds the older direct
# WebGPU renderer instead.
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
game=${1:-gt4}
emsdk=${2:-${EMSDK:-$here/tools/emsdk}}
out="$here/build/web-$game"
boot=$(sed -n 's/^BOOT2 *= *//p' "$here/games/$game/disc/SYSTEM.CNF" | tr -d '\r')
elf=$(ls "$here/games/$game/patched/"* 2>/dev/null | head -1)
[ -n "$elf" ] || elf="$here/games/$game/core.elf"
if [ ! -f "$elf" ]; then
    name=${boot#*\\}
    elf="$here/games/$game/disc/${name%;*}"
fi
mkdir -p "$out"
printf '%s\n' "$boot" > "$out/boot.txt"
source "$emsdk/emsdk_env.sh" > /dev/null 2>&1
case "${PS2_WEB_GS_BACKEND:-sdl}" in
    sdl) ROOT="$here"
         . "$here/scripts/sdl.sh"
         web_sdl_flags "$emsdk"
         gpu_flags=(-DPS2_SDL_GPU=ON -DPS2_NATIVE_WGPU=OFF "${sdl_flags[@]}") ;;
    wgpu) gpu_flags=(-DPS2_SDL_GPU=OFF -DPS2_NATIVE_WGPU=OFF) ;;
    *) echo "invalid PS2_WEB_GS_BACKEND (expected sdl or wgpu)" >&2; exit 2 ;;
esac
emcmake cmake -S "$here" -B "$out" -G Ninja -DCMAKE_BUILD_TYPE=Release "${gpu_flags[@]}" \
    -DPS2_GENERATED="$here/generated/$game" -DPS2_WEB_ELF="$elf" -DPS2_WEB_BOOT_FILE="$out/boot.txt" \
    -DPS2_WEB_PATCHES="$([ -f "$here/games/$game/patches.txt" ] && echo "$here/games/$game/patches.txt")"
ninja -C "$out" ps2web
gzip -kf9 "$out/ps2web.wasm" "$out/ps2web.data" "$out/ps2web.js"
printf 'built %s/ps2web.html; serve it with scripts/serve.py %q %q\n' "$out" "build/web-$game" "games/$game/disc.iso"
