# Changelog

All notable changes to this project are recorded here. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project uses [Semantic Versioning](https://semver.org/). While the recompiler is being built, a minor bump (0.**x**) marks a milestone and a patch bump (0.x.**y**) a fix. 1.0.0 will be the first build that plays the game. Past entries are never rewritten.

## [Unreleased]

### Changed
- **A new app icon**: "The Legend Of Zelda The Wind Waker Dock Icon" by [LexiLoo826](https://www.deviantart.com/lexiloo826) replaces the blue play triangle on Windows (`launcher.ico`), macOS (`AppIcon.icns`), iPad and iPhone, and the Linux applications menu. It is used as the artist allows, with credit (`tools/player-kit/launcher/icon/CREDITS.md`, `THIRD-PARTY-NOTICES.md`). The images are committed in `tools/player-kit/launcher/icon/`, and `make_icon.py`, `make_icns.py` and `make_ios_icon.py` pack them with the standard library only.

## [0.19.0] - 2026-12-05

### Removed
- **Aiming by motion**: aiming is by the right stick and the mouse; the gyroscope option is gone. Neither a controller's gyroscope nor the iPad's own is read, and the Controls page offers the mouse (right button held) or nothing to turn the GamePad. A settings file that still has `motion = gyro` reads without complaint and takes the mouse.
- Frame rates above 30 (`QILIN_FRAME_RATE`, `QILIN_STEPPED`, `qilin updates`), tried over two days and stopped by the owner: the game runs at its own 30 frames a second, as before (`docs/roadmap-and-design-targets.md`, step 8).
- **MSAA** (the `msaa` setting and its line on the Graphics page): in play it did nothing, as the game draws its scene in deferred passes and the multisampled targets all fell back to one sample; the internal resolution (above 100%) smooths edges and everything else. A settings file that still has `msaa` reads as before (`docs/graphics.md`).

### Fixed
- The settings menu's About line gave the version as "?": the menu's library now has it, as the program does (found adding F9's `info.txt`, which says it too).
- A stack overflow in the game's code is reported (what happened, the guest's registers and call stack, in the log) on every guest thread, where the report of it overflowed again and the game closed without a word: each thread keeps room for the handler (Windows) or gives it a stack of its own (Linux, macOS) (Mario Kart Double Dash's and Billy Hatcher's `report.cpp`).
- **The game starts and plays on a PC with no sound device**, where it stopped at once ("no sound output device", on a console that then closed): the sound made is let go, the log says so once, and a device is opened again every three seconds, so headphones plugged in later play. A sound call of SDL's that fails in play (a device or its driver gone wrong) no longer stops the game either: the output is closed and opened again (Toy Commander's and Mario Kart Double Dash's sound output, written for this one's shape, as Ridge Racer 7's).
- A Windows user name outside the system's code page (Japanese, Cyrillic or accented letters on an English system) no longer loses the data folder or stops the game: the folder is read from the environment as Windows keeps it, the log, the pipeline cache, the shader file (`QILIN_SHADERS` too) and F9's frame dumps are opened by their full names, and paths are printed as UTF-8 (`path::string()` threw for such a name, with nothing to catch it). If the log cannot be written, the console says so (Mario Kart Double Dash's and Toy Commander's handling).
- **A mistake in `windwakerhd.ini` no longer stops the game**: a line that does not read (an edit gone wrong, a setting from another version) is left at its default and every other line is kept, the file as it was is copied to `windwakerhd.ini.bad`, the clean file is written back, and the window says for 20 seconds which lines they were (the log has them all). Before, the game stopped at the first one. A refused value leaves nothing behind (`anisotropy = 3` stored the 3 before refusing it), and a control keeps its bindings unless its line reads. The settings are written to the disk before they take the old file's place (a power cut could leave an empty file), a file that is there but cannot be read stops the game rather than being overwritten with the defaults, a folder that cannot be written no longer stops the first start, a file saved with a byte-order mark reads, and a display or graphics device whose name has a `#` or a space at an end is written in double quotes and read back whole (Mario Kart Double Dash's settings; Punch-Out's byte-order mark).
- Back and Start pressed on a controller while another program had the keyboard opened this game's menu and paused it behind that program (controllers send their events whichever window has the focus): the menu now leaves keys, clicks and controller buttons alone until the game's window has the keyboard again (Mario Kart Double Dash's, Toy Commander's and Punch-Out's menus).
- Full screen switched with F11 or Alt+Enter is remembered for the next start: it was written to the settings only when the menu was closed afterwards (Mario Kart Double Dash's fix).
- **Every controller connected is used**, where only the first SDL listed was: a wheel's base or a virtual pad listed first left the real controller doing nothing. They are read as one (the buttons together, each stick whichever is pushed furthest). While another program's window has the keyboard nothing is held (pads, keys, the mouse's buttons), so a controller used in another program no longer plays the game behind it, and the rumble stops. The rumble is asked for a quarter of a second at a time and renewed while it is on, where one request for a minute was never renewed and a game that stopped left the pad shaking (Punch-Out's, Toy Commander's and Mario Kart Double Dash's host layer).
- Full screen follows the window to another display: choosing another display in the settings while in full screen, on a monitor whose refresh needed a mode of its own (`match_refresh`), took the window straight back to the old display, as the mode kept was the old display's (Billy Hatcher's fix). Whole-multiple scaling of a picture too narrow to have one column no longer divides by zero (Billy Hatcher's); a driver that lists no pixel format for the window gets a message, not an exception nothing catches; and closing the window no longer ends the sound output's part of SDL under it (Punch-Out's).
- The window survives what used to end the game or freeze it: a lost Vulkan surface (the display driver restarted, the window taken to a display another adapter drives) is made again, five times in a row at most; waiting for a window image gives up after a quarter of a second and drops that picture, where a compositor that stopped handing images out (a covered window, a display asleep) hung the game for ever; a swapchain the driver keeps calling suboptimal is rebuilt three times and then used, not rebuilt with a wait for the GPU at every picture; the window moved to another display, restored, or its display's mode changed rebuilds it; and minimised, the main loop waits a refresh's length a turn instead of spinning. The GamePad's own window the same (a lost surface closes it and it opens again). (Mario Kart Double Dash's host layer.)
- A failure in the window, Vulkan or sound layer (a lost graphics device, memory run out) is written to `windwakerhd.log` as every other stop is, not only to a console that closes with the game, names the Vulkan result (`VK_ERROR_DEVICE_LOST`, not a number) and says what a player can do about the commonest (Mario Kart Double Dash's host layer).
- macOS: the loader's `VK_KHR_portability_enumeration` is asked for only where it is offered, so the game also starts with MoltenVK's own library and no Vulkan loader (Mario Kart Double Dash's and Punch-Out's fix).
- **Hitches in play, a frame of up to half a second when new things came into view**: most of it was reading the game's translated shaders, whose file held them in 16 MB chunks, three kept unpacked, so each shader from another chunk meant unpacking 16 MB for a few kilobytes. The chunks are now 1 MB (and 48 kept): on Outset the longest frame in play went from 282 to 64 ms, and loading into the game from 486 to 119 ms. The shader file is 55 MB, from 24, and is made again by the next build. Textures take their GPU memory from 64 MB blocks, not an allocation each (NVIDIA's take about half a millisecond): the 48 textures on reaching Outset's houses, 78 ms, no longer make a long frame. A frame that takes the renderer over 50 ms, or comes over 60 ms after the last, is logged with what it made (pipelines, shaders, textures) and how long each took.
- **Link's voice and the sound effects played half as fast again, and as much higher**: the game mixes them itself in its final-mix callback, filling each sample it is handed at a 32 kHz step, and was handed 48 kHz frames (144 samples each 3 ms). AX now mixes its voices and runs the game's callbacks at 32 kHz (96 samples a frame), as the console does whichever renderer the game picks, and the host converts the result to the device's rate; `AXGetInputSamplesPerSec` says 32000. `QILIN_AX_LOG=1` logs each voice started, any aux callback, return volume or voice filter the game sets (none so far: the aux buses and filters go unused), and, every five seconds, how much the game's final-mix callback adds. The test programs build the same on Windows as on Linux (their file names no longer `.\`-prefixed).
- Outset's ground, paths and house fronts were black: a draw could take another fetch shader's vertex layout, as the game makes its fetch shaders afresh each frame in buffers it reuses; each draw now keeps the layout it was given (`docs/graphics.md`). `QILIN_DUMP_PIXEL` lists the draws reaching chosen pixels of a dumped frame.
- FXAA did little with the picture's smoothing off (`smooth = false`): it read the picture through the window's nearest-pixel sampler, so its blends along an edge snapped to whole pixels. It now blends between pixels itself (`host/shaders/fxaa.frag`).

### Added
- **A macOS download, and the iPad and iPhone from it.** `tools/player-kit/package-macos.sh` makes one universal disk image (`.github/workflows/player-kit-macos.yml`), as the other Qilin recomps' have: the shared launcher (7), MoltenVK and the player kit, which builds the game on the player's Mac from their `.wua` (or an extracted copy's `cking.rpx`) with Apple's clang. The app carries the iOS kit (`package-ios-kit.sh`, `tools/player-kit/ios/`), so its "Play on iPad" builds the game for an iPad or iPhone (iOS 16 or newer), installs it and copies the `.wua` across. The runtime builds for iPadOS and iOS (`QILIN_IOS`): SDL3's main with the window's thread on a 16 MB stack, MoltenVK linked in (volk in its own namespace, the surface from a Metal layer), the guest's 4 GB of address space asked for first (the app asks for Extended Virtual Addressing and the increased memory limit; built without them for a free Apple ID, the game says at start-up whether the iPad gave it the space all the same), the game found in the app's Documents, the data folder and the log there, fatal errors shown, the game parked and nothing drawn in the background, the menu inside the safe area without the window and refresh-rate settings, the GamePad's picture in a corner or swapped in (Back and the right stick together, besides Tab), and touch for the menu only. The translated shaders are built into the kit's game (`qilin shaders --cpp`), not put beside it. The macOS workflow builds the iOS kit for a device and the Simulator and runs the app's self test in an iPad Simulator (`check-ios-kit.sh`); `docs/platforms.md` records the design. The desktops are unchanged.
- **F9 captures the next frames for a bug report**: the next four pictures shown as PNG (with the settings menu open, the paused one; with the game showing no new picture for a second after F9, the picture as it is, marked as stuck), the log so far (`windwakerhd.log`), the settings and what the program knows of the machine (`info.txt`: version, graphics device, internal resolution, frame times), in one `.tar` in `captures` in the data folder; where it went is shown on screen for 6 s (and in the open menu) and logged. F9 still saves the renderer's dump of the next frame in `frames` as before. From Mario Kart: Double Dash!!'s and Ridge Racer 7's (`host/src/capture.cpp` copied as it is), with their writers' test (`qilin_capture_test`); the pictures are read back from the GPU as shown (`Renderer::read_back`).
- **Pipelines made ahead**: each pipeline the renderer makes is recorded by its key in `pipelines.keys` beside the driver's cache, and at the next start a worker thread makes them again while the game boots, so a draw finds its pipeline made rather than compiling it in the middle of a frame (after a driver update, when the driver's cache is thrown away, too). The driver's cache is behind a header of ours, given back only to the device and driver that wrote it and only whole; the keys only to the device that recorded them. The cache is written by that thread at a background priority, no longer on the renderer's thread inside a frame. `windwaker_pipelines_test` checks it without a GPU (Ridge Racer 7's `renderer_pipelines.cpp`, with Mario Kart Double Dash's saver thread). An existing `pipelines.bin` has no header and is not used once.
- **Shaders read ahead**: the same worker first reads the shaders of the recorded pipelines from `windwakerhd.shaders` (unpacking their chunks), so a draw finds its shaders read as well as its pipeline made: reading shaders was most of the time in the hitches measured on 2026-11-25 (222 shaders in 31 ms entering the game, 42 in 9 ms on Outset, since the chunks are 1 MB), and making pipelines ahead had left it on the drawing thread. Each shader is read once, by the worker or by the draw that needs it first (a draw waits only for the one the worker is reading at that moment), and found without a lock once read. `windwaker_pipelines_test` checks it.
- A watchdog's lines in the log: "the game has shown no new frame for 10 s" (stuck, or a long load; not while the menu is open), "the main loop has been stopped for 5 s", and when each goes again, for working out afterwards what a freeze was (Mario Kart Double Dash's, Billy Hatcher's and Punch-Out's).
- **A volume setting** (`[sound]` `volume`, 0 to 100, and `mute_unfocused`: silent while another program's window has the keyboard; the Game page's Sound lines), as the other recomps have. The game's own sound settings are untouched.
- **Frame interpolation** (`frame_interpolation`, on by default, with vsync; the Display page): the game still runs at its 30 frames a second, and the pictures between its frames are made for the display's other refreshes from the game's own values, each draw's constants and transforms blended with the same draw's in the frame before (linearly, so what lines up in both frames lines up between; fast turns as rotations; counters, wraps and steps left alone; cuts shown as they come). Each picture between resubmits the frame's recorded commands with the blended values, so it costs the GPU a frame's drawing and almost nothing on the CPU, and as many are made as the GPU has time for (one a refresh, or one every two or more refreshes). `interpolation_delay` (0 to 100% of a frame, 50 by default) sets how far behind the game's newest frame the pictures are: at 100% all between two frames (the smoothest), lower sooner, carried on past the newest frame as things were moving (extrapolated, a little overshoot where they stop or turn). The latency added, measured: about 12 ms plus the delay's share of 33 (about 29 ms at 50%). On the owner's PC (144 Hz, 200%): about 67 pictures a second in play, against 30 (`docs/graphics.md`). `QILIN_DUMP_BETWEEN=n` saves frames n-1 to n+1 and the pictures between them. Fixed before it was released: pictures from the wrong moment shown (the images of pictures still queued were written over); draws drawn in a different order each frame (what's see-through, sorted by distance) paired with each other and slid across; something put somewhere new slid there; values that jumped carried on past the newest frame.
- **A frame on the screen about 12 ms sooner**: the renderer carries each frame out as the game records it, in parts, rather than starting at its swap: the game issues three quarters of its commands some 11 ms before it, and only 1 to 3 ms of work is left at the swap (8 to 20 before). A frame is on the screen about 12 ms sooner, with or without interpolation; with it, the first picture towards a frame about 19 ms after it (37 before), the frame itself at a 50% delay about 36 ms (55), and a picture each refresh at 144 Hz, as the next frame's recording overlaps the GPU's pictures (`QILIN_NO_STREAM=1` turns it off; `docs/graphics.md`). The interpolation's delay is 25% of a frame by default, 50 before: a frame on the screen about 8 ms sooner again, its motion carried on a quarter of a frame past it.
- **Widescreen** (`widescreen` on the Graphics page: off, the screen's shape, 21:9 or 32:9; from the next start): Hor+, the game rendering more to each side at the wider size itself (2580x1080 on a 3440x1440 screen), the menus and HUD unstretched towards the middle. The game's render targets' pool takes 64 MB of MEM1 in place of the console's 32 (an instruction patch) so the wider targets fit (`docs/graphics.md`).
- **Faster**: the game's code uses the host's own floating point (`-DQILIN_EXACT_FP=ON` keeps Broadway's exact, for comparisons), and the renderer sets each draw's dynamic state only where it changes and no longer allocates per command. In play at 144 on the owner's PC: 67 frames a second before, 80 to 82 after.
- Overridable lifted functions (`rt::override_function`, `rt::call_original`); `QILIN_WATCH` (which lifted functions write some addresses), `QILIN_PROFILE_THREAD`; the profiler samples the renderer's thread and names modules outside the executable; automated runs off the screens with scripted input (`QILIN_TEST_WINDOW`, `QILIN_INPUT_SCRIPT`), and frames dumped at given seconds of a run (`QILIN_DUMP_SECONDS`).

### Changed
- **The players' launcher is launcher 6** (copied from Toy Commander's): Play on iPad builds an app that asks for entitlements again without them when a free team can't sign them, and says what that may cost; this project has no iPad build, so nothing changes for it.
- The system's sound mixer (Windows' volume mixer, PipeWire) names the game "The Wind Waker HD", not "SDL Application" (as the Xbox recomps, Rhythm Heaven Fever and APB set it).
- CI: the Vulkan layer's and the controllers' tests really run on the Linux jobs, under Xvfb with Mesa's software Vulkan and `QILIN_REQUIRE_GRAPHICS=1`, which makes a skip a failure (they returned "skipped" on every runner, so CI was green whatever the window's code did; Toy Commander's pattern); every job has a time limit and `ctest` a per-test one; a newer push to a branch or pull request cancels the run before it, while each run on `main` or a tag is in a group of its own so none is dropped; `permissions: contents: read`; compiler errors and warnings are annotations (`.github/matchers/compilers.json`, Toy Commander's file); the PowerShell scripts are parsed by a test wherever PowerShell is (Mario Kart Double Dash's); `macos-latest` is pinned to `macos-15`.
- README rewritten to the layout shared by the QilinRecomp projects: what works and how to build and play it, without the development history.
- **Ambient occlusion is off**: the game's own left a dark rim on the ground round Link's arms and legs. The sun's shadows are as they were (`docs/graphics.md`).
- Matrix products and the inverse (the SDK's and two of the game's own, the most called of its larger maths functions) and the game's Yaz0 decoder run as native code giving the lifted code's results bit for bit (`QILIN_NATIVE_MATH=check` compares them; `=0` turns them off). Each Cafe OS call checks for a thread switch once, not twice; indirect calls skip a forwarding function.
- **The Windows build uses Clang** (zig's, from Python's `ziglang` package, installed for you with pip), in `build-clang`: the game's own code runs about a third faster than with Visual Studio's compiler. `-Msvc`, or no Python, keeps Visual Studio's (in `build-game`).
- The lifter reads back only the volatile registers after a call to a function that keeps the calling convention, and copies small leaf functions into the files that call them.
- **The game's own code about 8% faster** (the title's 3D scene, frames not drawn: 93 to 166 a second before, 98 to 182 after, on the owner's PC); and 4 to 5% more with the callee-saved registers no longer written back before a direct call to a function that keeps the calling convention (102 to 198; the executable 129 MB to 115 MB). Native functions reach guest memory through an inline pointer (`rt::guest_base` was a call). Fused multiply-adds were calls into the C library's software `fma` (x86-64's baseline has no FMA instruction): with the host's floating point they are now a product and a sum there; `fctiw`/`fctiwz`, the GQRs' scales and `lfs` no longer call the C library or convert bit by bit; the lifted code keeps guest memory's base in a local (it was reloaded after every store) and writes back at calls only the registers a function assigns.

### Changed
- The renderer draws each frame on a thread of its own while the game goes on with the next (as the console's GPU works beside its CPU), a frame behind at most; GX2DrawDone waits for it.
- **No dynamic resolution** (the owner's choice): the game's 3D layers render at 1920x1080 always, the console's native size. The game fell to 1280x720 (the title started there, and gameplay drops to it when it measures a frame's GPU time as slow); an instruction patch, applied as the executable is lifted (`recomp/src/patches.cpp`, `docs/runtime.md`), turns its dynamic-resolution flag off. The title now builds 1920x1080 targets and 960x540 light buffers.
- **Faster builds with Visual Studio**: the game's 64 lifted files are compiled side by side (`/MP`), not one at a time; the build script picks how many at once from the cores and the memory (`QILIN_MSVC_JOBS`), and says how long the build took.
- **The game is given a Wii U Pro Controller** (the owner's choice): `controller = pro` in `[controls]`, the default. The player's controls feed a Pro Controller on padscore's channel 0 (`WPADProbe`, `KPADReadEx` with wut's `KPADStatus` layout, `WPADControlMotor` for rumble, a full battery); the GamePad stays attached but idle, as on a console; the GamePad's screen, touch and motion are off. Press A at Controller Selection and the game takes the Pro Controller. `controller = gamepad` (the settings' Controls page) brings the GamePad back.

### Fixed
- `QILIN_EXIT_AFTER_MS` works with the window too (it was read only by the build without one): the game is closed as if by the player after that time.
- **Twice the frame rate the machine allows**: the game no longer waits for each frame to be drawn. GX2DrawDone waited for the renderer to finish the frame just handed over (13 ms a frame on the owner's PC), so the game and the renderer worked one after the other; now the renderer keeps a copy of what the frame reads of the game's memory (vertex, index and uniform data) as it takes the frame, and GX2DrawDone waits only for that (under a millisecond). A frame that writes the game's memory from the GPU's side (a copy between surfaces in memory) still waits in full. Textures the frame reads for the first time are still read when it's drawn.
- The renderer no longer hashes every texture every frame: the game invalidates whole ranges of memory each frame, and each invalidated texture was hashed to see whether it had changed (a third of the renderer's time). On Windows the guest's memory is now reserved with the host tracking writes to it, and a texture is hashed again only if a page under it was written.
- Recording the game's drawing calls (about 17,000 a frame) is cheaper: each call's way of being recorded is worked out once, not by comparing names on every call, commands are moved rather than copied, and the frame goes to the renderer without a copy. `OSGetCoreId`, `OSGetCurrentThread`, `OSGetThreadSpecific`, `OSSetThreadSpecific` and `OSIsMainCore` no longer take the scheduler's lock (the calling thread's own state): the game calls them thousands of times a frame.
- Measured on the owner's PC (Ryzen 7 5800X, GTX 1080 Ti, internal resolution 200%), the title's scene: 30 frames a second, the most the old pacing gave and all it could reach, to 64 with `QILIN_FRAME_RATE` (the game at its own speed).
- **Builds on Linux and macOS** (broken since the GPU thread came in): `std::exchange` without `<utility>` (GCC, Clang), the profiler's host instruction pointer read with Linux's `ucontext` fields on macOS, and `std::format` in runtime code (`kernel.cpp`, `renderer.cpp`), which macOS's library has only from 13.3 (the runtime goes back to 10.15): printf there, as the rest of the runtime does.
- **The game ran at 15 to 20 frames a second and slowly**: a swap waited for its refresh, and then the game, pacing itself as on the console (after a swap it waits for refreshes until GX2GetSwapStatus's flips catch up with the swaps), waited for another, a third or more of every frame lost. A swap is now queued and flipped at the first refresh at least the swap interval after the last flip, as the console does; a swap waits only with both scan buffers queued. Timed with the frames not drawn (`QILIN_SKIP_RENDER=1`): a steady 30 a second on the title, from 22-28.
- One of the game's threads turns its message loop over millions of times a second while it waits for a few microseconds to pass; every send and receive took the scheduler's lock, and so did every Cafe OS call's preemption check and every GX2 call, holding the other threads up. A message queue now has a lock of its own, taken alone when nobody waits on the queue (a lock-free table finds it); the preemption check reads each core's best ready priority without the lock; GX2 reads the calling thread's core without it.
- **Ground, beaches and cliffs drawn black, people too bright**: the game draws into level 0 of a buffer (the half-size linear depth at F4209000, the light buffers) that it describes with one level, and reads it as a texture described with two. The renderer made two images for the two descriptions, so everything that read the buffer read one never drawn into (zeros). One buffer is now one image, with the most levels any description gives it; one made with fewer is copied into it. Found with the frame dump's raw buffers: the linear depth was 0 everywhere, now the depth it should be.
- **Menus, text boxes and the speech arrow drawn as stripes**: a small 2D-tiled texture from the game's files keeps its 2D tiling, padded to a macro tile, however small it is (all 435 of the game's 2D-tiled layout textures are so, by the sizes their files record); it was read 1D-tiled. A macro tile is also wider for 1- and 2-byte elements (128 and 64), as the files show. `GX2CalcSurfaceSizeAndAlignment` still lays out a small first level 1D-tiled (laid out 2D, the game's heaps overflow) and now says so in the surface's tile mode.
- Test Wind Waker HD.bat now moves the F9 frames into the logs folder (PowerShell can't move a folder to another drive: copied, then removed).
- Frames are no longer held to 12.5 a second: a swap is shown at the first refresh at least two after the last one's, as the console's display does it, not two refreshes after the swap is asked for (which added up to 33 ms to every late frame).
- The frame-time readout (F3) no longer says "waiting for frames" when the game runs below the screen's refresh rate.
- Choosing the Pro Controller no longer stops the game with "call to 0270CED0, which isn't the start of a function": the recompiler now treats a lone `blr` straight after another `blr` as an empty function (a C++ empty virtual method reached only through its vtable). Twelve were missing.
- **The title's boat showed only its head**: the game draws it into the 1280x720 picture and, as a second output, the 480x270 bloom buffer. Latte clips each target to its own size; Vulkan's render area can't exceed an attachment, so the whole draw was cut to 480x270 (the picture's top-left corner, where the head is). A colour target smaller than the largest is now left out of the draw (its writes dropped) and the rest drawn in full. Checked on the title: the hull is back.
- GX2's GPU timestamps (`GX2SampleTop/BottomGPUCycle`) are the time of the last swap, a tick on per sample, as the renderer carries a frame out at the swap: sampled when recorded, they measured the CPU's time to build the frame as GPU time, which the game's dynamic resolution (`fn_0272AA80`, 1920x1080 down to 1280x720) reads.
- Shader registers start at zero (as do the indexed register file and the branch stack): a program that reads one it never wrote got undefined values, which NVIDIA's driver made garbage (black patches on Link's hair and parts of the logo's boat missing, on the owner's GTX 1080 Ti; lavapipe gave zeros). All 30,011 shaders still validate.
- A pipeline the graphics driver can't compile (NVIDIA's compiler refused one on the title's island) no longer stops the game: it's logged once, its two shaders are saved beside the pipeline cache (`failed_<vs>_<ps>.*.spv`, which `Test Wind Waker HD.bat` zips into the logs folder), and its draws are skipped.
- **Sound played half as fast again, with a tapping about twice a second** (heard on the owner's PC): a voice's rate is against 32 kHz on the Wii U whichever renderer mixes (the game plays its 32,000 Hz music at a ratio of 1.0); a looping voice jumps to its loop offset only when it plays its end sample, as the DSP compares for equality (the game's music chains blocks with the loop offset beyond the end); and a streamed voice (`AXSetVoiceType` 1) keeps its ADPCM history across the jump. Checked on a recording of the title music: no clicks left.
- **Windows builds stopped at the title** with "no native code yet for ErrEulaCalc...": Visual Studio's linker folds identical functions together, and the runtime's marker for a missing function (an empty one) became the same function as every system function that does nothing. A missing function is now a flag on its slot.
- `KPADReadEx` on a channel with nothing on it reports an invalid controller (-2), not "no samples" (-1), which had the game read a stale sample's extension type.

### Added
- `QILIN_PROFILE` also reports which thread holds each core, how long threads wait for a core, and what blocked threads wait on; GX2 logs the swap rate every 300 swaps; `QILIN_SKIP_RENDER=1` times the game's own code without drawing.
- The profiler also lists the host code the time goes to, by address in the executable (`windwakerhd.map`, which Visual Studio now writes and Test Wind Waker HD.bat keeps with the logs). Frame dumps list a small draw's indices, and `QILIN_DUMP_DRAWS=n` carries out only the dumped frame's first n draws.
- The profiler (`QILIN_PROFILE=1`, which Test Wind Waker HD.bat sets) samples each running thread's host instruction pointer and reports the lifted functions the time is spent in, and how much goes to host functions (Cafe OS calls) and from where. Before, it reported the last import each thread had called, which said little.
- Frame dumps (F9) also write the one-channel float and depth buffers raw (`.r16f`, `.r32f`, `.d32f`), which an 8-bit picture clamps, and each draw's first four constant registers.
- F9 saves the next frame for bug reports (each draw's state and shaders, its pictures and textures) in the settings folder's `frames`; Test Wind Waker HD.bat moves them into the logs folder.
- `QILIN_PROFILE=1`: a sampling profiler. Every millisecond it notes, for each guest thread holding a core, the function its last call came from; every ten seconds the log gets the busiest twenty and each thread's share. `Test Wind Waker HD.bat` turns it on.
- The renderer's log line every 300 frames says where a frame's time goes: the frame (swap to swap, average and slowest), the renderer's own CPU time, and its wait for the GPU; the rest is the game's code.
- **Graphics settings** (the settings' Graphics page and `settings.ini`), as the sister projects have them, with what Cemu's graphic packs for this game do (`docs/prior-art.md` §4): internal resolution (`auto`, or 50 to 400 %), shadow resolution and light-buffer resolution, MSAA (2, 4 or 8 samples, resolved at the end of each pass), FXAA, AMD FSR 1 (EASU and RCAS, with a sharpness), texture LOD bias, and a bloom slider (0 to 150 %: 80 to 90 % takes the edge off it). The presets set them too. Written with the shaders validated (all 30,011) and a start-up run.
- Sound: each voice's low-pass and biquad filters (`AXSetVoiceLpf`, `AXSetVoiceBiquad` and their `...Coefs`), with the structures' layouts read from the game's own calls (`ax_dsp.hpp`; tested by `windwaker_ax_dsp_test`). The biquad's fixed point is 2.14, its feedback added as stored, and its output saturates.
- The analysis finds every instruction in the game's text: unknown 0 (was 373 words in 6 spans). A function whose own switch branches back above its `bctr` was taken for a label of the function before it (one that starts with a stack frame straight after a return is an entry now), and the compiler's floating-point save and restore routines weren't entered after the data word in front of them (a word no instruction encodes ends a run now, as padding does). `qilin coverage` counts such words as data, and gives code as a share of the instructions.
- The GamePad's screen in a window of its own (the settings' "The GamePad's screen"): a second window on the same GPU, presented without waiting for its display so the main window keeps its pace; the mouse over it is the touch screen; closing it puts the picture back in the corner.
- Every system function the game imports has native code: `AXDecodeAdpcmData` was the last (DSP ADPCM decoded on the CPU, its state's layout read from the game's call). A function looked up with `OSDynLoad_FindExport` that has none is now said when it's looked up.
- Graphics: every GX2 primitive mode but rectangles (line loops, quad strips and the adjacency modes added); point sizes (through the vertex shaders: every vertex shader now writes `PointSize` from its record) and line widths; alpha to coverage (a threshold at half, with one sample); sampler border colours from their registers (`VK_EXT_custom_border_color`, else the nearest standard colour); the geometry stage's resources accepted (the game has no geometry shader). All 30,011 shaders still validate.
- Graphics: volume textures sampled at the nearest of their slices (their z coordinate converted where the record marks the unit; the vertex attributes move up a word in the record, to 54). All 30,011 shaders validate.
- Graphics: logic operations (ROP3 codes as Vulkan's), and depth clamping where the game turns z clipping off; both in the pipeline's key.
- Sound: the aux buses. Each voice's sends to aux A, B and C are mixed; each television bus with a callback (`AXRegisterAuxCallback`: the game's reverb and echo) has its mix passed to the callback and returned at the bus's volume (`AXSetAuxReturnVolume`). The callback's arguments (channel pointers, context, and the channel and sample counts) are read from what the game's callback does with them. Not yet heard: written without a run, to be listened to.

## [0.18.0] - 2026-11-22

Into the game: from the title through Controller Selection, File Selection and naming Link, the prologue, and onto Outset Island.

### Added
- `QILIN_TRACE=<text>` traces only the native functions of the library named, or whose names hold the text (any case): `QILIN_TRACE=swkbd` for the software keyboard, whose functions the game finds with `OSDynLoad` (those calls are traced now too).
- `QILIN_INPUT_LOG=1` logs each change in the GamePad buttons the game reads.
- The renderer reuses a frame's descriptor sets that have the same contents, and its once-every-300-frames line counts the sets made and the bytes uploaded.

### Added
- `GX2CopySurface` between two surfaces in memory (the game retiles small textures this way) is carried out on the CPU, each surface's tiling followed (`texture::copy_level`, tested by a round trip through 2D tiling).

### Fixed
- The software keyboard on its own (`SwkbdAppearKeyboard`, which the game uses for Link's name, drawing the name itself): the text typed goes into the buffer the game's `ReceiverArg` names, each `SwkbdCalc`, limited to its size (eight characters for the name). Naming Link on the computer's keyboard works: the first quest log is made and named.
- The GamePad's touch samples say neither coordinate is valid when the screen isn't touched, as the console's do. The game goes by that, not by the touched flag: it had seen a finger held at the screen's corner, and its menus took no buttons, so the Controller Selection screen could not be left. The game now reaches File Selection.

### Changed
- The game's thread gives its core up while the renderer carries out a frame (`kernel::outside`), as the console's GPU works beside its CPU: on a slow GPU, the threads that share the core had waited for it for the whole frame.
- `GX2CopySurface`'s note for copies not yet carried out names the surfaces' dimensions, formats, sizes and tiling.

## [0.17.0] - 2026-11-22

The renderer: the title screen draws.

### Added
- The engine's shader archives (`BAHS`, `.sharcfb`) are read: their layout is in `docs/graphics.md`. `qilin assets` counts the shader programs in a content folder (the whole game: 11,765 distinct vertex and 18,246 pixel programs) and, with `--check`, checks a run's programs against them.
- `QILIN_SHADER_DUMP=<folder>`: the game writes each shader program it uses there, once.
- A decoder for Latte's shader microcode (`recomp/src/latte.cpp`, from AMD's published R700 instruction set): `qilin assets --decode` decodes all 30,011 of the game's programs and counts the instructions they use; `--show` disassembles one.
- The shader translation's first pass: Latte programs to SPIR-V (`latte_spirv.cpp`, over a SPIR-V builder of our own, `spirv.cpp`). `qilin assets --spirv <folder>` translates the game's programs: 30,008 of 30,011 become modules that `spirv-val` accepts (the other 3 use loops, not yet translated). Not yet used for drawing.
- The console's standard system font (`OSGetSharedData`), which the game decodes at start: Noto Sans (SIL Open Font Licence 1.1) stands in for it, fetched by CMake at a pinned commit and embedded. Without a font the game made NaNs from its metrics.
- The shader translation takes the renderer's interface (`recomp/src/shader_abi.hpp`): constants and uniform blocks through a per-draw record at a buffer device address, textures in a descriptor set per stage, vertex attributes pulled and decoded in the shader from the game's own big-endian data in any of GX2's attribute formats, clip-space z made Vulkan's, and the alpha test. Registers are variables and the non-IEEE multiply a function, which shrank the modules from 2 GB to 808 MB; all 30,008 still validate.
- BC1-5 textures are decoded on the CPU where the GPU can't sample them (the Raspberry Pi 4's, for one), where the game had stopped; `QILIN_DECODE_BC=1` forces it. Tested by `windwaker_texture_test`.
- The pipelines made are kept between runs in the save folder (`pipelines.bin`).
- Shaders: DX10 loops (LOOP_START_DX10, LOOP_END, ALU_BREAK, LOOP_BREAK, CONTINUE) are translated as structured loops, so all 30,011 of the game's programs translate and validate. `qilin assets --spirv` writes any program it can't translate, for `qilin latte`.
- Textures are 2D arrays throughout (shaders and views): arrays, shadow cascades and cube maps (Latte's faces, their coordinates moved from [1, 2]) sample their slices, where they had seen only the first. `GX2CopySurface` into a texture's surface keeps the copy for the texture to read. The upload blocks have the transfer usages copies need (validation found it).
- Shaders: a VTX_FETCH in a texture clause is decoded with the vertex fetch's encoding (its source component and byte offset): every row of a skinned model's bone matrices had read the same index, stretching palm trees across the screen. The title screen now draws as it should.
- Shaders: the integer shifts (`ASHR_INT`, `LSHR_INT`, `LSHL_INT`) run on the vector units as well as the trans unit, as on R700-class chips: the decoder had put them in the trans slot, so a group's other trans instruction and the next group's `PV` read went wrong. The title's logo now draws.
- Shaders: JUMP and ELSE no longer pop the active-mask stack in the translation (they pop only when they skip ahead, standing in for what they skip, which the straight-through translation runs anyway): nested branches were wrong, and the title's sky was missing.
- The renderer re-reads an invalidated texture only if its memory changed (the game invalidates about 85 a frame). `qilin latte <file>` disassembles a program the frame dump wrote.
- The title screen draws: its 3D scene and its text (not yet its logo). Uniform blocks are uploaded as they are (the game keeps them little-endian), and GX2's winding goes to Vulkan unchanged. The frame dump also lists each draw (`frame<n>_draws.txt`); `QILIN_RENDER_DEBUG=nodepth,nocull` turns off depth tests or culling.
- Textures: the game's textures are read from memory, detiled from Latte's linear, 1D and 2D tiled layouts (`texture.cpp`), converted where Vulkan lacks the format, and re-read when the game invalidates them; its samplers are decoded from their register words. The title's text draws right. `QILIN_DUMP_FRAME=n` writes the renderer's buffers at frame n as image files.
- Draws: the renderer carries out `GX2DrawEx` and `GX2DrawIndexedEx` with the build's shaders, pipelines made as the game needs them, Latte's fixed-function registers decoded (the game sets them raw), context states, vertex attributes decoded in the shaders, and the game's own fetch shaders read from their microcode. The device now requires buffer device addresses (core in Vulkan 1.3) and uses `independentBlend` where there is one.
- `qilin shaders <game> -o <file>`: every shader in the game translated and stored compressed (21.4 MB, from 747 MB), keyed as the runtime finds them; the game's build makes it and puts it beside the executable. Zstandard's compressor is built for the tools from the same pinned source.
- The renderer's first part (`renderer.cpp`): the game's colour and depth buffers become Vulkan images, and their clears, surface copies and copies to the television's and the GamePad's pictures are carried out on the GPU, the window showing the results. Draws are next.
- The software keyboard (naming Link, writing a Tingle Bottle) is the player's keyboard: a box over the game shows the game's hint and the text as it's typed, within the game's length; Enter gives it to the game, Esc cancels. Typing goes through SDL's text input, so a tablet's on-screen keyboard and input methods work. Before, the game stopped there.
- `QILIN_FP_NAN_TRAP` (a CMake option, off by default): lifted code calls `qilin::rt::fp::new_nan()` wherever it makes a NaN from operands that aren't, for a debugger to stop on.

### Fixed
- GX2's calls copy the structures they're given (colour and depth buffers, surfaces, textures, samplers, shaders) when they're called, as the console's GX2 does: the game passes some from its stack, and by the swap they were gone.
- Threads start with the paired-single quantisation registers GQR2-5 in the fast-cast formats (u8, u16, s8, s16). The game's cloth simulation loads 16-bit angles through GQR3 on a thread that never sets it; with zero there it read floats, diverged, and the title's scene stopped on a NaN. With this the title runs.
- A DSP ADPCM voice's current offset is never left on a frame's header (it steps to the next frame's first sample at once), as a program reading it expects; the sound test caught it on macOS.

## [0.16.0] - 2026-11-21

The game runs its logo and title screens (not drawn yet).

### Fixed
- GX2's fetch shaders are the console's size: the game builds one for each of its 3,000 particle emitters from a fixed heap, which ours overfilled.
- GX2's surface sizes follow Latte's tiling (1D tiling for levels smaller than a macro tile, power-of-two mip levels), instead of rounding every level up to a macro tile.

## [0.15.0] - 2026-11-21

The game reaches its first frames and its logo scene.

### Added
- `qilin assets <content folder>`: opens Yaz0 and SARC archives as deep as they go and GX2's shader files, and counts the rest by type (the plan for the shaders' translation: `docs/graphics.md`).
- AX runs the game's final-mix callbacks after each mix (the television's comes back to be played). The game's audio thread waits for them.
- The error viewer (`erreula`) and the software keyboard (`swkbd`), both hidden: showing either stops the program, saying so (the keyboard is still to make).
- The file system logs each path the game asks for and doesn't find, once.

### Fixed
- Function addresses built with `lis`/`addic` (as Green Hills builds some) are found as functions: 27 more, one of which the game calls through a pointer.
- GX2 keeps an open display list for each core, as the console does: the game records on two at once.
- `OSSetThreadAffinity` on a thread object not yet created sets its attributes, as the game expects, instead of stopping.
- The Windows scripts build afresh when the project folder has moved since the last build, instead of stopping on CMake's complaint about the old folder.

## [0.14.0] - 2026-11-21

The game's swaps reach the window.

### Added
- GX2 carries out the clears and the copies to the scan buffers at each swap, and the window shows both pictures as the game last cleared them (the rest of the drawing is recorded, not drawn yet). Without a window, the first swaps' colours go to the log.
- A C test program starts GX2 as a game does (the scan buffers, two colour buffers, a clear inside a display list), swaps twice and checks the pictures' colours.

### Fixed
- The sound test counts the mixer's frames against the time that actually passed, so a busy machine that oversleeps no longer fails it (it failed once on CI's macOS runner).

## [0.13.0] - 2026-11-21

Sound: AX's voices, mixed and played.

### Added
- AX (`snd_core`, `windwaker/src/ax.cpp`): 96 voices by priority, 16-bit and 8-bit PCM and DSP ADPCM with loops, pitch, volume ramps, the mix into the television's stereo at 48 kHz every 3 ms, the game's frame callbacks on the runtime's AX thread, and the mix to the host's audio (mono if the settings ask). The aux buses (reverb, echo), final-mix callbacks, voice filters and the GamePad's own mix aren't in yet: each is logged once when the game first uses it.
- A C test program plays a PCM voice at twice its pitch to its end and an ADPCM voice in a loop, and counts the frame callbacks.
- The decoder agrees with GNU objdump over every word of the game's code (`docs/rpx-analysis.md`).

## [0.12.0] - 2026-11-21

GX2's first part: the game initialises its graphics and builds its render targets.

### Added
- `windwaker/src/gx2.cpp` and the plan for graphics (`docs/graphics.md`): GX2 at its API, carried out on Vulkan 1.3, the game's shaders translated at build time. In so far: initialisation, the television's and the GamePad's scan buffers (the game asks for 1080p and 854×480), the swap paced to the display's 60 Hz and the swap interval, the GPU's clock; every drawing call recorded (with display lists and context states), counted each frame and logged, not yet drawn; fetch shaders (holding the attribute streams), the shaders' register getters, samplers (in the GPU's register encoding), and surface sizes (`GX2CalcSurfaceSizeAndAlignment`: conservative for now, to be matched against the game's own texture files).
- On the game: it initialises GX2, sets up its scan buffers and context states, makes its render targets, and goes on to read its files, which this workspace doesn't have yet (`content/`): there it stops.
- `Extract content.bat` (and `-Content` for `tools/analyse-game.ps1`): the analysis, plus the game's `content/` folder written out and listed with its files' sizes (`analysis-out/content-list.txt`), so a session can ask for the files it needs.

### Changed
- **The repository is now Qilin1066/WindWakerHD--QilinRecomp** (renamed by the owner, as were the sister projects: PunchOutWii--QilinRecomp, GBTGhoulies--QilinRecomp, ApbArcade--QilinRecomp, and Beat the Beat's, now RhythmHeavenFever--QilinRecomp; GitHub redirects the old names). Links and docs follow; the settings folder is unchanged.
- The lifted code's header no longer names each import's library: every lifted file includes it, so a change there rebuilt the whole game (35 minutes) for nothing.

### Fixed
- **Every controller works the F1 menu**, not only the first one SDL lists (which can be a virtual pad or a wheel's base): Dear ImGui's SDL3 backend is set to read them all, as in the other QilinRecomp projects.

## [0.11.0] - 2026-11-21

The game runs its start-up, up to its first graphics call (`GX2Init`).

### Added
- What coreinit gives a Green Hills program (`windwaker/src/crt.cpp`): the C library's variables (`_iob` with room of its own, `environ`, `__gh_FOPEN_MAX`, the cleanup and exception hooks), its locks, `errno`, `exit`; and coreinit's small calls: the system information, the calendar, rendezvous, thread queues, the user settings (the language from the settings file), the debugger, the HOME Menu and dimming (neither exists here), the system fonts (not available: logged).
- The libraries for what this port doesn't have (`windwaker/src/offline.cpp`), answering as a console with no network, no Nintendo Network ID, no Wii Remote would: `nn_ac`, `nsysnet`, `nlibcurl`, `nn_act`, `nn_boss` (SpotPass), `nn_olv` (Miiverse: the Tingle Bottles), `padscore`, `sysapp`, `vpadbase`.
- On the game: its start-up runs (the C library, the heaps, the file system, the saves, about 5,000 calls into the runtime) and stops at `GX2Init`, the first of the 108 graphics functions.

### Changed
- An import library's name loses a trailing `.rpl` (the game names Miiverse's `nn_olv.rpl`).
- The repository is `Qilin1066/WindWakerHD--QilinRecomp` (renamed by the owner).

## [0.10.0] - 2026-11-21

The game's own executable: read, analysed, and lifted whole.

### Added
- The first analysis of the owner's copy (`docs/rpx-analysis.md`): the European release, version 0, Cafe SDK 2.09.11, the Green Hills compiler; 398 imported functions and 10 variables from 18 libraries. Its SHA-256 is recorded as the supported build.
- Import sections are put where the program's code expects them (`place_imports`, `rpx.cpp`): Nintendo's linker resolved the code's references to Cafe OS as if the imports sat just past the code, leaving the relocations for the console's loader. Every reference to one section must agree, or the load fails.
- The control-flow pass handles Green Hills' code: its register save and restore routines (entered at any register), its switches (tables of branches in the code, in two forms, with or without a bound), and its out-of-line prologue. On the game: 39,680 functions covering 99.98% of the code, 293 switches, 5 suspects (switches with no bound, reported).
- The lifter lifts `lswi`/`stswi`, and the Espresso's user-mode GQRs (SPRs 896-903); both are in the differential test. Calls to a weak function nothing defines are lifted as traps (the program checks before calling). On the game: every function lifted, none stubbed.
- Imported variables can live anywhere: the lifted code takes their addresses from the runtime (`rt::import_address`), so a variable bigger than its import slot (the C library's `_iob`, say) can be given room of its own (`rt::provide_data_at`).
- `qilin lift --files n` splits the code into files of about the same number of instructions (the compiler's time and memory go by those), not the same number of functions.

### Changed
- **Licence: GPL-3.0** (`LICENSE`), as in all the QilinRecomp projects, in place of MIT: anyone may use, share, change and sell it, but whatever they distribute that is built from it must come with its full source under the same licence. Earlier versions stay under MIT.

### Fixed
- A switch's default case ends with a return after its trap: Clang 22 crashed on the lifted code when it ran on into the first case.

## [0.9.0] - 2026-11-21

Aiming by motion.

### Added
- The GamePad's motion sensors follow a model of it being turned: its orientation integrated from turning rates, and the gyroscope, angle, direction and accelerometer read from it (`input.hpp`'s `MotionSensors`). The units and axes are as described in `docs/runtime.md`.
- What turns it, in the settings (Controls page; `motion` and `motion_speed` in `windwakerhd.ini`): a controller's gyroscope (the default, where SDL can read one), the mouse with its right button held (the pointer held in the window meanwhile), or nothing.
- The host layer reads a pad's gyroscope, the mouse's movement and right button, and can hold the pointer.
- Tests: quarter turns about two axes, the units, and 100,000 small steps staying a rotation; the idle test program reports how far the GamePad has turned.

## [0.8.0] - 2026-11-21

The GamePad's picture and its touch screen.

### Added
- The window shows a second picture, the GamePad's, as the settings choose: in the bottom-right corner over the television's (its size adjustable), swapped in with Tab, or hidden. The host layer draws two pictures (`Display::present_pair` and `present_images`) and says where the mouse is on each.
- The touch screen: the mouse on the GamePad's picture, its left button held, is a touch where the pointer is (and not also the GamePad button bound to the mouse).
- The idle test program reports touches. Tests: the corner picture's place (`qilin_layout_test`, and drawn into a headless target in `qilin_vktest`, which skips without a GPU).

### Changed
- The settings menu offers "A window of its own" greyed out (not made yet), and says that clicking the GamePad's picture touches it.

### Fixed
- A choice in `fs.cpp` made at compile time is written `if constexpr` (MSVC's warning C4127, CI's Windows job for v0.7.0).

## [0.7.0] - 2026-11-21

Saves, libraries found by name, and closing the game.

### Added
- `nn_save`: the save calls over the file system, in each account's save folder (`/vol/save/80000001` for the first) or the title's common one.
- Dynamic loading (`windwaker/src/dynload.cpp`): `OSDynLoad_Acquire` for the Wii U's system libraries, `OSDynLoad_FindExport` for their functions (any the runtime provides, imported or not; one it doesn't stops the program when called, naming it) and variables, and the rest of `OSDynLoad_*` a program calls.
- ProcUI (`windwaker/src/procui.cpp`): always in the foreground; closing the window tells the program it is exiting (its exit callbacks, then `PROCUI_STATUS_EXITING`) and gives it up to five seconds to finish. `QILIN_EXIT_AFTER_MS` does the same without a window.
- The runtime can find any provided function or variable by name (`rt::find_native`, `rt::data_export`) and give a function it lacks an address that stops loudly (`rt::missing_native_address`).
- Tests: C programs for `nn_save` (with the file system's), dynamic loading (and a missing function called), and ProcUI's main loop.

### Fixed
- `pack_wua` failed to build with GCC's warnings as errors (CI's GCC jobs for v0.6.0).

## [0.6.0] - 2026-11-21

The file system.

### Added
- coreinit's file system (`windwaker/src/fs.cpp`): files and folders on the title's volumes (`/vol/content`, `/vol/code`, `/vol/meta`, read from the player's `.wua` or a dump's folder) and a save volume (`/vol/save`, a folder in the data folder); names in any case; current folders; every call in its synchronous and asynchronous form, the latter reporting to a callback on the runtime's I/O thread or as a message. Errors a program doesn't handle stop it, naming the call and the path.
- `qilin`'s title lookup also gives where the title's files are (`open_game_files`).
- Tests: a C program uses the file system on a small test title, both as a dump's folder and packed as a `.wua` (`pack_wua`, a packer for the tests).

### Changed
- The game's runtime is built once, as libraries, and linked into each program: only `main.cpp` and the lifted code are built per program, so a build compiles the runtime once rather than once per test program.

## [0.5.0] - 2026-11-21

The GamePad's input.

### Added
- `vpad` (`windwaker/src/vpad.cpp`): `VPADRead` with the buttons, both sticks and the touch screen from the player's controller and keyboard through the bindings (`input.*`), the touch screen's calibration, rumble, and the GamePad's screen mode. The motion sensors read as a GamePad held still (aiming by motion is still to design).
- Tests: the bindings make the right GamePad state (buttons by where they sit, keys pushing a stick all the way, two directions clamped to the circle); a C program reads the GamePad as a game does. Checked by hand on a virtual display: keys pressed in the window reach the program's `VPADRead`.

### Fixed
- The C test programs are compiled for the 750's floating-point unit (the hard-float ABI); they were built for software floating point, which made a program comparing floats call the compiler's helper functions.
- A name in `settings.cpp` shadowed another, which GCC rejects with warnings as errors (CI's GCC jobs for v0.4.0).

## [0.4.0] - 2026-11-21

The window and the settings menu, the same as the other Qilin recomps'. The game draws nothing yet: the window is black until GX2 is in.

### Added
- The host layer from PunchOutWii-QilinRecomp (`host/`): the window and its events (SDL3), Vulkan through volk, the picture's presentation (fit, whole multiples, stretch; plain or CRT), full screen, frame times. Given this game's names and data folder (`qilin/windwakerhd`), and the left stick on its own (the GamePad's left stick isn't its D-pad).
- The settings file, `windwakerhd.ini` (`windwaker/src/settings.*`), and the settings menu (`windwaker/src/menu.*`, Dear ImGui), as the other recomps have them: F1 or Esc (a controller: Back and Start together); Controls, Display and Game pages; Close and Quit top right; the game paused while it's open; saved on closing. The Controls page has the GamePad's buttons (by where they sit on it), and keys for its sticks; the Display page adds how the GamePad's own screen is to be shown; the Game page has the Wii U's language (the European release's five) and TV sound.
- Pausing: the game's threads stop at their next switch point while the menu is open.
- `windwakerhd` built with `-DQILIN_GAME=<your copy>` now opens the window and runs the program beside it; the log goes to `windwakerhd.log` in the data folder.
- `Play Wind Waker HD.bat` and `Update Wind Waker HD.bat` (Windows), with `tools/build-windwakerhd.ps1`.
- Tests: the settings file reads back what it writes and refuses bad lines by number; the frame-time statistics; the window's Vulkan side and a controller (both skip without a GPU or a display, as on CI). The windowed runtime is built on every CI platform.

## [0.3.0] - 2026-11-21

Threads, synchronisation, alarms and heaps: the parts of `coreinit` a program's start-up needs first. Still nothing from the game itself.

### Added
- The scheduler (`windwaker/src/kernel.*`): guest threads on host threads, three guest cores, Cafe OS's priority rules where a program can see them (`docs/runtime.md`), and a report instead of a hang when every thread waits for something nothing will do.
- The thread functions, mutexes, fast mutexes, condition variables, events, semaphores, message queues, spin locks, interrupts, and alarms.
- The address map (MEM2 with the program's data, MEM1, the foreground bucket, the runtime's own memory) and native heaps: expanded, frame and unit heaps, base heaps, the default heap's allocator variables, `__preinit_user`, the system allocator, the cache operations.
- Variables a program imports are given their values where it reads them, and one with none stops it before it starts. Native functions can be given guest addresses (`rt::native_address`).
- C test programs for the 750 (`tools/testprog`), built to RPX files by our own converter and committed; CI rebuilds them and checks they're the same. They test the scheduler, the synchronisation objects, the alarms and the heaps; `qilin_cprog_hang` the hang report.

### Changed
- Calls and tail calls to imported functions are known targets to the CFG pass (an RPX may put its imports where a call reaches them directly).
- The main thread's stack is the runtime's, no longer after the program's data (which the default heap now surrounds).

## [0.2.0] - 2026-11-21

The recompiler core and a runtime skeleton: a Wii U program goes from its RPX to a native executable and runs. Still nothing from the game itself: every check is on test programs.

### Added
- The control-flow pass, the lifter, the guest CPU header, the differential test against a reference interpreter and the floating-point check, from PunchOutWii-QilinRecomp v0.20.0, reading an image built from the RPX (`docs/recompiler-core.md`). The RPX's function symbols seed function discovery, and its relocations say which words of data can hold a pointer.
- `qilin cfg`, `coverage`, `suspects` and `lift`. Imported functions are lifted as thunks into the runtime's registry.
- The runtime (`runtime/`, `docs/runtime.md`): guest memory backed on request, dispatch, and a registry of native Cafe OS functions by library and name; an import with no native code stops the program, naming it and its caller.
- The game's executable (`windwaker/`), built with `-DQILIN_GAME=<your copy>`: loads the program at its linked addresses and starts it. First `coreinit` functions: `OSReport`, `OSVReport`, `OSPanic`, `OSFatal` and the clocks. A `printf` for guest format strings and arguments.
- End-to-end tests in CI: a test program written as an RPX, lifted, built and run as the game is.

### Changed
- `lwarx`/`stwcx.` are a host compare-and-swap (guest threads will run in parallel), and guest loads and stores are plain memory accesses (a Wii U game sees no hardware registers).

### Checked
- The RPX loader against a file made by an independent tool (wut's `elf2rpl`, from a C program compiled by Clang): every section inflates and matches its CRC-32, and the file information, imports, symbols and relocations read as expected. This confirms the loader's reading of the format, which v0.1.0 had only tested on its own synthetic file.

## [0.1.0] - 2026-11-21

The start of the project: the tools that read the game. Nothing runs yet.

### Added
- The project's requirements, scope and roadmap, the same as the other Qilin recomps' and applied to the Wii U (`docs/roadmap-and-design-targets.md`), with the naming rules (`docs/naming.md`) and the prior art (`docs/prior-art.md`).
- `.wua` reader (`recomp/src/wua.*`): the ZArchive container Cemu uses for a whole title, with its Zstandard blocks and file tree. Checked against an archive written by the format's reference tool: 46 files extracted byte for byte. Every table is validated when the archive is opened.
- RPX loader (`recomp/src/rpx.*`): the Wii U's ELF variant. Sections are inflated with our own zlib decoder (`recomp/src/inflate.*`, from RFC 1950 and 1951) and each is checked against its CRC-32; the file information, the imports by library, the exports, the symbols and the relocations are read. Tested on a synthetic executable (`docs/rpx-analysis.md`).
- The PowerPC decoder (`recomp/src/decoder.*`) and its check against GNU binutils (`tools/check/verify_decoder.py`), from PunchOutWii-QilinRecomp v0.20.0.
- The `qilin` tool: `info`, `imports`, `symbols`, `insns`, `disasm`, `profile`, `wua`, `extract`. It takes the game as a `.wua`, a dump's folder or the `.rpx`.
- `Analyse game.bat` (Windows): builds `qilin` and writes the first analysis of your copy to `analysis-out\`.
- CI on six configurations (Linux x64 with GCC 14 and Clang 19, Linux ARM64, macOS ARM64 and x64, Windows x64), warnings as errors, with the decoder sweep.
