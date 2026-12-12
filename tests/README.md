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
