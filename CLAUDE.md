# CLAUDE.md

Static recompilation of **The Legend of Zelda: The Wind Waker HD** (Wii U, Europe/Australia) to native code, played with the **Wii U GamePad only**. Same requirements and scope as the sister projects (Qilin1066/GBTGhoulies-QilinRecomp, ApbArcade-QilinRecomp, BeatTheBeat-QilinRecomp, PunchOutWii-QilinRecomp), down to the same settings menu. This repository is Qilin1066/WindWakerHD-QilinRecomp. The claude.ai Project "WindWakerHD Recomp" holds a short status note (`claude/status.md`); this file and `docs/` are the full record.

## Requirements (non-negotiable)

- **Efficiency first, then accuracy, and fail loudly.** Never paper over an unknown: stop with a clear error (an error message and exit code in the tools, `rt::Stop` in the runtime, CMake `FATAL_ERROR`).
- **C++23** everywhere: recompiler, runtime and generated code.
- **Vulkan 1.3 only** for graphics. No OpenGL, D3D or Metal backends (macOS goes through MoltenVK).
- **Static recompilation only.** No interpreter, JIT or emulator at runtime, not even as a fallback. This covers the game's shaders too: they are translated at build time.
- Targets: 64-bit **Windows, Linux, macOS** on **x86-64 and ARM64**. The low-end reference is ARM boards like the **Raspberry Pi 4** (whether it can hold this game's frame rate is open: measure, don't promise). No iPadOS, no 32-bit.
- Compiler minimums: GCC 14, Clang 19, Apple Clang (Xcode 16), MSVC 2022 17.10.
- **GamePad only**: no Pro Controller, no Wii Remotes.
- No GPL code, and nothing copied from an emulator (decaf-emu is GPL; Cemu is the behaviour reference, run, not read, unless a decision is recorded in `docs/prior-art.md`). Third-party libraries are fetched by CMake at configure time, pinned, never committed: today only Zstandard's decoder (BSD); later SDL3, the Vulkan headers, volk and Dear ImGui as in the other recomps. Keep dependencies to the fewest possible (the owner's standing preference): zlib's format is decoded by our own `inflate.cpp` for that reason.
- Never commit game data or anything derived from it: the `.wua`, the `.rpx`, `analysis-out/`, listings, import and symbol lists, lifted code. These are gitignored.

## Layout

