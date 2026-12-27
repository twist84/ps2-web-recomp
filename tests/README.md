# Recompiler regressions

These tests construct small ELF files from synthetic instructions and need no
game data. Build the recompiler and run them from the repository root:

```sh
cmake -S . -B build/tools -DCMAKE_BUILD_TYPE=Release
cmake --build build/tools --target eerecomp
python3 tests/analysis_tailcall.py
python3 tests/elf_bss.py
python3 tests/codegen_fallthrough.py
```

Each script accepts `--recompiler /path/to/eerecomp` to check another build.
The fallthrough test also uses `clang++` or `g++` from `PATH` to check that the
generated C++ compiles.

The VU recompiler has a similar test, which compiles its output natively and runs
its WebAssembly in Node. It takes the compiler as an argument, `clang++` by default:

```sh
python3 tests/vu_codegen.py
```

## Workbench

`workbench_test.py` runs `ps2ctl` on synthetic discs, executables and page builds.
Porting happens in a temporary checkout (`PS2CTL_ROOT`) with stand-ins for CMake
and the recompiler, so it checks which program is translated with which options,
that a linked disc image is never written, and what the server answers, not the
translation itself. With `PS2_BUILD_TESTS=ON`, CTest runs it as `workbench`.

```sh
cmake -S . -B build/workbench -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/workbench --target ps2ctl
python3 tests/workbench_test.py
```

## SDL3 WebGPU qualification workflow

The `SDL3 WebGPU qualification` workflow runs the Linux native tests against
pinned SDL and Dawn releases and the Emscripten tests in Chromium using a
software GPU. The native job uses Clang because the VU implementation requires
Clang vector intrinsics. CI launches headed Chromium under Xvfb with explicit
GPU selection; each fixture gets a fresh browser process. A separate
JavaScript canvas clear, same-submission GPU texture readback and resize
preflight selects a working WebGPU canvas configuration before SDL
qualification. The pixel comparison reads the rendered texture before it
expires; it is not a compositor screenshot. No configuration
passing the preflight means failure, not a skipped presentation test. Both jobs require GPU execution rather than accepting skipped
tests. The browser job also links the actual player with synthetic registration
stubs (no game is run). It checks offscreen rendering and real swapchain
submission before and after resize. This is not hardware or retail-game parity;
macOS, physical GPUs and full player UI behavior still require qualification.

Locally, with the browser fixture built, install Playwright into a build
directory and run the same browser harness:

```sh
npm install --prefix build/browser-test --no-save playwright@1.66.0
build/browser-test/node_modules/.bin/playwright install chromium
PS2_PLAYWRIGHT_DIR=build/browser-test node tests/run_sdl_gpu_browser.mjs build/sdl-gpu-web-test
```

## Native backend selection

Configure native SDL_GPU with `-DPS2_SDL_GPU=ON -DPS2_NATIVE_WGPU=OFF` and
the SDL package from `cmake/setup_sdl_webgpu.cmake`, as the main README shows. This configuration needs no
wgpu-native archive. Configure with both options OFF to verify the software-only
build even when a wgpu-native archive is present. `ps2ctl port`
accepts `--gs-backend sdl|wgpu|software` and reconfigures an existing native
build on a selection change.

## Browser SDL_GPU offscreen qualification

With the wasm SDL package described in the main README, configure a
game-independent build and serve the generated test page:

```sh
source tools/emsdk/emsdk_env.sh
emcmake cmake -S . -B build/sdl-gpu-web-test -G Ninja \
  -DPS2_SDL_GPU=ON -DPS2_BUILD_TESTS=ON -DSDL3_DIR="$(cat build/sdl3-web-dir.txt)"
cmake --build build/sdl-gpu-web-test --target sdl_gpu_web_test
```

Serve the HTML, JS and Wasm with cross-origin isolation headers (COOP
same-origin, COEP require-corp), as for the threaded game build. Open
`sdl_gpu_web_test.html` in a JSPI/WebGPU-capable browser. A missing driver is
a failure, not a skip. Success prints "SDL_GPU browser offscreen regressions
passed". This exercises the same synthetic compute and transfer fixtures as
the native test, at the default 1× scale, without claiming the canvas.

