# WindWakerHD--QilinRecomp

**Plays on Windows, macOS, Linux and iPad / iPhone (iOS).** The Mac download installs it on your iPad or iPhone.

A static recompilation of **The Legend of Zelda: The Wind Waker HD** (Nintendo, Wii U, 2013) into portable C++23 with a Vulkan 1.3 renderer, for 64-bit Windows, Linux and macOS on x86-64 or ARM64. Any GPU with a Vulkan 1.3 driver is in scope, down to the Raspberry Pi 4 (Mesa 24.3+). Macs run it through MoltenVK (macOS 10.15 or later).

> **No game data is included, and none ever will be.** You need your own copy of the game: the Europe/Australia release, as a `.wua` archive, a dump's folder or the `.rpx`. The tools read it from a path you give them.

## Features

The settings are in the game's own menu (F1 or Esc; on a controller, Back and Start together).

### Picture

- **Ultrawide** — the screen's own shape, 21:9 or 32:9, with the game drawing more at each side and the menus and HUD kept unstretched towards the middle.
- **Internal resolution** — 50% to 400% of the game's 1920×1080, or matched to the screen; shadows from 50% to 400% and the light buffers up to 200% besides.
- **FXAA and AMD FSR 1** — FXAA anti-aliasing, and FSR 1 upscaling to the window with adjustable sharpening.
- **Textures and effects** — anisotropic filtering up to 16×, a texture LOD bias, and the bloom's strength from none to half as much again.
- **Presets** — original, low-end and desktop, as starting points.
- **CRT look** — optional scanlines and phosphor stripes, besides sharp whole-multiple scaling, fit or fill.

### Performance

- **Smooth at any refresh rate** — frame interpolation makes a picture for each refresh of the display between the game's own 30 a second; full screen can pick a multiple of 60 Hz, and G-Sync and FreeSync are supported.
- **Low latency** — each frame is drawn as the game records it, so it reaches the screen about 12 ms sooner; a frame-time graph on F3.
- **Fewer hitches** — pipelines and shaders seen before are made ready while the game boots, so new scenes don't stutter.

### Play

- **Pro Controller or GamePad** — play as with the Pro Controller, or with the GamePad, its screen shown in a corner, in a window of its own, swapped in with Tab, or hidden.
- **Controllers, keyboard and mouse** — any controller SDL3 knows, every button rebindable, with rumble; motion aiming by the mouse.
- **Sound and language** — mono, stereo or surround, and English, French, German, Spanish or Italian.
- **A controller-friendly launcher** — picks your copy, builds and starts the game, and can be added to Steam.
- **Windows, Linux, macOS and the iPad** — on x86-64 and ARM64, built from the source or, on a Mac, by the download's app from your copy; and the iPad and iPhone, built and installed from the Mac (a paid Apple developer membership may be needed), played with a controller, aiming by turning the iPad or the controller.

## Status

Plays from the title through the prologue to Outset Island, with sound and saves, at the game's own 30 frames a second (shown at the display's refresh rate with frame interpolation).

| Part | State |
|---|---|
| Reading the game | ✅ `.wua`, dump folders and the RPX (`docs/rpx-analysis.md`) |
| Decoder, function discovery, lifter | ✅ 0 unknown words in the game's code; 0 differences from the reference interpreter (`docs/recompiler-core.md`) |
| Cafe OS | ✅ every system function the game imports, on three cores (`docs/runtime.md`) |
| Graphics (GX2 on Vulkan) | ✅ all 30,011 shaders translated at build time and validated (`docs/graphics.md`) |
| Sound (AX) | ✅ voices, filters, aux buses, the game's own mix |
| Input | ✅ Wii U Pro Controller (default) or GamePad, from controllers and the keyboard |
| Enhancements | ✅ internal resolution, widescreen up to 32:9, FXAA, FSR 1, anisotropic filtering, bloom |
| Frame rates above 30 | ✅ by frame interpolation (a picture each refresh, made from the game's own values between its 30 a second; about 5 ms more latency plus `interpolation_delay`'s share of a frame, 25% by default; `docs/graphics.md`); the game's logic itself stays at 30 |
| iPad and iPhone | 🔨 built by the Mac download ("Play on iPad"; a free Apple ID's build goes without the capability that asks for the Wii U's address space, and the game says at start-up whether the iPad gave it all the same; `docs/platforms.md`) |
| CI | ✅ six configurations on Linux, macOS and Windows, warnings as errors; the macOS download, and the iOS kit built for an iPad and run in an iPad Simulator |