- `recomp/src/`: the tools and what they share with the runtime.
  - `wua` (the `.wua` container), `rpx` (the executable: sections, CRCs, file information, imports, exports, symbols, relocations; `known_build` is empty until the first analysis records the hash), `title` (finds the executable in a `.wua`, a dump's folder or as a file), `inflate` (zlib, our own), `sha256`, `bytes.hpp`. These are CMake's `qilin_game`: **runtime code too, so no `std::format` in them**.
  - `image` (what the passes read: loaded sections, function symbols, relocated pointer sites, imports, the branch-relocation check), `decoder` (table-driven, 222 ops, X-macro `QILIN_PPC_OPS`), `cfg`, `lift`, `idle`, `rpx_json.cpp`, `main.cpp` (the `qilin` CLI). `qilin_core`: tools only.
  - `decoder`, `cfg`, `lift`, `idle` are PunchOutWii's files (v0.20.0) with small changes (`docs/recompiler-core.md` lists them). Their comments still speak of Broadway, CodeWarrior and the Wii in places: correct them as the code is reworked for the game, not before.
- `runtime/`: `qilin_rt`, the guest machine: `cpu.hpp` (what lifted code compiles against), `memory`, `system` (map, dispatch, the import registry, fatal), `report` (the crash handler).
- `windwaker/src/`: the game's executable: `main`, `boot` (loads the program, makes the heaps, starts it), `coreinit.cpp` (debug output, clocks, and `provide_cafe()`), `kernel` (the scheduler and the thread functions), `sync.cpp`, `alarm.cpp`, `memory` (the address map and the heaps), `guest_format` (printf over guest arguments), `cafe.hpp`. Native functions are registered by library and name in a table at the end of each file. New libraries get their own file and a line in `provide_cafe()`.
- `recomp/tests/`: `tests.cpp` (unit tests), `rpx_builder.hpp` (builds RPX files in memory), `difftest/` (the lifter against a reference interpreter), `fp/` (the FP helpers against exact arithmetic).
- `windwaker/tests/`: `make_test_rpx.cpp` (a hand-assembled Wii U program as an RPX: CMake lifts, builds and runs it as `qilin_program_hello` and `qilin_program_missing`), `format_test.cpp`, and `programs/*.rpx`: the C test programs, committed (the one exception to `.gitignore`'s `*.rpx`).
- `tools/testprog/`: the C test programs' sources (`threads.c`, `heaps.c`, `preinit.c`, `hang.c`, with `support.c` and `cafe.h`, our own declarations), the linker script, and `build.py`, which compiles them with zig's Clang, links with lld and converts the ELF to an RPX itself. After changing a source, run `python3 tools/testprog/build.py` and commit the `.rpx` files; CI's `--check` fails otherwise.
- `tools/check/verify_decoder.py`: compares the decoder with binutils objdump (`--sweep` in CI, `--game <game>` on the real code).
- `tools/analyse-game.ps1` and `Analyse game.bat`: build `qilin` on Windows and write the first analysis to `analysis-out/`. Keep the script Windows PowerShell 5.1-compatible and ASCII-only.
- `docs/`: design and results. Keep them current. `roadmap-and-design-targets.md` is the roadmap and every design decision (open ones are marked **open**); `rpx-analysis.md` the executable; `recompiler-core.md` and `runtime.md` those parts; `prior-art.md` what may be taken from where; `naming.md` the names.

## Build and check

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DQILIN_WERROR=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure      # the difftest takes about a minute
build/qilin info <game>      # <game>: the .wua, a dump's folder, or the .rpx
build/qilin cfg <game> && build/qilin coverage <game> --list
cmake -S . -B build-game -DQILIN_GAME=<game> && cmake --build build-game --target windwakerhd --parallel
build-game/windwakerhd <game>     # QILIN_LIST_UNPROVIDED=1 lists the imports with no native code; QILIN_TRACE=1 logs native calls
```

Before a milestone commit: tests pass, warnings are clean (`QILIN_WERROR`), and CI is green on all six configurations. Check CI after pushing (its results are readable without signing in: `https://api.github.com/repos/Qilin1066/WindWakerHD-QilinRecomp/actions/runs`).

## Known facts worth not rediscovering

- The owner's copy is a `.wua` of about 1.5 GB on the owner's PC, outside the repository (ask for its path, or read it from the claude.ai Project's `claude/status.md`; local paths are not written here). It never leaves that PC as a whole: a cloud session can stage files of up to 400 MB, so extract `code/` and `meta/` there (`qilin extract ... --only <title>/code`) and stage those.
- A cloud session reaches the PC only while the Claude desktop app is open there. In the session that made v0.1.0 and v0.2.0 (2026-11-21) the connection dropped before any command ran, so **nothing has been run on the real game yet**.
- The cloud workspace has GCC 13 and Clang 18, both below the minimums: build there with zig's Clang (`pip install ziglang`, then wrapper scripts running `python3 -m ziglang cc` / `c++` as `CMAKE_C_COMPILER` / `CMAKE_CXX_COMPILER`). It has no PowerPC objdump: the decoder sweep runs in CI.
- `.wua`: the reference reader combines a long name's two length bytes wrongly; the reference writer's encoding (low seven bits first) is the format, and ours follows it (tested with a 140-character name). A block whose stored size is exactly 64 KiB is stored raw.
- `.wua` blocks carry no checksum; the footer's SHA-256 covers the whole file. `qilin` does not verify it yet (`sha256.*` has no streaming interface).
- zlib streams have up to seven unused bits after the last block: flipping those changes nothing and is accepted.
- The RPX loader's reading of the format (the CRC section's own entry being zero, the file information's field offsets, an import section's header and eight-byte slots, `.dimport` told by name) is confirmed on a wut-made RPX (v0.2.0). The game's RPX comes from another linker: each assumption is a hard error if wrong there, so the first run says which.
- In a wut-made RPX the import sections sit at `0xC0000010` and up, a `bl` to an import carries a REL24 relocation naming the import while the instruction itself goes to a trampoline in `.text` (`lis`/`addi`/`mtctr`/`bctr`); `Image` counts those as `branches_through_code`. The CRC and file-information sections there have no names.
- `qilin lift --files n` writes exactly n `lifted_NNN.cpp` (empty ones if need be), so CMake's list of outputs is fixed.
- `ctest`'s `qilin_program_*` and `qilin_cprog_*` tests pass by their output (`PASS_REGULAR_EXPRESSION`), not their exit code: a fatal stop exits 70.
- Clang's own atomics for PowerPC emit `lwsync` and branch hints in bits the 750 reserves; our decoder rejects both (as the 750 defines them). The test programs write `lwarx`/`stwcx.` loops in inline assembly with plain `sync` and `bne`. The game's compiler (Green Hills) is not expected to emit either; if the game shows them, decide then.
- zig 0.17.1 passes `-mabi=ieeelongdouble` for PowerPC and Clang warns it unused; `build.py` silences that warning. zig's Clang rejects `-G0`; it puts nothing in small data without it.
- The scheduler: `kernel::wait` gives the core up and `wake_one` makes the woken thread ready itself (the waker does it, under the lock), so a better thread woken on the caller's core is switched to at the caller's very next switch point. The lock is never held while guest code runs: anything that calls guest code (deallocators, alarm callbacks, the heap visitor) drops it first.
- Other static recompilations of this game exist (`docs/prior-art.md`). Their licences are unchecked: don't read their code until they are.
- Facts about the game (30 frames a second, 1080p, motion aiming, the GamePad's map and inventory, Tingle Bottles over Miiverse) are from public descriptions, not yet from the executable.

## Status (v0.3.0)

- The tools read a `.wua` and an RPX; the control-flow pass, the lifter and the differential test are in; programs go from RPX to native executables and run. `coreinit` has debug output, clocks, threads on three cores (the scheduler's rules: `docs/runtime.md`), the synchronisation objects, alarms, the memory map and the heaps (about 150 functions). No files, dynamic loading, graphics, sound, input, window or settings menu.
- Checked: unit tests; the difftest (0 differences) and FP check; the `.wua` reader against the reference ZArchive tool's output; the RPX loader, CFG pass and lifter on a wut-made RPX; the C test programs (threads 200 runs, and 100 pinned to one host CPU, with no failure).
- Unchecked: **everything on the real game**; the PowerShell script (never run).
- To repeat the wut check in a cloud session (nothing of it is committed; wut-tools is GPL, so it is run, not read): clone `devkitPro/wut` and `devkitPro/wut-tools` (with submodules), build `elf2rpl` and `rplimportgen` with g++ (`-DFMT_HEADER_ONLY`, `-lz`); `rplimportgen cafe/coreinit.def`; compile with `zig cc -target powerpc-freestanding-eabi -mcpu=750`; lld refuses Nintendo's section types, so assemble the stubs with `@progbits` in place of `@0x80000002`, link with `zig ld.lld -T wut/share/wut.ld --gc-sections --emit-relocs`, set the import sections' type back in the ELF (a ten-line script), then `elf2rpl`. wut's headers (zlib licence) are where the structure sizes and field offsets in `kernel.hpp`, `sync.cpp`, `alarm.cpp` and `memory.cpp` were checked.

## Next steps, in order

1. On the owner's PC: `Analyse game.bat` (or the same commands by hand). Fix whatever the RPX loader gets wrong on the real file. Record the build's SHA-256 in `known_build` and the results in `docs/rpx-analysis.md`: the compiler (the file information's tags), the SDK version, every imported library and function count, whether symbols survive.
2. `qilin cfg` on the game. Expect work: how calls to imports are encoded (`branch_mismatches`: if the game's `bl`s to Cafe OS rely on their relocations, the passes must take targets from relocations: `Image::branch_mismatches` has the list); this compiler's jump tables and prologues; then `qilin coverage` to 0 unknown words.
3. The decoder cross-check over every word of the game's code (`verify_decoder.py --game`), and `qilin profile`: anything Espresso-only shows here.
4. `cmake -DQILIN_GAME=...`, run, and provide what each stop names. Expected first: `OSDynLoad_Acquire`/`FindExport` (games load some libraries themselves), the Green Hills runtime's thread-local storage (`__tls_get_addr` or `__OSGetTLS`-style calls; `OSThread` has TLS fields at 0x664), `FSInit` and the file system over `content/`, `OSGetDefaultThread` (not provided: it needs the other cores' default threads).
5. Survey `content/`: the shader files and their count, the archive and model formats, the audio format. Decide the open items in the roadmap.
6. The window, Vulkan and the settings menu: PunchOutWii's `host/` and `punchout/src/menu.cpp`, matched, plus the GamePad-screen choice.

## Conventions

- **Push without asking, as in the sister projects, but only what is 100% legal and above board to share with the world, checked before every push:** audit every unpushed commit (every path added, binaries, anything named like game data or game-derived output, copied third-party text or code, personal details such as the owner's local paths, name or e-mail). No game data or anything derived from it, no copied third-party text or code. If anything fails the audit, fix it first; never force-push published history.
- Work on `main`; push with `git push origin main`. Releases are `vX.Y.Z`; the version lives only in `project(... VERSION ...)`. Every release gets a `CHANGELOG.md` entry (Keep a Changelog); never rewrite past entries.
- Prose in docs and commit messages: plain, specific, British spelling.
- UI conventions are shared with the other Qilin recomps (`docs/naming.md`, `docs/roadmap-and-design-targets.md`): keep them in step when either side changes.