Build `sdl_gpu_web_present_test` in the same configuration and open its HTML
page to exercise SDL's actual browser swapchain. Before and after a 320×240 to
480×270 resize it submits 64 frames without waiting, the first time behind a
queue already filled with compute work, and requires every frame to be shown
after bounded waits and finished submissions to be released. It logs "SDL_GPU browser presentation and resize passed".
This does not replace visual comparison of the full game shell, fullscreen,
copy fallback, streaming and video effects.

## Native SDL_GPU tests

Build `sdl_gpu_test` with `PS2_BUILD_TESTS=ON` and `PS2_SDL_GPU=ON` using SDL
with its Dawn driver enabled. To require native WebGPU without a desktop,
run the offscreen tests with both field blending settings.

```sh
export PS2_REQUIRE_SDL_GPU=1
unset PS2_NO_DEINTERLACE
ctest --test-dir build/sdl-gpu-mygame -R '^sdl_gpu_[123]x$' --output-on-failure
PS2_NO_DEINTERLACE=1 ctest --test-dir build/sdl-gpu-mygame -R '^sdl_gpu_[123]x$' --output-on-failure
```

These tests use the same graphics pipeline and render commands as the window
path, with a 64-pixel-wide RGBA target for aligned readback. They check both
fields, the viewport borders and a partial VRAM download with guard words.
The deferred readback test overwrites the source after submission, checks that
only the matching request can publish the original pixels once, and verifies
that superseding a request or restoring state leaves abandoned destinations
untouched. The asynchronous display test checks delayed frame publication,
resized frame dimensions and pixels, and invalidation after restoring VRAM.
The SDL renderer fallback uses three fence-backed staging slots without
waiting for unfinished frames.

The staging reuse regression submits two writes to the same scratch range,
with separate pending snapshots, then verifies both results and staging reuse.
It also checks geometric growth and a one-off upload larger than 4 MiB without
increasing the retained capacity. Counts measure application transfer-buffer
handles, not internal SDL backing allocations.

The compact-uniform regression checks the 48-byte payload size, geometric
command-data growth, buffer reuse and the uploaded tail word. The optional
Dawn shader test binds an actual 48-byte uniform buffer for display.

The fused readback regression checks a save-state capture after a queued upload,
including the full scaled VRAM contents and active CLUT, followed by a guarded
partial VRAM download and synchronous display. Each must complete in one
readback submission fused with pending compute (excluding any necessary
uniform-capacity command-buffer splits).

The decode coalescing regression checks a three-dispatch sequence in both
modes. The first two destinations are disjoint; the third overlaps both.
It requires identical decoded pixels and a reduction from three compute
passes to two without removing the required overlap boundary.

The upload regression rotates 16 textures across three passes. It starts
the empty cache 64 KiB from its end to exercise wrapping, checks every
destination word, and requires all 16 textures to remain cached after
insertion with one staging batch per pass.
On a desktop, run `ctest --test-dir build/sdl-gpu-mygame -R '^sdl_gpu_present($|_)' -V`
to exercise the actual window swapchain in automatic, VSync, immediate and
mailbox modes. Unsupported explicit modes may fall back to VSync. The
mode-selection regression also checks preference and fallback without a window.

## Optional offscreen SDL_GPU shader test

After building the SDL_GPU configuration described in the main README, run
the following from the repository root. This installs Dawn's Node binding
only in the build directory. A WebGPU adapter is required. Mesa lavapipe
works on Linux without a physical GPU.

```sh
npm install --prefix build/sdl-gpu-mygame --no-save --ignore-scripts webgpu@0.6.2
node tests/sdl_gpu_offscreen.mjs build/sdl-gpu-mygame
```

The test reads the embedded WGSL from the build directory, creates all nine
compute pipelines at scales 1 through 3 and runs the display and blit shaders
with and without field blending. It compares 3,276 pixels against expected
values. Run the native CTests separately to cover SDL device creation,
transfers, window management and swapchain presentation.
