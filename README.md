# PS2 Web Recomp

<a href="https://news.ycombinator.com/item?id=50052251"><img src="https://hackergit.org/badge/snuri00/ps2-web-recomp.svg" alt="Hacker News" height="20"></a>

PlayStation 2 games running in the browser through static recompilation. The game's Emotion Engine machine code is translated ahead of time into C++ and compiled to WebAssembly, so the main CPU is never interpreted; the rest of the console, its operating system and hardware, is emulated by a runtime that draws with WebGPU.

<p align="center">
  <img src="docs/media/demo.webp" alt="Gran Turismo 4 running in a browser" width="720">
  <br>
  <a href="docs/media/demo.mp4">Watch the full recording (1:24)</a>
</p>

This is the sibling of [psp-web-recomp](https://github.com/snuri00/psp-web-recomp) and follows the same method. The first title brought up this way is Gran Turismo 4, chosen because it is one of the most demanding games on the system: it leans on both vector units, on exact floating point behaviour for its replays and license tests, and on graphics tricks that read rendered images back as palettes. It plays from boot through the opening movie, the menus and races, with music and sound effects, and saves to a memory card kept in the browser. A race runs at full speed, 50 frames per second for this PAL release, in Chrome on a laptop's integrated GPU at twice the PS2's resolution, which is how the recording above was made.

God of War II followed through the same scripts. It needed no game-specific code, but it found two bugs that Gran Turismo 4 had never triggered, one in the recompiler and one in the vector unit timing, and a few missing pieces of the PS2's input/output processor. It now plays from the menus through its cutscenes into combat, and holds 60 frames per second in heavy combat at the PS2's resolution in Chrome. At twice the resolution it runs at 48 to 60, limited by the laptop's integrated GPU.

No game data is included here. You bring a disc image of a game you own, and the scripts in this repository turn it into a web page on your machine.

## How it works

**Recompilation.** `eerecomp` reads the game's executable, follows its control flow to find the functions and emits C++ for them in units of 16 KiB of guest code. The output keeps the R5900's quirks: 128-bit registers and the multimedia instructions that work on them, branch delay slots, the PS2's floating point unit, which has no infinities or denormals and rounds differently from IEEE, and vector unit 0 used as a coprocessor. Jumps between units become tail calls, and a thread switch unwinds the host stack and resumes at the guest address, so the generated code never needs a stack per guest thread.

**A small PS2 kernel.** The EE side of the operating system is answered by high-level emulation: threads, semaphores, interrupt handlers for the DMA controller and the vertical blank, alarms, and the SIF channel that connects the main CPU to the I/O processor. The I/O processor runs the game's own IRX modules, the sound driver, the disc streaming code and the controller and memory card drivers that ship on the disc, on an interpreter of its R3000 CPU, while the IOP kernel and the libraries those modules call are reimplemented in C++. The disc is read over HTTP Range requests, so only the executable is downloaded up front.

**Vector units.** Most of a PS2 game's 3D work happens in microprograms the game uploads to vector unit 1. They run with the pipeline delays of the MAC, status and clip flags modelled, because games schedule their code around them, and with the PS2's float rules for special values: no infinities or NaNs, denormals flushed to zero and overflow clamped to the largest float. The arithmetic itself is the host's, so a result can differ from the console's in its last bit; the console truncates where the host rounds, and its multiplier is not exact. Microprograms seen during a test run are compiled ahead of time into SIMD C++; any the page meets for the first time are translated into a WebAssembly module on the spot, which takes a few milliseconds per program.

**Graphics.** The Graphics Synthesizer's 4 MB of video memory lives on the GPU, in its native swizzled layouts, and drawing is done by WebGPU compute shaders: triangles are binned into tiles and rasterized with the GS's own rules for texturing, palettes, alpha blending, depth and destination alpha tests. Because everything stays in GS memory, effects that render into a texture or reinterpret a framebuffer as a palette work the way they do on the console. The internal resolution can be one, two or three times the native one. A software rasterizer of the same GS remains as the reference the GPU output is compared against.

**Threads.** The emulation runs in a worker, vector unit 1 has a worker of its own the way it runs in parallel on the console, and the GS commands go through a ring buffer to the page thread, which owns the WebGPU device.

**Sound and movies.** The SPU2 is reimplemented with its 48 voices of ADPCM, ADSR envelopes and the streaming DMA games use for music, and its output goes to an AudioWorklet through shared memory. Movies are decoded by an implementation of the IPU, the PS2's MPEG-2 decoder.

## Lessons from making it fast

The first race ran at 3 frames per second natively, with a software rasterizer and an interpreter for vector unit 1. Moving the GS to WebGPU compute shaders and compiling the vector unit programs brought it to about 70 natively, and most of the remaining work was about where the browser spent its time rather than the emulation.

The first version of the GPU renderer submitted around 650 compute dispatches per frame, because every texture upload and palette load split the batch of triangles around it. Hoisting uploads ahead of the triangles that do not depend on them, with the same output, brought that to about 80.

Gran Turismo 4 uploads the same 3 MB of textures every frame of a race. GS memory is swapped between frames, so the uploads cannot simply be skipped, but a 16 MB cache of recently uploaded contents on the GPU lets most of them be served without crossing from WebAssembly to the GPU again, which cut the data sent per frame by about 60 percent.

At three times the native resolution the frame rate dropped to 23. Profiling the shader showed that the per-triangle setup was being loaded after a branch that differed between threads, which made the whole setup divergent, and that uploads split into 1 MB pieces blocked Chrome's page thread. Loading the setup uniformly and writing each frame's data in one piece brought three times the resolution to 48 to 50 frames per second on the same integrated GPU.

The browser's own scheduling mattered too. Nested `setTimeout` calls are clamped to 4 ms, so the emulation loop now yields through a `MessageChannel` instead, and moving the emulation into a worker, so that the page thread only feeds the GPU, steadied a race that had wandered between 40 and 50 frames per second at a constant 50.

## A second game

God of War II went from an ISO to a page through `port.sh` with only generic changes, and each one was a bug or gap that the first game had simply not exercised.

It started with silence. The game's sound driver drives its tick from one of the I/O processor's hardware timers, which nothing had implemented, so the driver never mixed a sample. The intro after the difficulty menu was a mess of huge flat polygons, and when the gameplay was about to begin the game crashed after its render list ran past the end of memory and overwrote its own vertical blank handlers. Following a corrupted linked list back with hardware watchpoints led to the recompiler: when a branch was the last instruction of a 16 KiB unit, the path that does not take the branch continued in the next unit at the delay slot instead of after it, running that instruction twice, or running the instruction a branch-likely should have skipped. That fixed the crash and the game reached combat, still with giant polygons over parts of the screen. Those came from triangles that should have been culled. God of War II's microcode reads the clip flags three instructions after the `CLIP` that sets them, and the vector unit model made them visible only after four, which Gran Turismo 4, whose microcode always waits longer, could not have noticed.

Along the way it also needed a boot path like the BIOS gives, a module loaded from memory instead of the disc, and the scratchpad DMA's destination chain mode.

## Port a game of your own

You need git, CMake, Ninja, a C++20 compiler (clang is preferred and picked up automatically), Python 3, and 7-Zip if your disc image is in a `.7z`. Everything has been run on Linux on x86-64, and the scripts also build on macOS on Apple silicon, where the scripts need a newer bash than the system 3.2 (`brew install bash cmake ninja sevenzip`) and the native runner links wgpu-native against Metal. The first run installs the Emscripten SDK into `tools/emsdk`, or uses the one `EMSDK` points to, and builds a pinned SDL3 with its WebGPU driver into `build/sdl3-webgpu`, once for the page and once for the native runner, which takes a minute or two. With `--native-only` the script skips the browser build and never installs the SDK. On Linux SDL needs the X11 and Wayland development files, on Ubuntu 24.04:

```bash
sudo apt install libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxfixes-dev libxss-dev libxtst-dev libxrender-dev libwayland-dev libxkbcommon-dev libegl-dev libgl-dev
```

Expect about 300 MB of disk space per game for the generated code and the builds; an ISO is linked, not copied, while an archive or a BIN is unpacked into `games/<name>/disc.iso`.

```bash
git clone https://github.com/snuri00/ps2-web-recomp.git
cd ps2-web-recomp
scripts/port.sh mygame "My Game.iso"
python3 scripts/serve.py build/web-mygame games/mygame/disc.iso    # http://localhost:8620/
```

`port.sh` takes a disc image (an ISO, a CD dumped as BIN and CUE, or a ZIP or 7z archive holding one) and does the whole job. CD images with 2352-byte sectors are turned into an ISO on the way, so the BIN/CUE pair needs no converting by hand. It reads the boot program named in the disc's `SYSTEM.CNF`, translates its machine code to C++, and then runs the game headless a few times. Static analysis cannot see every function a game reaches through pointers, so each run writes down the addresses it could not find, the script adds them as entry points and translates again, until a run gets through without new ones. The same runs record the vector unit microprograms the game uploads, which are compiled ahead of time as well. Last it builds the page into `build/web-mygame` and the native runner into `build/native-mygame`. God of War II goes from ISO to page in three and a half minutes on an 8-core laptop.

The exploring runs press start and then cross every five seconds, which gets most games through their title screens, and put an empty memory card in slot 1 the way the page does, so they follow the path a player takes. `--press 900:cross` replaces that with your own inputs and `--frames` sets how long each run lasts. Frames from the last run land in `games/mygame/shots`, which is the quickest way to see how far a new game gets. `scripts/build_web.sh mygame` rebuilds only the page.

Playing finds what those runs missed. Code the translation lacks runs in an interpreter instead of stopping the game, and vector unit programs the build lacks are compiled on the fly in the page and interpreted natively. Both are written down for the next build: `serve.py build/web-mygame games/mygame/disc.iso --game games/mygame` keeps what the page meets, the native runner does the same on its own when it is started with `--window`, and `port.sh mygame "My Game.iso" --no-explore` then translates them.

Patch files made for PCSX2 work as well. `port.sh` prints the CRC that PCSX2 puts in a game's patch file name, and `--pnach SCUS-97481_2F123FD8.pnach --pnach-section "Widescreen 16:9"` applies the lines outside any section plus the sections you name, the way ticking them in PCSX2 does. Patches that land in the executable are written into it before it is translated, so patches to code take effect, and every patch is also written into memory at boot or every frame as its line asks.

A game may also rewrite its own code: its executable declares an executable segment with no file contents and unpacks a different image into it as the game goes, the way Kingdom Hearts II swaps the module running its boot and menus. No single translation of such a segment can be right, so the exploring runs capture each image the game puts there, translate one per distinct code, and the runtime serves a call into the window from the image whose code is actually in place, checking it word by word. Data in the window the game rewrites freely never matches wrong, and a recapture of a known image folds into the image of the same code.

Some games boot a small program that plays the intros and then starts the real game from another executable on the disc with `LoadExecPS2`. `port.sh` translates every executable on the disc that the boot program names, and the runtime switches to the right translation when the game asks for it.

About a dozen games have been tried since, and how far each gets varies. A game nobody has tried may still stop at a system call or an IOP library function that is not implemented, which the runner logs as `[sys] unhandled syscall` or `[iop] missing <library> #<n>`, or use a GS feature the renderer does not handle.

To check that a change broke nothing, `scripts/regress.sh record mygame` keeps the cycle count and the frame digests of a headless run, and `scripts/regress.sh` replays every game recorded that way and names the ones that differ.

## Launcher testing (stacked migration branch)

This branch combines the existing Windows launcher and native workbench with
PR #2. Workbench-created native and browser builds explicitly select
`PS2_SDL_GPU=ON` and `PS2_NATIVE_WGPU=OFF`. Run **Setup** to build the managed packages.
Setup reuses the downloaded Dawn archive and SDL checkout. Each installation
records its revision and patch versions in `ps2-sdl.manifest`. Play and
Rebuild refresh outdated managed packages automatically. The first launch
after upgrading from the individual receipts refreshes SDL once. Later
Ninja builds stage only missing or changed Dawn runtime DLLs.
Externally supplied SDL packages must include the equivalent surface fix.
Windows Setup also stages the matched DXC/DXIL pair and FXC runtime. Native
builds check the managed runtime directory before translating recorded VU1
programs and repair missing DLLs automatically using the same pinned setup.
Each native game build deploys these DLLs beside ps2run.exe, including incremental
builds. If a previously built runner lacks them, Play will rebuild/deploy them.
Existing SDL3 packages and generated game data are retained. Optional Vulkan-loader warnings can still occur
when Vulkan is not installed or discoverable; D3D12 is the intended Windows path. Existing native runners built without SDL_GPU are rejected and
rebuilt before Play. The setup can reuse preinstalled packages using
`PS2_NATIVE_SDL3_DIR`, `PS2_DAWN_DIR` and `PS2_WEB_SDL3_DIR`.
Use `PS2_REQUIRE_SDL_GPU=1` when testing native runs to reject GPU initialization
failure rather than silently using software rendering. SDL_GPU logs the actual
selected device name and driver information when available; GPU timing remains
unavailable. SDL_GPU now attempts direct canvas presentation by default in
Firefox as well as other browsers, using the existing capability probe and
copy fallback. Append `?copy` to explicitly request copy; the legacy backend
keeps its Firefox compatibility policy (`?direct` overrides it).
The browser status distinguishes
WebGPU compute from software GS and direct presentation from canvas copy.
The original launcher branch is unchanged.

### Windows desktop launcher

Use an x64 Visual Studio developer prompt with CMake and Ninja. The desktop target uses the Windows SDK and the MSVC ABI. Building it also builds the command-line workbench.

```cmd
cmake -S . -B build/workbench -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/workbench --target ps2launcher
start "" ".\build\workbench\ps2launcher.exe"
```

**Library** opens your existing profiles and remembers your last selection. Double-click a game or select **Play**. Native launches pick up newly recorded VU1 programs. The library counts recordings on disk and generated programs separately because the compiler also discovers jump targets. Use **Rebuild** after changing runtime sources.

Right-click a game or press **Shift+F10** for launch, patch, graphics, rebuild and folder actions.

- **Rename** (F2) changes the CLI ID, game folder, matching memory card and `generated/<id>` folder together. Use letters, digits, underscores and hyphens. Build caches stay under their original names.
- **Move** relocates the game folder to `<chosen folder>/<id>` on a local drive. Choose the repository's `games` folder to bring it back. A Windows directory junction keeps the CLI path working. Generated code and builds stay in the repository. Close other programs using the game before moving it and keep the destination drive connected.
- **Back up game** (`ps2ctl backup <id>`) creates a verified, timestamped ZIP in `backups/`. It includes `games/<id>/` (including the imported ISO and saves) and `generated/<id>/` when present. Builds are excluded. Install 7-Zip on PATH or use zip and unzip. Allow space for a full disc image.
- **Delete game** permanently removes the game data, including moved files, saves, generated code and per-game native and browser builds after confirmation. Backups and shared tools remain. The CLI equivalent requires `ps2ctl delete <id> --yes`. Close any other processes using the game first.

Select a game and open **Options** to choose internal resolution (1x, 2x or 3x), Scale2x texture upscaling and sprite UV clamping. **Save and play** launches immediately. **Save** applies the choices on the next native launch. **Defaults** selects 1x with both enhancements off. Save to keep those defaults.

Until the first save, the launcher reads `PS2_SCALE`, `PS2_TEXTURE_UPSCALE` and `PS2_SPRITE_CLAMP` from its environment. Saved settings live in `games/<name>/launcher-graphics.txt` and take precedence for native launches from the GUI. Changing them requires no rebuild or PNACH edits.

For first-time setup, choose **Setup**, browse to `clang-cl.exe`, and select **Set up native**. Then choose **Add game**, pick a disc image, adjust the suggested profile name if needed, and optionally select a PNACH file. **Import and play** builds the native version and starts it on success.

For browser play, run **Set up native + browser** once. Setup reuses an installed Emscripten SDK and compiles a small WebAssembly test even when the native tools are up to date. Wait for **Native and browser tools ready**. **Browser** builds the web target and starts its local server. Use **Stop server** when finished. **Open log** shows the full output for the current or most recent command. The launcher streams stdout and stderr through a pipe and appends complete lines in 40 ms batches. The **Follow output** button starts on. Switch it off to read earlier lines and back on to jump to the latest output. Each command replaces its own log in `build/workbench/launcher-*.log`.

Keep the launcher next to `ps2ctl.exe`. You can make a Windows shortcut to it. If a build from Explorer cannot find the Visual Studio tools, start the launcher from the developer prompt.

### Command-line workbench

You need CMake, Ninja and a C++23 compiler. Browser and native builds are supported from Windows, Linux and macOS. On Windows, `ps2ctl setup --llvm ROOT` saves the LLVM SDK root and builds pinned SDL3 with Dawn. Browser setup also builds a separate SDL3 wasm package. On Linux and macOS, install SDL3 with its WebGPU driver and set `PS2_NATIVE_SDL3_DIR` and `PS2_DAWN_DIR` to their CMake package directories. You can point the workbench at an existing Emscripten install with `EMSDK`. The workbench accepts ISO, raw BIN/CUE, ZIP and 7z disc images; 7-Zip must be on `PATH` for archive input. Expect about 300 MB of disk space per game for generated code and builds.

```bash
git clone https://github.com/snuri00/ps2-web-recomp.git
cd ps2-web-recomp
cmake -S . -B build/workbench -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/workbench --target ps2ctl
build/workbench/ps2ctl
```

`ps2ctl` is the single workbench entry point. Starting it without arguments
opens a guided launcher to set up tools, add a disc, play a prepared game,
start its browser build, or rebuild either target. The browser action starts
the isolated local server and opens the page. The launcher asks for an optional
PCSX2 PNACH file and enabled section while adding a game. For automation or
more control, `ps2ctl help` lists the direct commands; `ps2ctl port` accepts
`--frames`, `--rounds`, repeatable `--press`, `--state`, `--no-explore`,
`--native-only`, `--quick`, repeatable `--pnach`, and `--pnach-section`.
On Windows, provide the LLVM SDK root through `setup --llvm ROOT` (or the
interactive setup prompt). The workbench uses that SDK's `clang-cl.exe` for
the recompiler tools and native runner. Native play uses SDL3 for window, audio, controller input, GS compute and presentation. Porting
performs repeated discovery passes before building the browser and native
games; `--native-only` skips the browser build.

`ps2ctl port` reads the boot program from the disc's `SYSTEM.CNF`, extracts relocatable modules and referenced secondary executables, translates the code to C++, and explores the game in the native runner to discover code reached through pointers. Exploration also compiles recorded vector-unit programs, saves screenshots, and can start from a raw or gzip-compressed snapshot. Raw CD sectors are converted into ISO sectors automatically. The builds go into `build/web-mygame` and `build/native-mygame`.

The exploring runs press start and then cross every five seconds, and put an empty memory card in slot 1. `--frames 900` sets how long each run lasts. `ps2ctl build mygame` rebuilds the browser version; `ps2ctl build mygame --native` rebuilds the native version.

The lower-level script utilities are also available as native CLI commands:
`ps2ctl disc info|list|extract|modules|iso`, `ps2ctl core convert|dump`,
`ps2ctl pnach crc|apply`, and `ps2ctl windows list|capture|disc`. The windows
commands inspect executable code windows, capture them from RAM dumps, find
overlay images stored in AFS archives, seed window functions or pointers, and
split captures when window boundaries change.
Use `--extra FILE` to include windows that the ELF does not declare, and
`windows pointers --dry` to count address seeds without appending them.
`ps2ctl templates build <game>`
replaces MGS2/MGS3 stage-template extraction when zlib is available.
`ps2ctl report gpu <profile-file>` summarizes GPU profiles, and
`ps2ctl report cpu <ps2run> <profile-file>` summarizes CPU profiles using
the runner's symbols (`nm` must be available).
`ps2ctl capture-view <capture-dir>` builds the GS capture report and converts
its PPM screenshots to browser-viewable BMP images.
`ps2ctl regress record <game>` stores a deterministic native run and its frame
hashes; `ps2ctl regress [game...]` replays and compares recordings, including
recordings previously made by `scripts/regress.sh`.
`ps2ctl bench <game> <state...> [--frames N] [--scale N] [--gpu]` runs the
native save-state benchmark and prints CPU profiling and optional GPU reports.
`ps2ctl serve` accepts `--host` with an IPv4/IPv6 address or hostname,
`--record DIR` to redirect VU1 discovery output, and `--game DIR` to choose
where browser discoveries are saved. To serve a standalone build and disc,
use `ps2ctl serve --build DIR --disc IMAGE [port]`.

Run `ps2ctl run mygame` or select **Play in a native window**. The workbench builds a missing native runner from translated code and compiles new VU1 recordings on the next launch. Unchanged launches skip CMake. Use `ps2ctl run mygame --no-build` to play the existing build immediately. After changing runtime sources, use `ps2ctl build mygame --native` explicitly.

Native play and the browser server save newly encountered VU1 programs in `games/mygame/vu1/` by default. Both `ps2ctl build mygame --native` and `ps2ctl build mygame` translate these recordings automatically. The same applies to launcher rebuilds. Only new EE entry points require another port pass.

Playing finds what those runs missed. Code the translation lacks runs in an interpreter instead of stopping the game, and vector-unit programs the build lacks are compiled on the fly in the page and interpreted natively. `ps2ctl serve mygame` keeps discoveries from the browser for the next `ps2ctl port mygame "My Game.iso" --no-explore` run. Use `--host 0.0.0.0` to serve on all IPv4 interfaces or `--record DIR` to store discovered VU1 programs elsewhere.

### Changing PCSX2 patches

In the Windows library, choose **Patches**, browse to a PNACH file and select a section. **Apply and play** retranslates from the original cached ELF, rebuilds the native game and starts a fresh session. **Disable patches** restores the unmodified game and keeps the PNACH copy available for later use. Neither action copies the ISO or runs discovery. Do not load a save state made with a different code patch.

The launcher supports one named section at a time plus ungrouped writes. The CLI accepts repeated `--section` options for compatible groups. Use the section names printed by `list`.

```text
ps2ctl patches mygame list "myfile.pnach"
ps2ctl patches mygame apply "myfile.pnach" --section "My section"
ps2ctl run mygame
ps2ctl patches mygame clear
```

A single selected source is saved locally as `games/mygame/patch-source.pnach`. Native display follows a supported `gsaspectratio` setting (4:3, 16:9, 21:9 or 32:9). Browser builds use their own display controls. Rebuild the browser version after a change or use **Browser** in the launcher.

The native runtime accepts the selected patch list at boot or every frame. PNACH patches that modify executable bytes are applied before translation; other patches are recorded for the runtime.

A game may also rewrite its own code: its executable declares an executable segment with no file contents and unpacks a different image into it as the game goes, the way Kingdom Hearts II swaps the module running its boot and menus. No single translation of such a segment can be right, so each distinct image needs its own translated module, and the runtime selects the matching image by checking its code. `ps2ctl port` scans AFS archives for overlay images, captures active images from exploration dumps, seeds their functions, and retranslates when it finds new images. The `windows` commands also expose those operations directly for manual analysis.

Some games boot a small program that plays the intros and then starts the real game from another executable on the disc with `LoadExecPS2`. The port flow scans for secondary ELF filenames referenced by the boot executable, translates those programs, and switches to the right translation when the game requests it.

About a dozen games have been tried since, and how far each gets varies. A game nobody has tried may still stop at a system call or an IOP library function that is not implemented, which the runner logs as `[sys] unhandled syscall` or `[iop] missing <library> #<n>`, or use a GS feature the renderer does not handle.

To check that a change broke nothing, `ps2ctl regress record mygame` keeps the cycle count and frame digests of a headless run; `ps2ctl regress` replays every saved recording and names games that differ.

## Browsers

The page needs WebGPU for the GPU renderer. Chrome and Edge have it on Windows and macOS. On Linux it is off by default in Chrome and Chromium: turn on `chrome://flags/#enable-unsafe-webgpu` and `chrome://flags/#enable-vulkan` and restart the browser, as the page tells you when it finds no usable adapter. Without WebGPU the software renderer takes over, which is fine for menus and far too slow for 3D. On laptops with two GPUs, a canvas drawn on the discrete GPU sometimes cannot be shown on the screen; the page tries both adapters and falls back to copying frames through a 2D canvas.

The keyboard maps the face buttons to Z (cross), X (circle), A (square) and S (triangle), the shoulders to Q, W, 1 and 2, start and select to Enter and Backspace, the D-pad to the arrow keys, the left stick to I, J, K and L, and the right stick to 8, 4, 5 and 6 on the number row or the keypad. Gamepads work through the browser's gamepad API. Their analog triggers reach the game as the DualShock 2's pressure-sensitive L2 and R2, and controllers with motors vibrate when the game asks for it, in browsers that expose vibration (Chrome and Edge do). Phones get on-screen controls, and F toggles fullscreen. The resolution selector reloads the page at the new size, and so does the 4:3/16:9 selector, which starts at 16:9 and tells the game the TV is widescreen the way the PS2's system settings do and shows the picture at that shape. Most games need a widescreen patch or their own menu option to draw for it.

## Playing natively

The native runner, `build/native-mygame/ps2run`, plays the game in a window through SDL3, which handles the window, controllers, sound and, on x86-64 Linux and Windows, the GPU. Use `scripts/port.sh mygame "My Game.iso" --native-only` to build just the native runner. The keyboard uses the page's keys, the arrow keys for the D-pad, I, J, K and L for the left stick and 8, 4, 5 and 6 for the right stick, and any game controller SDL recognizes works too, the Steam Deck's own controls included, with the same trigger pressure and vibration as in the browser.

```bash
build/native-mygame/ps2run games/mygame/disc/SLUS_123.45 --disc games/mygame/disc.iso --window --memcard mygame.ps2
```

`--fullscreen` starts in fullscreen and F11 switches back and forth. `--widescreen` is the 16:9 setting, and `--patches games/mygame/patches.txt` writes the patches `port.sh` collected, which it prints in the line to run. `PS2_SCALE=2` or `3` raises the internal resolution. As in the browser, the emulation, vector unit 1 and the GS each run on their own thread, which takes God of War II from 43 to 60 frames per second at the native resolution on the test laptop; `PS2_ONE_THREAD=1` puts everything back on one thread. The memory card file uses the same layout as the page's exported cards. On a Steam Deck the runner can be added to Steam as a non-Steam game, though nobody has tried it on one yet.

### GS backends

The GS runs as WebGPU compute shaders through SDL3's GPU API (SDL_GPU) and its WebGPU driver, on Dawn natively and on the browser's own WebGPU in the page. The scripts build the pinned SDL this needs with `cmake/setup_sdl_webgpu.cmake`, because released SDL versions lack the driver, and reuse it until the pinned revision or the Emscripten version changes.

| Backend | Native (`--gs-backend` or `PS2_NATIVE_GS_BACKEND`) | Page (`PS2_WEB_GS_BACKEND`) |
| --- | --- | --- |
| `sdl` | default on x86-64 Linux | default |
| `wgpu` | wgpu-native, default on macOS, ARM Linux and Linux with a libstdc++ older than GCC 13's | direct Emscripten WebGPU |
| `software` | no WebGPU dependency | |

macOS stays on wgpu-native because the pinned SDL disables its WebGPU driver there, and Dawn has no Linux package for other processors. With the `wgpu` and `software` backends the native window needs SDL 3.2 or newer from the system (set `SDL3_DIR` if it is outside the standard search paths); without it the runner is headless. The native choice applies to the exploring runs and the final build, also when an existing build directory is reused.

To use an SDL package of your own, name its CMake folder in `PS2_NATIVE_SDL3_DIR`, and Dawn's in `PS2_DAWN_DIR`, or in `PS2_WEB_SDL3_DIR` for a wasm build. It must have WGSL support and be built with `-DSDL_WEBGPU=ON`; the driver itself is checked at runtime.

For a manual build after generating the game, build the SDL package and configure a separate build directory with it.

```bash
cmake -DPS2_ROOT="$PWD" -P cmake/setup_sdl_webgpu.cmake
cmake -S . -B build/sdl-gpu-mygame -G Ninja -DPS2_GENERATED="$PWD/generated/mygame" -DPS2_SDL_GPU=ON -DPS2_NATIVE_WGPU=OFF -DSDL3_DIR="$(cat build/sdl3-native-dir.txt)" -DDawn_DIR="$(cat build/dawn-dir.txt)" -DPS2_BUILD_TESTS=ON
cmake --build build/sdl-gpu-mygame --target ps2run sdl_gpu_test
ctest --test-dir build/sdl-gpu-mygame -R '^sdl_gpu' -V
```

The native offscreen tests check partial VRAM downloads, display pixels, pillarboxing and field blending at 1×, 2× and 3×. They use SDL’s dummy video driver and still require the WebGPU driver. The separate `sdl_gpu_present` test opens a window and requires actual submitted frames after resizing, fullscreen transitions and hide/show recovery. The native SDL window fixture uses dummy audio to check the production queue and overload guard, and virtual controllers to check guest button press/release and hotplug port reassignment. Tests skip when video or the driver is unavailable. Set `PS2_REQUIRE_SDL_GPU=1` to treat those skips as failures.

Look for `[gpu] SDL_GPU WebGPU compute` at startup. A missing driver selects software rendering. On a machine without a display, headless runs fall back to SDL's dummy video driver and still compute on the GPU. On supported windows, `[gpu] SDL_GPU direct swapchain presentation` confirms that frames stay on the GPU. If SDL cannot claim the window, the runner uses asynchronous display readback with three reusable staging slots, presenting the newest completed frame without waiting for an unfinished one. Set `PS2_SDL_RENDERER=1` to force that fallback. For repeated VRAM range reads, SDL_GPU submits the copy immediately and waits when the renderer consumes the snapshot. A replacement request, reset or state restore discards any pending snapshot.

Synchronous VRAM and display readbacks append their copies to pending GS compute instead of submitting an extra command buffer. Save-state capture copies VRAM and CLUT into one staging buffer and waits on one fence. The direct WebGPU and browser paths retain their existing submission logic.

SDL_GPU compute uses 48-byte parameter records instead of 256-byte payloads. The driver's uniform slot alignment remains 256 bytes, so the 4,096-dispatch command-buffer limit is unchanged. The command-data buffer grows geometrically up to 64 MiB and exactly as required above that size; the growth policy avoids repeated allocations for small increases without rounding unusually large buffers past binding limits.

Ordinary GS upload batches reuse a cycling SDL transfer buffer that grows geometrically up to 4 MiB. Larger uploads use temporary buffers, so restoring a save state does not permanently retain a large staging allocation. Destination buffers are never cycled, preserving untouched GS data.

Set `PS2_SDL_GPU_COALESCE_DECODES=1` to experiment with sharing a compute pass between consecutive texture decodes into increasing, disjoint cache ranges. Overlapping decodes, other GS operations and command-buffer boundaries still terminate the pass. This optimisation is off by default until its performance is verified.

The swapchain prefers mailbox, then immediate, then VSync, matching the direct WebGPU backend. Override this with `PS2_SDL_GPU_PRESENT_MODE=vsync`, `immediate` or `mailbox`; unsupported explicit modes fall back to VSync. Acquisition remains bounded by SDL's default two frames in flight. The selected mode is printed at startup.

SDL_GPU lacks timestamp queries, so the window shows `GPU n/a`. The pinned SDL WebGPU driver leaves both compute and render pass timestamp writes unset. True GPU utilization requires an SDL query API or a maintained backend extension with asynchronous result collection; fence elapsed time is not GPU execution time. Set `PS2_SDL_GPU_PROFILE=1` (browser: `?PS2_SDL_GPU_PROFILE=1`) to display cumulative host API time as an interval average in ms per frame and to log host time for staging upload batches, readback completion (fence wait, mapping and copy), swapchain acquisition and presentation submission at shutdown. The report includes call counts, total, mean and peak milliseconds, and transfer volumes, plus counts of retained staging allocations, reuse, transient allocations, compute passes, coalesced dispatches, command-data growths and capacity, uniform payload bytes, readback submissions, readbacks fused with compute, submitted and skipped presentations and acquisition failures. The live counter sums those four existing timing categories, not all render-thread work. It adds no GPU commands, fences or waits and is disabled unless profiling is requested. These timings include CPU work and waiting. They cannot measure GPU utilization.

### Windows wgpu-native compatibility

The standalone build also retains the optional wgpu-native renderer for
comparison and fallback. With `PS2_SDL_GPU=OFF`, `PS2_NATIVE_WGPU=ON` and
`PS2_WGPU_DIR` pointing at a Windows wgpu-native release, CMake recognizes
the Windows import library and requires its matching `wgpu_native.dll`.
The runner stages the DLL alongside the executable and attaches the Win32
surface using SDL's native window properties. Shared SDL3 packages also
stage their DLL beside the native runner. Compiler warnings use the
appropriate MSVC-style or GNU-style flags. No launcher is required.
This legacy Windows path has not been independently exercised in CI.

### Shared runtime compatibility

The standalone migration now owns the CDVD standby, IOP module-stack, SPU2 and SIF fixes and incremental VU1 generation. The launcher retains its existing build orchestration and logging. The native IOP fixture exercises standby completion and both loader exit paths.

### Shared display improvements

Native aspect ratios and progressive scanout handling now belong to the migration branch. The launcher continues to expose its existing native aspect options; the browser retains its existing 4:3/16:9 selector. Shared SDL_GPU fixtures cover all four native aspect viewport borders and progressive/PAL/NTSC height calculations.

### Upload/CLUT dispatch grouping (P5)

SDL_GPU uses bounded lookahead within an existing pending pre-operation list
to group uploads and CLUT loads across independent operations. Only disjoint
conservative physical VRAM ranges may cross; wrapping coordinates or ranges,
overlap and same-type ordering are preserved. No operation crosses a raster
or other command boundary. Set `PS2_SDL_GPU_REORDER_PRE=0` for the original
ordering. Profiling reports the number of independent operations moved.
The regression compares full VRAM and CLUT results with the original path,
including a palette update that must remain ordered, and requires six
dispatches to become four in the synthetic workload. Actual retail savings
depend on the pending operation sequences.

### SDL command retirement (P4)

The pinned WebGPU driver retains its submitted-command and deferred-destruction
arrays, compacting survivors in place rather than allocating replacement
arrays on every retirement poll. The original reverse submitted-command
polling order, survivor order, forward destruction order and fence checks are
preserved. The retained allocations are released at device shutdown.
Managed SDL packages install a separate retirement receipt after rebuilding.
Native presentation tests submit 64 consecutive frames without explicit
idle waits; browser presentation tests require eight successful frames at
each size. Actual allocation and timing savings on retail workloads remain
to be measured.

### Pinned SDL compute uniform batching (P3)

Managed native and browser SDL packages apply `cmake/sdl/patch_sdl_uniforms.cmake`
to the pinned WebGPU driver. For the GS's complete 48-byte compute uniform
records in slot zero, the driver packs 256-byte-aligned records into a
geometrically growing CPU buffer and writes the occupied prefix once per
command buffer. Other slots and stages retain the original path. An
incompatible record or failed allocation returns slot zero to the original
path for the rest of that command buffer. No GPU waits or dispatch reordering
are introduced. Padding is zeroed; it is not read by the GS shader.
Set `PS2_SDL_GPU_BATCH_UNIFORMS=0` for the original driver upload path.
External SDL packages are unchanged unless patched and rebuilt explicitly.
Run managed Setup and rebuild the game to obtain the new library.
Native CI additionally tests the original path.

### Upload hazard grouping (P2)

The shared upload planner skips pairwise comparisons when the next fragment
is outside the aggregate destination range, or when earlier fragments belong
to the same contiguous image. Potential overlaps still use the original
exact predicate, and CLUT boundaries remain unchanged. Native/browser
fixtures compare group endpoints against the old planner over 32,768 mixed
records and two 4,096-fragment worst cases. Each worst case removes
8,386,560 redundant pairwise comparisons; actual workload gains depend on
fragmentation.

### SDL_GPU decode batching (P1)

Consecutive equal-sized texture decode jobs with disjoint decoded-arena
destinations (including expanded Scale2x ranges) share one physical compute
dispatch, using the Z workgroup dimension to index compact job records.
The group is bounded to 64 jobs; differing sizes or overlapping ranges
end the group. Legacy WebGPU retains its original dispatch path.
Set `PS2_SDL_GPU_BATCH_DECODES=0` to compare against individual dispatches;
`PS2_SDL_GPU_PROFILE=1` prints the number of dispatches avoided. Tests
compare batched and individual output, including overlapping destinations
and Scale2x. This reduces host calls, not texel arithmetic; retail
performance gains must be measured.

### Shared texture enhancements

The shared Scale2x and sprite UV clamp implementation now lives in the migration branch. The SDL_GPU native and browser fixtures include a pixel-level Scale2x decode regression against a CPU reference, including the coalescing guard. Both enhancements remain opt-in.

### Standalone Windows SDL_GPU setup

The migration branch's shared `cmake/setup_sdl_webgpu.cmake` can also be run
without the launcher:

```cmd
cmake -DPS2_ROOT="%CD%" -P cmake/setup_sdl_webgpu.cmake
```

This builds pinned SDL and Dawn support into `build/sdl3-webgpu`, applies
the Windows descriptor, surface and D3D12-first adapter fixes,
and stages the shader compiler DLLs. The printed SDL3 and Dawn package
directories are also recorded in `build/sdl3-native-dir.txt` and
`build/dawn-dir.txt`. Use these paths as `-DSDL3_DIR=...` and
`-DDawn_DIR=...` when configuring with clang-cl, `-DPS2_SDL_GPU=ON`
and `-DPS2_NATIVE_WGPU=OFF`. CMake copies the compiler DLLs beside the
runner and SDL fixtures. Override the DLL directory with
`-DPS2_DAWN_RUNTIME_DIR=...` for externally supplied packages.
The setup accepts `PS2_CLANG_CL` and `PS2_SDL_WORK_DIR` overrides.
Only a successful package install writes the pinned surface-fix receipt.
Windows standalone build/runtime qualification remains pending.
The same command builds the package on x86-64 Linux, with the system compiler.

The standalone default is `build/sdl3-webgpu`; the launcher's wrapper passes
`PS2_SDL_WORK_DIR=build/workbench` (as an absolute path), preserving the existing
managed packages and surface-fix receipt. Both use the same source patches,
Dawn compiler DLL setup and per-executable deployment. External package
users can still set `PS2_DAWN_RUNTIME_DIR`.

### Browser SDL_GPU

`scripts/build_web.sh` builds the wasm SDL package with the same Emscripten SDK
as the game, and rebuilds it when the SDK changes. To build it by hand:

```bash
cmake -DPS2_ROOT="$PWD" -DPS2_WASM=ON -DPS2_EMSDK="$PWD/tools/emsdk" -P cmake/setup_sdl_webgpu.cmake
```

The page links SDL3 for GS compute, transfers, synchronization and direct
WebGPU presentation; SDL itself supplies the Emdawnwebgpu port dependency.
A dedicated SDL canvas sits behind the original input canvas. The shell still
handles input, audio, saves, fullscreen and multiplayer, and queues physical
pixel-size changes for the render loop. Direct presentation enables the shared
video effects. Native direct presentation also supports edge antialiasing via
`PS2_EDGE_AA=1` at launch. The browser menu exposes internal resolution,
Scale2x texture upscaling, sprite UV clamp, and interlaced field blending;
these startup-only options reload the page, while Smooth edges is applied
live. `?copy` forces the existing 2D fallback and `?nosurface` retains
headless rendering. If SDL cannot claim the canvas at startup, the original
canvas remains available for copy mode. Browser acquisition is nonblocking
and VSync-only; GPU timing is unavailable. SDL reports a full queue as an
acquisition without a texture. The page then waits for its oldest submission and
retries the frame, since skipping it would let compute work pile up until the
browser stalls. When audio runs low it skips a display wait now and then, as the
direct backend does, but only while that queue has had room for half a second.
Use `PS2_WEB_GS_BACKEND=wgpu` to switch back. Linux native and Chromium synthetic qualification are covered by
CI; Windows retail startup and Firefox direct presentation were exercised in
the separate launcher testing branch. Physical device coverage remains open.

## Saves

The page puts a memory card in slot 1 and keeps it in the browser's storage for the address you play from, so progress survives a reload. Games format and use it as they would a real card. **Export card** downloads it as a `.ps2` file in the layout PCSX2 uses, and **Import card** puts such a file back in the slot, so a card can travel between browsers or come from PCSX2. `?nocard` starts with the slot empty.

## Playing together

**Invite** makes a room on the server and copies a link to it. A friend who opens the link sees the game and hears it over WebRTC, and their keyboard, gamepad or touch controls become player 2. Their browser downloads neither the game nor the disc, so a phone can join a game a PC is running. The picture they get is the game's own resolution, compressed. Players on networks that cannot reach each other directly would need a TURN relay, which the page does not set up.

## Hosting

The page uses SharedArrayBuffer for its threads, so it has to be served cross-origin isolated, with `Cross-Origin-Opener-Policy: same-origin` and `Cross-Origin-Embedder-Policy: require-corp`. `scripts/serve.py` sends both headers and supports the Range requests the disc streaming relies on. Anyone who can reach the server can load the game, so keep it to yourself.

## Legal

This repository contains only original code and third-party code under its own license. It contains no game code or data. The generated C++ and the built WebAssembly are translations of the game's executable, so they belong to the game's owners: keep them on your own machine and do not publish them. Use disc images of games you own. Gran Turismo, God of War and PlayStation are trademarks of Sony Interactive Entertainment; this project is not affiliated with or endorsed by Sony, Polyphony Digital, Santa Monica Studio or any game publisher.

## Credits

The VLC tables of the MPEG decoder are adapted from [Play!](https://github.com/jpd002/Play-) (BSD 2-clause, notice in `runtime/src/ipu/NOTICE`). PCSX2, Play! and the ps2sdk headers were the references for much of the hardware and system behavior emulated here. wgpu-native and Dawn provide WebGPU natively and in the browser, and Emscripten builds the WebAssembly.

## Experimental GT3 bring-up

See [the GT3 bring-up notes](docs/gt3.md) for the focused runtime/tooling changes,
synthetic and game-backed checks, snapshot compatibility and current validation limits.
This is not a claim of complete GT3 compatibility.

## License

The code in this repository is available under the MIT License, see [LICENSE](LICENSE). `runtime/src/ipu/tables.hpp` keeps the BSD 2-clause notice of Play!.
