# WindWakerHD-QilinRecomp

A static recompilation of **The Legend of Zelda: The Wind Waker HD** (Nintendo, Wii U, 2013) into portable C++23 with a Vulkan 1.3 renderer, aimed at 64-bit Windows, Linux and macOS, on x86-64 or ARM64, played as on the console **with the Wii U GamePad alone**. Efficiency is the first priority, then accuracy, and anything unknown stops loudly instead of being papered over. The requirements and scope are the same as the other Qilin recomps' ([GBTGhoulies](https://github.com/Qilin1066/GBTGhoulies-QilinRecomp), [ApbArcade](https://github.com/Qilin1066/ApbArcade-QilinRecomp), [BeatTheBeat](https://github.com/Qilin1066/BeatTheBeat-QilinRecomp), [PunchOutWii](https://github.com/Qilin1066/PunchOutWii-QilinRecomp)), down to the same settings menu; [`docs/roadmap-and-design-targets.md`](docs/roadmap-and-design-targets.md) says how each applies to the Wii U.

> **No game data is included, and none ever will be.** You need your own copy of the game: the Europe/Australia release. The tools read it from a path you give them (a `.wua` archive, a dump's folder or the `.rpx`). `.gitignore` keeps game files, and anything generated from them, out of the repo.

## Status

**The game does not run yet, and none of this has met the game's own files.** v0.3.0 has the tools that read the game, the recompiler core, and the runtime's first part of Cafe OS (threads on three cores, synchronisation, alarms, heaps), all checked on test programs: C programs compiled for the Wii U's CPU go from their RPX to native executables and run. There is no file system, graphics, sound, input or settings menu yet.

| Piece | State |
|---|---|
| `.wua` reader (ZArchive: Zstandard blocks, the file tree) | ✅ extracts, byte for byte, an archive written by the format's reference tool |
| RPX loader (sections inflated with our own zlib decoder, every CRC-32 checked; file information, imports by library, exports, symbols, relocations) | ✅ on a file made by an independent tool (wut's `elf2rpl`); 🔨 **not yet run on the real game** |
| PowerPC decoder (the 750 family's 222 instructions with the paired singles; reserved bits and invalid forms rejected) | ✅ from PunchOutWii-QilinRecomp; checked against GNU binutils over a sweep of the encoding space in CI |
| Function discovery and CFG, seeded by the RPX's symbols and relocations | ✅ on test programs; 🔨 this compiler's idioms still to be learnt from the game (`docs/recompiler-core.md`) |
| Lifter → C++, differential test against a reference interpreter | ✅ 0 differences; `lwarx`/`stwcx.` atomic for the Wii U's three cores |
| Runtime skeleton: the program loaded at its linked addresses, imports bound to native functions by name, anything missing named when called | ✅ a test program runs and prints through `OSReport` in CI on six configurations (`docs/runtime.md`) |
| `coreinit`: threads on three cores with Cafe OS's priority rules, mutexes, conditions, events, semaphores, message queues, alarms; the memory map and the heaps; a report instead of a hang | ✅ on C test programs compiled for the 750, in CI |
| CI: Linux x64 (GCC 14, Clang 19), Linux ARM64, macOS ARM64 and x64, Windows x64, warnings as errors | ✅ |
| First analysis of the game: its hash, compiler, the Cafe OS libraries and functions it imports, its symbols | next |
| The rest of Cafe OS (files, dynamic loading, GX2 on Vulkan, sound, the GamePad), the settings menu | roadmap steps 3 to 5 |
| Resolution, widescreen, high refresh rate | roadmap steps 6 to 8 |

## Versions and changes

Releases are tagged `vX.Y.Z` on GitHub, and every release is recorded in [`CHANGELOG.md`](CHANGELOG.md). Past entries are kept, never rewritten. The version lives in one place, `project(... VERSION ...)` in `CMakeLists.txt`, and `qilin --version` prints it. While the recompiler is being built, a minor bump (0.**x**) marks a milestone and a patch bump (0.x.**y**) a fix. 1.0.0 will be the first build that plays the game.

## Building

The whole project is **C++23**. You need CMake ≥ 3.25 and one of:

| Compiler | Minimum | Notes |
|---|---|---|
| GCC | 14 | Debian 13 / Raspberry Pi OS (Trixie) and Ubuntu 24.04 (`g++-14`) have it |
| Clang | 19 | Older Clang can't use libstdc++'s `std::expected` |
| Apple Clang | Xcode 16 | |
| MSVC | Visual Studio 2022 17.10 | |

CMake stops with a clear message if the compiler is older, or if the target is 32-bit. It fetches Zstandard's decoder at a pinned version and builds it in (a `.wua`'s blocks); nothing else is needed yet. Add `-DQILIN_GAME=<your copy>` to build `windwakerhd` from your own copy as well; today that executable starts the game's code and stops at the first Cafe OS function that isn't written, naming it.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

## Using it

`<game>` is your copy however you hold it: a `.wua`, a dump's folder (the one with `code/` and `content/`), or the `.rpx`.

```sh
build/qilin info    <game> [--json info.json]   # SHA-256, entry point, file information, sections, imports by library
build/qilin imports <game>                      # every Cafe OS library and each name taken from it
build/qilin symbols <game> [-o symbols.txt]     # the symbol table
build/qilin profile <game>                      # instruction profile of the code
build/qilin insns   <game> [-o listing.txt]     # every word of the code, decoded
build/qilin cfg     <game> [--json cfg.json]    # function discovery + control flow, summary
build/qilin coverage <game> [--list]            # every word: code, padding, dead or unknown (exit 3 if any unknown)
build/qilin lift    <game> -o generated         # every function as C++ (or a stub saying why not); keep out of git
build/qilin disasm  words.bin [--base 0x02000000]   # a file of big-endian words, decoded
build/qilin wua     file.wua                    # what a .wua archive holds
build/qilin extract file.wua -o folder [--only prefix]   # its files, or those under a prefix
```

**On Windows, double-click `Analyse game.bat`** (Visual Studio 2022 17.10 or newer with "Desktop development with C++"): it builds `qilin`, asks for your copy with a file picker, and writes all of the above to `analysis-out\`. That folder is derived from the game and is never committed.

[`docs/rpx-analysis.md`](docs/rpx-analysis.md) describes the executable's format and what is read from it.

## The plan for playing

As the other Qilin recomps: `Play Wind Waker HD.bat` and `Update Wind Waker HD.bat` on Windows, one script on Linux, the Raspberry Pi and macOS, each building the game from your own copy; a GamePad's buttons and sticks on any controller or the keyboard, bindable in the menu; the same settings menu (F1 or Esc; Controls, Display and Game pages; F3 frame times; presets), with one addition this console needs: how the GamePad's own screen is shown. None of it exists yet; the roadmap has the order.

## Licence

MIT (`LICENSE`), for this project's own code. The game is Nintendo's and is not part of it.