## Playing

### From the source on Windows

With Visual Studio 2022 17.10 or newer ("Desktop development with C++") installed, double-click **`Play Wind Waker HD.bat`** to open the controller-compatible launcher. Choose your copy if needed, then use the D-pad or left stick and confirm to select Play. The menu can also rebuild the game and check for source updates. To start it from Steam, add the `Play The Wind Waker HD.exe` found in the build folder's `launcher` directory after the first launch. **`Update Wind Waker HD.bat`** gets the latest code, rebuilds and starts the game; **`Test Wind Waker HD.bat`** does the same and keeps the logs in a `logs` folder beside the project's folder. With Python installed they build with zig's Clang (installed with pip), whose build of the game runs about a third faster than Visual Studio's; `-Msvc` on `tools/build-windwakerhd.ps1` picks Visual Studio's.

### macOS: the download

The macOS download (`WindWakerHD--QilinRecomp-X.Y.Z-macos.dmg`, on the releases page, for Apple silicon and Intel Macs) is an app that builds the game on your Mac from your copy, with Apple's own compiler, and starts it: drag it onto Applications, open it, choose your `.wua` (or the `cking.rpx` in an extracted copy's `code` folder) and wait for the first build. Its `README.txt` has the details.

### iPad and iPhone

On a Mac with Xcode, the macOS download's app can also build the game for an iPad or iPhone and install it there (**Play on iPad**; it copies your `.wua` across), as the other QilinRecomp projects' do. The game is played there with a controller (Back and Start together open the settings; touch works the menu). The Wii U's 4 GB of address space is asked of iPadOS with a capability (Extended Virtual Addressing) that a free Apple ID may not be able to sign: with a free Apple ID the app is built again without it, and the game says when it starts whether the iPad gave it the address space all the same. `docs/platforms.md` has what is built and what CI checks in the iPad Simulator.

### Linux, and macOS from the source

