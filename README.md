# PS2 Web Recomp

<a href="https://news.ycombinator.com/item?id=50052251"><img src="https://hackergit.org/badge/snuri00/ps2-web-recomp.svg" alt="Hacker News" height="20"></a>

PlayStation 2 games running in the browser through static recompilation. The game's Emotion Engine machine code is translated ahead of time into C++ and compiled to WebAssembly, so the main CPU is never interpreted; the rest of the console, its operating system and hardware, is emulated by a runtime that draws with WebGPU.

<p align="center">
  <img src="docs/media/demo.webp" alt="Gran Turismo 4 running in a browser" width="720">
  <br>
  <a href="docs/media/demo.mp4">Watch the full recording (1:24)</a>
</p>

This is the sibling of [psp-web-recomp](https://github.com/snuri00/psp-web-recomp) and follows the same method. The first title brought up this way is Gran Turismo 4, chosen because it is one of the most demanding games on the system: it leans on both vector units, on exact floating point behaviour for its replays and license tests, and on graphics tricks that read rendered images back as palettes. It plays from boot through the opening movie, the menus and races, with music and sound effects, and saves to a memory card kept in the browser. A race runs at full speed, 50 frames per second for this PAL release, in Chrome on a laptop's integrated GPU at twice the PS2's resolution, which is how the recording above was made.

God of War II followed through the same steps. It needed no game-specific code, but it found two bugs that Gran Turismo 4 had never triggered, one in the recompiler and one in the vector unit timing, and a few missing pieces of the PS2's input/output processor. It now plays from the menus through its cutscenes into combat, and holds 60 frames per second in heavy combat at the PS2's resolution in Chrome. At twice the resolution it runs at 48 to 60, limited by the laptop's integrated GPU.

No game data is included here. You bring a disc image of a game you own, and the tools in this repository turn it into a web page on your machine.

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

God of War II went from an ISO to a page with only generic changes, and each one was a bug or gap that the first game had simply not exercised.

It started with silence. The game's sound driver drives its tick from one of the I/O processor's hardware timers, which nothing had implemented, so the driver never mixed a sample. The intro after the difficulty menu was a mess of huge flat polygons, and when the gameplay was about to begin the game crashed after its render list ran past the end of memory and overwrote its own vertical blank handlers. Following a corrupted linked list back with hardware watchpoints led to the recompiler: when a branch was the last instruction of a 16 KiB unit, the path that does not take the branch continued in the next unit at the delay slot instead of after it, running that instruction twice, or running the instruction a branch-likely should have skipped. That fixed the crash and the game reached combat, still with giant polygons over parts of the screen. Those came from triangles that should have been culled. God of War II's microcode reads the clip flags three instructions after the `CLIP` that sets them, and the vector unit model made them visible only after four, which Gran Turismo 4, whose microcode always waits longer, could not have noticed.

Along the way it also needed a boot path like the BIOS gives, a module loaded from memory instead of the disc, and the scratchpad DMA's destination chain mode.

## Port a game of your own

You need git, CMake, Ninja and a C++ compiler: clang is preferred and picked up automatically, GCC 13 or newer works for the tools, and `CXX` names another one. The workbench itself wants C++23. zlib is optional and adds compressed page files, `.gz` snapshots and the Metal Gear Solid templates. ZIP and 7z archives need nothing more, though 7-Zip is used when it is on `PATH` because it knows more compression methods. Everything has been run on Linux on x86-64; it also builds on macOS on Apple silicon (`brew install cmake ninja`), where the native runner links wgpu-native against Metal, and on Windows, described [below](#windows). On Linux, SDL needs the X11 and Wayland development files, on Ubuntu 24.04:

```bash
sudo apt install libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxfixes-dev libxss-dev libxtst-dev libxrender-dev libwayland-dev libxkbcommon-dev libegl-dev libgl-dev zlib1g-dev
```

Build the workbench, `ps2ctl`, once. It does everything from there:

```bash
git clone https://github.com/snuri00/ps2-web-recomp.git
cd ps2-web-recomp
cmake -S . -B build/workbench -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/workbench --target ps2ctl
build/workbench/ps2ctl port mygame "My Game.iso"
build/workbench/ps2ctl serve mygame    # http://localhost:8620/
```

The rest of this page writes `ps2ctl` for `build/workbench/ps2ctl`. Without arguments it opens a menu to set up the tools, add a disc, play or rebuild a game. `ps2ctl help` lists the commands and `ps2ctl port` the options for porting. Game names hold letters, digits, underscores and hyphens.

The first port installs the Emscripten SDK into `tools/emsdk`, or uses the one `EMSDK` points to, and builds a pinned SDL3 with its WebGPU driver into `build/workbench/sdl3-webgpu`, once for the page and once for the native runner, which takes a minute or two. `ps2ctl setup` does only that and `ps2ctl doctor` shows what is missing. With `--native-only`, `setup` and `port` skip the browser build and never install the SDK. Expect about 300 MB of disk space per game for the generated code and the builds. A plain ISO is linked as `games/<name>/disc.iso`, not copied; an archive or a raw image is unpacked there. On Windows that is a hard link, so the game still works when you delete the original file. It needs both on the same NTFS drive, otherwise the ISO is copied.

`ps2ctl port` takes a disc image (an ISO, a CD dumped as BIN and CUE, a CHD, or a ZIP or 7z archive holding one of the first two) and does the whole job. CD images with 2352-byte sectors are turned into an ISO on the way, so the BIN/CUE pair needs no converting by hand. The first CHD also downloads and builds [libchdr](https://github.com/rtissera/libchdr), which reads that format. It reads the boot program named in the disc's `SYSTEM.CNF`, translates its machine code to C++, and then runs the game headless a few times. Static analysis cannot see every function a game reaches through pointers, so each run writes down the addresses it could not find, and they are added as entry points and translated again, until a run gets through without new ones. The same runs record the vector unit microprograms the game uploads, which are compiled ahead of time as well. Last it builds the page into `build/web-mygame` and the native runner into `build/native-mygame`. God of War II goes from ISO to page in three and a half minutes on an 8-core laptop.

The exploring runs press start and then cross every five seconds, which gets most games through their title screens, and put an empty memory card in slot 1 the way the page does, so they follow the path a player takes. `--press 900:cross` replaces that with your own inputs, `--frames` sets how long each run lasts, and `--state` starts them from a snapshot. Frames from the last run land in `games/mygame/shots`, which is the quickest way to see how far a new game gets, and its messages in `games/mygame/explore.log`. `ps2ctl build mygame` rebuilds only the page and `ps2ctl build mygame --native` only the native runner. Both compile only what changed; `--clean` removes the last build first and compiles all of it again.

Playing finds what those runs missed. Code the translation lacks runs in an interpreter instead of stopping the game, and vector unit programs the build lacks are compiled on the fly in the page and interpreted natively. Both are written down for the next build, by `ps2ctl serve` for the page and by the native runner on its own. `ps2ctl run` and `ps2ctl build` compile new vector unit programs from there. `ps2ctl improve mygame` translates the new entry points and rebuilds the native runner.

A game may also rewrite its own code: its executable declares an executable segment with no file contents and unpacks a different image into it as the game goes, the way Kingdom Hearts II swaps the module running its boot and menus. No single translation of such a segment can be right, so the exploring runs capture each image the game puts there, translate one per distinct code, and the runtime serves a call into the window from the image whose code is actually in place, checking it word by word. Data in the window the game rewrites freely never matches wrong, and a recapture of a known image folds into the image of the same code.

Some games boot a small program that plays the intros and then starts the real game from another executable on the disc with `LoadExecPS2`. `ps2ctl port` translates every executable on the disc that the boot program names, and the runtime switches to the right translation when the game asks for it. For Metal Gear Solid 2 and 3, `ps2ctl templates build mygame` translates the code of every stage without playing to it (see [the notes on templates](docs/templates.md)).

About a dozen games have been tried since, and how far each gets varies. A game nobody has tried may still stop at a system call or an IOP library function that is not implemented, which the runner logs as `[sys] unhandled syscall` or `[iop] missing <library> #<n>`, or use a GS feature the renderer does not handle.

### PCSX2 patches

Patch files made for PCSX2 work as well. `ps2ctl port` prints the CRC that PCSX2 puts in a game's patch file name, and `--pnach SCUS-97481_2F123FD8.pnach --pnach-section "Widescreen 16:9"` applies the lines outside any section plus the sections you name, the way ticking them in PCSX2 does. Patches that land in the executable are written into it before it is translated, so patches to code take effect, and every patch is also written into memory at boot or every frame as its line asks.

`ps2ctl patches` changes the patches of a game you already ported. It retranslates from the original executable without copying the disc or exploring again. Do not load a save state made with a different code patch.

```bash
ps2ctl patches mygame list "myfile.pnach"
ps2ctl patches mygame apply "myfile.pnach" --section "My section"
ps2ctl run mygame
ps2ctl patches mygame clear
```

`--section` can be repeated, and so can the file. Two sections that change the same place are refused. What was applied is kept as one file, `games/mygame/patch-source.pnach`. `ps2ctl run` follows a supported `gsaspectratio` setting (4:3, 16:9, 21:9 or 32:9); browser builds use their own display controls. Rebuild the page after a change.

### Other commands

| Command | What it does |
| --- | --- |
| `ps2ctl regress record <game>`, `ps2ctl regress [game...]` | keeps the cycle count and the frame digests of a headless run; replays the recorded games and names the ones that differ, to check that a change broke nothing |
| `ps2ctl bench <game> <state>...` | times the native runner from save states and prints CPU and, with `--gpu`, GPU profiles |
| `ps2ctl report cpu <ps2run> <profile>`, `report gpu <profile>` | summarizes such a profile; the CPU report needs `nm` |
| `ps2ctl capture-view <folder>` | turns a GS capture into a page that lists its draws |
| `ps2ctl disc info`, `list`, `extract`, `modules`, `iso` | looks into a disc image or converts one |
| `ps2ctl core convert`, `dump` | makes an ELF from a Gran Turismo `CORE` file or a RAM dump. `port` translates `games/<name>/core.elf` instead of the boot program when it exists |
| `ps2ctl windows list`, `capture`, `disc`, `seed`, `pointers`, `split` | works on the code windows of games that rewrite their code; `--extra` adds windows the ELF does not declare |
| `ps2ctl pnach crc`, `apply` | the CRC of an executable and a patched copy of it |
| `ps2ctl backup <game>`, `ps2ctl restore <backup.zip>`, `ps2ctl delete <game> --yes` | a verified ZIP of the game's data in `backups/`, for which zip and unzip or 7-Zip must be installed; puts a game back from one; removes the game's data and builds, but never a disc image it only links to |

### Windows

Use an x64 Visual Studio developer prompt with CMake and Ninja. The translated code is compiled with `clang-cl`, so name an LLVM SDK root once with `ps2ctl setup --llvm ROOT`. This also builds SDL3 with Dawn and stages its shader compiler DLLs, which each native build copies beside `ps2run.exe`. Vulkan loader warnings can appear where Vulkan is not installed; Direct3D 12 is the intended path. `ps2ctl` then works as described above.

The [desktop launcher](#desktop-launcher) does the same from a window.

### Desktop launcher

`ps2launcher` is a window around `ps2ctl` for Linux, macOS and Windows. It needs nothing beyond what the native runner needs. Building it also builds `ps2ctl`; keep the two side by side. The first build downloads [SDL3](https://www.libsdl.org/) and [Dear ImGui](https://github.com/ocornut/imgui) and compiles them for the launcher alone, which takes a minute.

```bash
cmake -S . -B build/workbench -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/workbench --target ps2launcher
build/workbench/ps2launcher
```

On Windows, build it in the developer prompt described above and start it with `start "" ".\build\workbench\ps2launcher.exe"`. On Linux, **Browse...** uses the desktop's file dialogs, for which either `zenity` must be installed or `libdbus-1-dev` be present when the launcher is built. Without them, type or paste the paths. **Move** needs the dialog.

The launcher checks for a newer version each time it starts and then shows **Update** at the top. That lists the changes, downloads them with Git, rebuilds `ps2ctl` and the launcher and starts the new one. Games, saves and settings stay, and each game is rebuilt the next time you play it. If the new version cannot be built or you cancel, the old one stays. Updates come from the branch that is checked out. Nothing is changed if you edited files of this repository or made commits of your own. **Setup** turns the check at each start off and has a button to check at any time. `ps2ctl update` does the same without the launcher, and `ps2ctl update --check` only looks.

**Library** opens your existing profiles and remembers your last selection. Double-click a game or select **Play**. Native launches pick up newly recorded VU1 programs. The library counts recordings on disk and generated programs separately because the compiler also discovers jump targets. Use **Rebuild** after changing runtime sources. It compiles only what changed. **Clean build** in the game's menu removes the last native build first and compiles all of it again, which takes as long as the first time. **Rebuild all games** goes through every game with a native build, one after another, for example overnight, and carries on when one fails. The launcher offers it after an update.

Playing often reaches code that the import missed. It runs right away, only slower, and the library shows how many such places are new. **Improve game** in the game's menu translates them and rebuilds. Your saves stay. A game imported by an older version shows no number until it has been improved once.

The library also shows how long you have played each game and when you last did. The native player keeps both in `games/<name>/play-time.txt`, however it was started, and leaves out the time a game is paused. Earlier play and the browser page are not counted.

The box at the top left switches between the list and **Covers**, which shows every game with its picture. The activity log then makes room for the covers. **Open log** still opens it, and the other pages show it as before.

The games can be in order of name, last play or play time. The search box, also reached with **Ctrl+F**, finds games by any part of their title or ID. Enter or the down arrow goes on to the games, and Escape empties the box.

To give a game a cover, drop a PNG, JPEG or BMP picture on the window while the game is selected, or use **Choose cover** in its menu. The launcher keeps a copy as `games/<name>/cover.png` and never looks for covers online. A game without a cover shows its newest screenshot, or the picture of its newest quick save. A disc image dropped on the window opens **Add game** with it filled in, and a PNACH file opens **Patches**.

A gamepad works too: the D-pad or left stick moves, the A or cross button chooses, B or circle goes back, Y or triangle opens the selected game's menu, and the shoulder buttons change pages. The launcher lets go of gamepads while a native game runs and while another window has the focus.

Right-click a game or press **Shift+F10** for launch, patch, graphics, controls, rebuild and folder actions.

To work on several games at once, select them with **Ctrl+click** and **Shift+click**, or by dragging over them. **Ctrl+A** selects all games in sight, and Escape goes back to one. The menu then rebuilds, improves, backs up or deletes all of them, one after another, and carries on when one fails. **Rebuild** does all of them too. The other buttons stay with the game whose name is shown.

- **Rename** (F2) gives the game a title, such as "Super Dragon Ball Z", which the launcher and the game's window then show in place of the ID. It is kept in `games/<id>/title.txt`. The same page changes the ID, and with it the game folder, matching memory card and `generated/<id>` folder together. Use letters, digits, underscores and hyphens. Build caches stay under their original names.
- **Disk space** lists what each game's files, translated code and builds take up, along with the tools, the backups and what is free. **Remove builds** frees the largest part of a game that you are not playing: its saves and files stay, and the next play compiles it again. **Remove leftovers** deletes builds and code of games that are not in `games` any more, as they remain after a rename. `ps2ctl space` does the same.
- **Move** relocates the game folder to `<chosen folder>/<id>`, on Windows on a local drive. Choose the repository's `games` folder to bring it back. A link in `games`, on Windows a directory junction, keeps the CLI path working. A disc image that is only linked stays where it is. Generated code and builds stay in the repository. Close other programs using the game before moving it and keep the destination drive connected.
- **Back up game** (`ps2ctl backup <id>`) creates a verified, timestamped ZIP in `backups/`. It includes `games/<id>/` (including the imported ISO and saves) and `generated/<id>/` when present. Builds are excluded. Install 7-Zip on PATH or use zip and unzip. Allow space for a full disc image.
- **Screenshots** shows the pictures taken with F12. Each can be copied to paste it elsewhere, made the cover, opened or deleted.
- **Desktop shortcut** puts a file on the desktop, on Windows and Linux, that starts the game with its options and without the launcher. The launcher only appears while the game has to be built or when something went wrong. The cover becomes the icon. Some Linux desktops ask first whether the file may be started. `ps2launcher --play <id>` does the same.
- **Backups** lists those ZIPs. **Restore** brings a game back from one, also after it was deleted, and asks before it replaces a game that is still there. A backup from elsewhere can be chosen or dropped on the window. The builds are not in it, so the next play compiles the game. `ps2ctl restore <backup.zip>` does the same, and needs `--replace` for a game that is there.
- **Delete game** permanently removes the game data, including moved files, saves, generated code and per-game native and browser builds after confirmation. Backups and shared tools remain. The CLI equivalent requires `ps2ctl delete <id> --yes`. Close any other processes using the game first.

Select a game and open **Options** to choose internal resolution (1x, 2x or 3x), Scale2x texture upscaling, edge smoothing, deinterlacing, the aspect ratio, sprite UV clamping, whether games start in fullscreen and whether they pause while another window has the focus. The automatic aspect ratio is that of the applied patch, or 4:3. The others override it, and wide ones stretch the picture of a game that does not draw for them. **Save and play** launches immediately. **Save** applies the choices on the next native launch. **Defaults** selects 1x, automatic and deinterlacing, with everything else off. Save to keep those defaults.

Until the first save, the launcher reads `PS2_SCALE`, `PS2_TEXTURE_UPSCALE`, `PS2_SPRITE_CLAMP`, `PS2_EDGE_AA` and `PS2_NO_DEINTERLACE` from its environment. Saved settings live in `games/<name>/launcher-graphics.txt` and take precedence for native launches from the GUI. Changing them requires no rebuild or PNACH edits.

**Saves** in a game's menu lists its memory card and the copies that playing made of it. **Use copy** goes back to one of them, **Import** takes over a card from the browser page or PCSX2, which you can also drop on the window, and **Export** saves the chosen card elsewhere. Nothing is lost on the way: the card that was in use becomes a copy. The quick saves are next to it with their pictures. **Play from here** starts the game from the chosen one. The browser page keeps its own card, which its **Export card** and **Import card** exchange with this one.

**Controls** shows the key and the gamepad input of every PS2 button and stick direction. Click one and press the new key or button, or right-click it or press **Delete** to clear it. An input that another control already uses changes places with the old one. **Applies to** chooses between one set for all games and one for the selected game; saving for all games also removes the selected game's own set. **Stick deadzone** ignores small stick movements, which stops a worn stick from drifting. Changes apply on the next native launch. The browser page keeps its own fixed keys.

For first-time setup on Windows, choose **Setup**, browse to `clang-cl.exe`, and select **Set up native**. Elsewhere this is optional. Then choose **Add game**, pick a disc image, adjust the suggested profile name if needed, and optionally select a PNACH file. **Import and play** builds the native version and starts it on success. To add several games, choose all their disc images at once, or drop them or their folder on the window. The launcher lists what it found, leaves out what is in the library already, and imports the rest one after another. One that fails does not stop the others.

While something is built, the launcher shows the current stage, how many of its steps are done and, once there is enough to go by, about how long that stage still takes. An import has several stages, and how often it looks for more code depends on the game, so there is no estimate for the whole of it. The taskbar shows the progress too where the desktop supports that. When a command that took longer than ten seconds ends while you are in another window, you get a notification; on Linux this needs `notify-send`.

When a command fails, **Copy report** puts what somebody needs to help you on the clipboard: the failing part of the output, the version, the compiler and the system. Your home folder is written as `~`, so that its name stays with you. `ps2ctl version <game>` prints the same details without the output.

**Cancel** stops the build together with the compilers it started. Finished steps are kept: importing or building again continues from there, and **Play** completes an import that was stopped while translating or building. If it was stopped while reading the disc, import the disc again. Closing the window during a build offers to stop it.

For browser play, run **Set up native + browser** once. Setup reuses an installed Emscripten SDK and compiles a small WebAssembly test even when the native tools are up to date. Wait for **Native and browser tools ready**. **Browser** builds the web target and starts its local server. Use **Stop server** when finished. **Open log** shows the full output for the current or most recent command. The launcher streams stdout and stderr through a pipe and appends complete lines in 40 ms batches. The **Follow output** button starts on. Switch it off to read earlier lines and back on to jump to the latest output. Drag over lines or use Shift and the arrow keys to select them, and Ctrl+C, on macOS Cmd+C, to copy. The window keeps the last 20,000 lines. Each command replaces its own log in `build/workbench/launcher-*.log`.

You can make a desktop shortcut to the launcher. If a build started that way on Windows cannot find the Visual Studio tools, start the launcher from the developer prompt.

**Patches** lists the sections of a PNACH file. Tick the ones you want, and they apply together with the lines outside any section. **Add** puts the sections of another file in the same list. **Apply and play** rebuilds the native game and starts a fresh session. **Disable patches** restores the unmodified game and keeps the PNACH copy for later use.

## Browsers

The page needs WebGPU for the GPU renderer. Chrome and Edge have it on Windows and macOS. On Linux it is off by default in Chrome and Chromium: turn on `chrome://flags/#enable-unsafe-webgpu` and `chrome://flags/#enable-vulkan` and restart the browser, as the page tells you when it finds no usable adapter. Without WebGPU the software renderer takes over, which is fine for menus and far too slow for 3D. On laptops with two GPUs, a canvas drawn on the discrete GPU sometimes cannot be shown on the screen; the page tries both adapters and falls back to copying frames through a 2D canvas.

The keyboard maps the face buttons to Z (cross), X (circle), A (square) and S (triangle), the shoulders to Q, W, 1 and 2, start and select to Enter and Backspace, the D-pad to the arrow keys, the left stick to I, J, K and L, and the right stick to 8, 4, 5 and 6 on the number row or the keypad. Gamepads work through the browser's gamepad API. Their analog triggers reach the game as the DualShock 2's pressure-sensitive L2 and R2, and controllers with motors vibrate when the game asks for it, in browsers that expose vibration (Chrome and Edge do). Phones get on-screen controls, and F toggles fullscreen. The resolution selector reloads the page at the new size, and so does the 4:3/16:9 selector, which starts at 16:9 and tells the game the TV is widescreen the way the PS2's system settings do and shows the picture at that shape. Most games need a widescreen patch or their own menu option to draw for it.

## Playing natively

The native runner, `build/native-mygame/ps2run`, plays the game in a window through SDL3, which handles the window, controllers, sound and, on x86-64 Linux and Windows, the GPU. `ps2ctl run mygame` plays a ported game, first building what is missing or compiling newly recorded vector unit programs (`--no-build` skips that), and `ps2ctl port mygame "My Game.iso" --native-only` builds just the native runner. The keyboard starts out with the page's keys, the arrow keys for the D-pad, I, J, K and L for the left stick and 8, 4, 5 and 6 for the right stick, plus E and R for L3 and R3, and any game controller SDL recognizes works too, the Steam Deck's own controls included, with the same trigger pressure and vibration as in the browser.

The memory card is `games/mygame/mygame.ps2`. `ps2ctl run` copies it to `games/mygame/card-backups` before and after playing whenever it changed. The latest five copies stay, and for earlier days the last one of each, up to twelve in all, which take about 8 MB each. `ps2ctl saves mygame` lists them, `restore` puts one back, and `import` and `export` exchange the card with the page, PCSX2 or another computer. What a replaced card held is kept as another copy.

Options after the name go to the runner, which can also be started directly:

```bash
build/native-mygame/ps2run games/mygame/disc/SLUS_123.45 --disc games/mygame/disc.iso --window --memcard mygame.ps2
```

These keys work while a native game runs, and F1 lists them on the screen:

| Key | What it does |
| --- | --- |
| Esc, or Start and Select together | opens a menu with saves, volume, fullscreen, FPS counter, screenshot and quit |
| F1 | shows or hides the list of keys |
| F2 | shows or hides the frames per second on the picture |
| F3 | shows the frame rate and load in the title bar |
| F5, F9 | quick save and quick load |
| F6, F7 | choose the slot for both, and show when it was saved |
| F11 | fullscreen |
| F12 | screenshot |
| P or Pause | pauses and resumes |
| Tab | fast-forward while held, without sound |
| - and + | volume, kept for the next time |
| M | mute |

The menu works with any gamepad: the d-pad or left stick moves, cross or Start chooses, circle goes back. It uses whatever drives Start and Select in the controls. The game does not see the two buttons then. If other buttons are held as well, only the game gets them, because many games restart that way.

When the gamepad you play with disconnects, the game waits until it is back. P goes on without it.

The window opens where it was when the game was last closed, at the same size, maximized or fullscreen as well. That is kept per game in `games/mygame/window.txt`, along with whether the FPS counter is on. A window whose monitor is gone opens in the middle of the main one. `--fullscreen` only counts for the time it is given.

A game has five quick save slots, `slot-1.state` to `slot-5.state` in `games/mygame/quick-saves`, each with a small picture beside it. Saves from before that folder move into it by themselves. It starts with the slot that was saved last, and `--quick-load 2` starts from a slot. Closing the window saves the game as well, as `continue.state`, and `--continue` or **Continue** in the launcher goes on from there. The same save is written every five minutes while you play, so a crash loses no more than that. A look of less than half a minute at the start of the game does not replace it. Close the window a second time to leave at once. `--no-save-on-close` turns both off. The menu can undo the last quick save or quick load until the game is closed: the save that was replaced comes back, or the game goes on where it was before the load. Screenshots go to `games/mygame/screenshots`. A quick save only loads into the game with the executable and patches it was made with; after applying or disabling patches the runner refuses it. The memory card is not part of it, so loading does not undo a save made in the game. `--pause-unfocused` pauses while another window has the focus. Quick saves, screenshots and the kept volume need the game's folder, which the runner knows from `--disc`.

The launcher's **Controls** page changes the keys, the gamepad buttons and the stick deadzone. It writes `games/controls.txt` for all games or `games/mygame/controls.txt` for one, which then ignores the shared file. Both are plain text and can be written by hand:

```
deadzone 10
key cross Z
pad cross a
pad l2 lefttrigger
key right-stick-up 8
key right-stick-up Keypad 8
pad right-stick-up -righty
```

Each line gives a control one key or gamepad input, a control without a line has none, and a stick used for a button needs a push halfway. The names are SDL's. A trigger passes on its pressure whatever button it drives. The deadzone is in percent, up to 50, and 0 passes the sticks on as they are. A key given to the game loses its use in the table above.

`--fullscreen` starts in fullscreen. `--widescreen` is the 16:9 setting, `--aspect 4:3|16:9|21:9|32:9` selects native presentation shape (ultrawide still needs game-specific projection patches), and `--patches games/mygame/patches.txt` writes the patches `ps2ctl port` collected, which `ps2ctl run` passes on its own. `PS2_SCALE=2` or `3` raises the internal resolution. As in the browser, the emulation, vector unit 1 and the GS each run on their own thread, which takes God of War II from 43 to 60 frames per second at the native resolution on the test laptop; `PS2_ONE_THREAD=1` puts everything back on one thread. The memory card file uses the same layout as the page's exported cards. On a Steam Deck the runner can be added to Steam as a non-Steam game, though nobody has tried it on one yet.

### GS backends

The GS runs as WebGPU compute shaders through SDL3's GPU API (SDL_GPU) and its WebGPU driver, on Dawn natively and on the browser's own WebGPU in the page. `ps2ctl` builds the pinned SDL this needs with `cmake/setup_sdl_webgpu.cmake`, because released SDL versions lack the driver, and reuses it until the pinned revision, its patches or the Emscripten version changes.

| Backend | Native (`--gs-backend` or `PS2_NATIVE_GS_BACKEND`) | Page (`PS2_WEB_GS_BACKEND`) |
| --- | --- | --- |
| `sdl` | default on x86-64 Linux and Windows | default |
| `wgpu` | wgpu-native, default on macOS, ARM Linux and Linux with a libstdc++ older than GCC 13's | direct Emscripten WebGPU |
| `software` | no WebGPU dependency | |

macOS stays on wgpu-native because the pinned SDL disables its WebGPU driver there, and Dawn has no Linux package for other processors. With the `wgpu` and `software` backends the native window needs SDL 3.2 or newer from the system (set `SDL3_DIR` if it is outside the standard search paths); without it the runner is headless. `--gs-backend` is an option of `ps2ctl setup`, `port` and `build --native`. The choice applies to the exploring runs and the final build, also when an existing build directory is reused, and lasts until the next `port` without it. The pinned wgpu-native is downloaded when it is needed.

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

The standalone runtime includes CDVD standby completion callbacks and busy
status, reclamation of the loader's one-shot IOP module-start stacks, SPU2
ADPCM end/loop and mixer arithmetic corrections, and opt-in IOP/SIF tracing.
VU1 generation retains existing table order and writes changed units only;
malformed recordings are rejected. The synthetic native IOP fixture exercises
standby completion and both module exit paths without game data. These
changes do not require the launcher.

### Native aspect ratios and progressive scanout

The shared GPU viewport and SDL fallback renderer respect the native aspect
option. The browser retains its existing 4:3/16:9 selector. DTV 480p scanout
uses full progressive rows, not analog field cropping; the queued display
registers retain the CRT mode and PAL flag for render-thread consumption.
The SDL_GPU fixtures test viewport borders at all four aspect ratios and
progressive, NTSC and PAL height calculations. `PS2_REQUIRE_SDL_GPU=1`
rejects failed requested SDL_GPU initialization instead of silently falling
back to software GS.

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

`PS2_TEXTURE_UPSCALE=2` enables GPU Scale2x on eligible textures (default 0).
`PS2_SPRITE_CLAMP=1` limits sprite UV filter footprints to reduce atlas bleed
(default 0). Both options work with the shared shader on SDL_GPU and legacy
WebGPU. Browser controls persist their values and reload to apply them.
Scale2x rejects rendered or aliasing textures and uses the bounded decode
arena. SDL_GPU disables decode coalescing when Scale2x is enabled.
The native and browser fixtures check expanded decode pixels against a CPU
reference at the configured internal resolution.

### Standalone Windows SDL_GPU setup

`ps2ctl setup` runs `cmake/setup_sdl_webgpu.cmake`, which also works on its own:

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

The standalone default is `build/sdl3-webgpu`; `ps2ctl` passes
`PS2_SDL_WORK_DIR=build/workbench` (as an absolute path) through
`cmake/setup_launcher_sdl.cmake` and keeps its packages there. Both use the same source patches,
Dawn compiler DLL setup and per-executable deployment. External package
users can still set `PS2_DAWN_RUNTIME_DIR`.

### Browser SDL_GPU

`ps2ctl build` builds the wasm SDL package with the same Emscripten SDK
as the game, and rebuilds it when the SDK changes. To build it by hand:

```bash
cmake -DPS2_ROOT="$PWD" -DPS2_WASM=ON -DPS2_EMSDK="$PWD/tools/emsdk" -P cmake/setup_sdl_webgpu.cmake
```

The page links SDL3 for GS compute, transfers, synchronization and direct
WebGPU presentation; SDL itself supplies the Emdawnwebgpu port dependency.
A dedicated SDL canvas sits behind the original input canvas. The shell still
handles input, audio, saves, fullscreen and multiplayer, and queues physical
pixel-size changes for the render loop. SDL_GPU attempts direct presentation in Firefox by default; legacy WebGPU
keeps its Firefox copy policy unless `?direct` is given. Direct presentation enables the shared
video effects. Native direct presentation also supports edge antialiasing via
`PS2_EDGE_AA=1` at launch, and `PS2_NO_DEINTERLACE=1` turns off field blending. The browser menu exposes internal resolution,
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
the launcher testing branch. Physical device coverage remains open.

## Saves

The page puts a memory card in slot 1 and keeps it in the browser's storage for the address you play from, so progress survives a reload. Games format and use it as they would a real card. **Export card** downloads it as a `.ps2` file in the layout PCSX2 uses, and **Import card** puts such a file back in the slot, so a card can travel between browsers or come from PCSX2. `?nocard` starts with the slot empty.

## Playing together

**Invite** makes a room on the server and copies a link to it. A friend who opens the link sees the game and hears it over WebRTC, and their keyboard, gamepad or touch controls become player 2. Their browser downloads neither the game nor the disc, so a phone can join a game a PC is running. The picture they get is the game's own resolution, compressed. Players on networks that cannot reach each other directly would need a TURN relay, which the page does not set up.

## Hosting

The page uses SharedArrayBuffer for its threads, so it has to be served cross-origin isolated, with `Cross-Origin-Opener-Policy: same-origin` and `Cross-Origin-Embedder-Policy: require-corp`. `ps2ctl serve` sends both headers, supports the Range requests the disc streaming relies on and sends the compressed copies of the large page files that the build leaves beside them. It listens on this machine only unless `--host 0.0.0.0` (or another address) says otherwise. `ps2ctl serve --build DIR --disc IMAGE [port]` serves a page and a disc from anywhere, `--game DIR` and `--record DIR` choose where discoveries are saved, and `--no-open` leaves the browser alone. Anyone who can reach the server can load the game, so keep it to yourself.

## Legal

This repository contains only original code and third-party code under its own license. It contains no game code or data. The generated C++ and the built WebAssembly are translations of the game's executable, so they belong to the game's owners: keep them on your own machine and do not publish them. Use disc images of games you own. Gran Turismo, God of War and PlayStation are trademarks of Sony Interactive Entertainment; this project is not affiliated with or endorsed by Sony, Polyphony Digital, Santa Monica Studio or any game publisher.

## Credits

The VLC tables of the MPEG decoder are adapted from [Play!](https://github.com/jpd002/Play-) (BSD 2-clause, notice in `runtime/src/ipu/NOTICE`). PCSX2, Play! and the ps2sdk headers were the references for much of the hardware and system behavior emulated here. wgpu-native and Dawn provide WebGPU natively and in the browser, and Emscripten builds the WebAssembly. libchdr (BSD 3-clause) reads CHD images. The launcher's window is drawn with Dear ImGui (MIT) on SDL3 (zlib), in Roboto (Apache 2.0) and Cousine (OFL 1.1).

## Experimental GT3 bring-up

See [the GT3 bring-up notes](docs/gt3.md) for the focused runtime/tooling changes,
synthetic and game-backed checks, snapshot compatibility and current validation limits.
This is not a claim of complete GT3 compatibility.

## License

The code in this repository is available under the MIT License, see [LICENSE](LICENSE). `runtime/src/ipu/tables.hpp` keeps the BSD 2-clause notice of Play!.