Run `tools/build-windwakerhd.ps1` under PowerShell, or the CMake commands under [Building](#building) with `-DQILIN_GAME=<your copy>`.

### In the game

**F1 or Esc** (a controller: Back and Start together) pauses the game and opens the settings: **Controls** (Pro Controller or GamePad, bindings, rumble), **Display** (picture, refresh, the GamePad's screen, resolution, widescreen and other enhancements) and **Game** (language, TV sound). F3 shows frame times, F9 captures the next pictures for a bug report (with the log and the settings, in one `.tar` in `captures` in the data folder: send it with the report; the renderer's own dump of the next frame goes to `frames` beside it), F11 or Alt+Enter is full screen. Settings (`windwakerhd.ini`), saves and the log (`windwakerhd.log`, and `windwakerhd.old.log` the run before) are kept in `qilin/windwakerhd` in your per-user application data.

## Building

The whole project is C++23. You need CMake 3.25 or newer and one of:

| Compiler | Minimum | Notes |
|---|---|---|
| GCC | 14 | Debian 13 / Raspberry Pi OS (Trixie) and Ubuntu 24.04 (`g++-14`) have it |
| Clang | 19 | Older Clang can't use libstdc++'s `std::expected` |
| Apple Clang | Xcode 16 | |
| MSVC | Visual Studio 2022 17.10 | |

CMake fetches the dependencies at pinned versions; no Vulkan SDK is needed. On Linux, SDL3 needs the X11 and Wayland development packages listed in `.github/workflows/ci.yml`.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

`-DQILIN_GAME=<your copy>` also builds the game, `windwakerhd`; `-DQILIN_HOST=OFF` leaves out the window; `-DQILIN_EXACT_FP=ON` uses Broadway's exact floating point, for comparisons.

CI builds and tests Linux x64 (GCC 14, Clang 19), Linux ARM64, macOS ARM64 and x64 and Windows x64, with warnings as errors, and runs the decoder sweep.

## Using it

`<game>` is your copy: a `.wua`, a dump's folder (the one with `code/` and `content/`), or the `.rpx`.

```sh
build/qilin info     <game> [--json info.json]    # SHA-256, entry point, file information, sections, imports by library
build/qilin imports  <game>                       # every Cafe OS library and each name taken from it
build/qilin symbols  <game> [-o symbols.txt]      # the symbol table
build/qilin profile  <game>                       # instruction profile of the code
build/qilin insns    <game> [-o listing.txt]      # every word of the code, decoded
build/qilin cfg      <game> [--json cfg.json]     # function discovery and control flow, summary
build/qilin coverage <game> [--list]              # every word: code, padding, data, dead or unknown (exit 3 if any unknown)
build/qilin suspects <game>                       # functions with problems, for review
build/qilin lift     <game> -o generated [--files n]   # every function as C++; keep out of git
build/qilin shaders  <game> -o <file> [--cpp <file.cpp>]   # every shader translated, for the game's build (--cpp: built into it)
build/qilin disasm   words.bin [--base 0x02000000]     # a file of big-endian words, decoded
build/qilin wua      file.wua                     # what a .wua archive holds
build/qilin extract  file.wua -o folder [--only prefix]   # its files, or those under a prefix
build/qilin assets   <content folder> [--list] [--decode] [--spirv <folder>]   # the game's archives and shader programs
build/qilin latte    <program file>               # a Latte shader program from a frame dump, disassembled
```

On Windows, `Analyse game.bat` builds `qilin` and writes the analysis of your copy to `analysis-out\` (never committed); `Extract content.bat` also extracts the game's `content/` folder (about 1.8 GB).

### Checks

- **Decoder sweep** (`tools/check/verify_decoder.py --sweep`): the decoder agrees with GNU binutils across the encoding space.
- **Differential test** (`qilin_difftest`): lifted instructions give the same results as an independent interpreter.
- **Floating-point check** (`qilin_fp_check`): the runtime's floating point matches Broadway's rounding bit for bit.
- **Test programs** (`qilin_cprog_*`): C programs built for the Wii U (`tools/testprog`) run threads, files, GX2, sound and input against the runtime.

## Layout

| Path | What |
|---|---|
| `recomp/` | The `qilin` tool: readers, decoder, function discovery, lifter, Latte shader translation |
| `runtime/` | The guest machine: memory, loading, reports |
| `windwaker/` | The game's executable: Cafe OS, the renderer, sound, input, the settings menu; test programs |
| `host/` | Window, Vulkan, audio, data paths; the window's shaders |
| `tools/` | Build, analysis and test scripts, the decoder check, the test programs' sources; `player-kit/`: the macOS download, its launcher and the iOS kit |
| `cmake/` | CMake helpers |
| `docs/` | Roadmap, design targets and analysis notes |
| `*.bat` | The Windows double-click scripts |

## Versions and changes

Releases are tagged `vX.Y.Z` on GitHub, and every release is recorded in [`CHANGELOG.md`](CHANGELOG.md). The version lives in one place, `project(... VERSION ...)` in `CMakeLists.txt`, and `qilin --version` prints it. A minor bump (0.**x**) marks a milestone and a patch bump (0.x.**y**) a fix. 1.0.0 will be the first build that plays the whole game.

## Licence

This project's own code and documentation are under the [GNU General Public License, version 3](LICENSE) (GPL-3.0): you may use, share, change and sell it, but anything you distribute that is built from it must come with its full source under the same licence. Versions before 2026-11-21 were released under MIT, and those copies stay under MIT. The fetched libraries keep their own licences; the committed AMD FSR 1 shaders are under MIT ([`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md)).

The app icon is ["The Legend Of Zelda The Wind Waker Dock Icon"](https://www.deviantart.com/lexiloo826/art/The-Legend-Of-Zelda-The-Wind-Waker-Dock-Icon-1083701762) by **[LexiLoo826](https://www.deviantart.com/lexiloo826)**, used with the artist's permission and credit. It is not under the GPL ([`tools/player-kit/launcher/icon/CREDITS.md`](tools/player-kit/launcher/icon/CREDITS.md)).

The game itself is Nintendo's and is not covered by anything here: you need your own copy, and nothing built from it may be shared.

## Design targets

- **Efficiency and reliability come first.** Anything unknown stops loudly, by name.
- **Static recompilation, PowerPC (Espresso) → C++, compiled ahead of time.** No interpreter and no JIT. Hand-written C++ can override any lifted function.
- **Vulkan 1.3 only**, within what a Raspberry Pi 4's driver provides. Shaders are translated at build time.
- **Cafe OS is replaced natively at its API**; everything in the RPX is lifted. Online services answer as an offline console.
- **Ground truth is Cemu running the original game.** Its code is not copied.

See [`docs/`](docs/) for the roadmap and the analysis notes.
