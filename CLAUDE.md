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

- `recomp/src/`: `wua` (the `.wua` container), `rpx` (the executable: sections, CRCs, file information, imports, exports, symbols, relocation counts; `known_build` is empty until the first analysis records the hash), `inflate` (zlib, our own), `decoder` (table-driven, 222 ops, X-macro `QILIN_PPC_OPS`; PunchOutWii's file with a new header comment), `sha256`, `bytes.hpp` (big-endian reads), `rpx_json.cpp` (`qilin info`), `main.cpp` (the `qilin` CLI).
- CMake targets: `qilin_game` (wua, rpx, inflate, sha256: runtime code too, so no `std::format` in them), `qilin_core` (decoder, JSON: tools only), `qilin`, `qilin_tests`, `qilin_zstd`.
- `recomp/tests/tests.cpp`: unit tests (`ctest`); they build their own `.wua` and RPX, no game files.
- `tools/check/verify_decoder.py`: compares the decoder with binutils objdump (`--sweep` in CI, `--game <game>` on the real code).
- `tools/analyse-game.ps1` and `Analyse game.bat`: build `qilin` on Windows and write the first analysis to `analysis-out/`. Keep the script Windows PowerShell 5.1-compatible and ASCII-only.
- `docs/`: design and results. Keep them current. `roadmap-and-design-targets.md` is the roadmap and every design decision (open ones are marked **open**); `rpx-analysis.md` the executable; `prior-art.md` what may be taken from where; `naming.md` the names.

## Build and check

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DQILIN_WERROR=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
build/qilin info <game>      # <game>: the .wua, a dump's folder, or the .rpx
```

Before a milestone commit: tests pass, warnings are clean (`QILIN_WERROR`), and CI is green on all six configurations. Check CI after pushing (its results are readable without signing in: `https://api.github.com/repos/Qilin1066/WindWakerHD-QilinRecomp/actions/runs`).

## Known facts worth not rediscovering

- The owner's copy is a `.wua` of about 1.5 GB on the owner's PC, outside the repository (ask for its path, or read it from the claude.ai Project's `claude/status.md`; local paths are not written here). It never leaves that PC as a whole: a cloud session can stage files of up to 400 MB, so extract `code/` and `meta/` there (`qilin extract ... --only <title>/code`) and stage those.
- A cloud session reaches the PC only while the Claude desktop app is open there. In the session that made v0.1.0 (2026-11-21) the connection dropped before any command ran, so **nothing has been run on the real game yet**.
- The cloud workspace has GCC 13 and Clang 18, both below the minimums: build there with zig's Clang (`pip install ziglang`, then wrapper scripts running `python3 -m ziglang cc` / `c++` as `CMAKE_C_COMPILER` / `CMAKE_CXX_COMPILER`). It has no PowerPC objdump: the decoder sweep runs in CI.
- `.wua`: the reference reader combines a long name's two length bytes wrongly; the reference writer's encoding (low seven bits first) is the format, and ours follows it (tested with a 140-character name). A block whose stored size is exactly 64 KiB is stored raw.
- `.wua` blocks carry no checksum; the footer's SHA-256 covers the whole file. `qilin` does not verify it yet (`sha256.*` has no streaming interface).
- zlib streams have up to seven unused bits after the last block: flipping those changes nothing and is accepted.
- The RPX loader's reading of the format (the CRC section's own entry being zero, the file information's field offsets, imports named by a string at offset 8, `.dimport`/`.dexport` told by name) is from the public documentation of the format and **unconfirmed on a real file**. Each is a hard error if wrong, so the first run says which.
- Other static recompilations of this game exist (`docs/prior-art.md`). Their licences are unchecked: don't read their code until they are.
- Facts about the game (30 frames a second, 1080p, motion aiming, the GamePad's map and inventory, Tingle Bottles over Miiverse) are from public descriptions, not yet from the executable.

## Status (v0.1.0)

- The tools read a `.wua` and an RPX, and decode PowerPC. No CFG, no lifter, no runtime, no renderer, no settings menu.
- Checked: unit tests; the `.wua` reader against the reference ZArchive tool's output (46 files, byte for byte); the build with warnings as errors under Clang 22 (zig) on Linux, and compiled for macOS ARM64 and Windows x64 with the same compiler.
- CI was green on all six configurations for v0.1.0 (GCC 14, Clang 19, MSVC, Apple Clang; the decoder sweep against binutils).
- Unchecked: everything on the real game; the PowerShell script (written from PunchOutWii's `build-punchout.ps1`, never run).

## Next steps, in order

1. On the owner's PC: `Analyse game.bat` (or the same commands by hand). Fix whatever the RPX loader gets wrong on the real file. Record the build's SHA-256 in `known_build` and the results in `docs/rpx-analysis.md`: the compiler (the file information's tags), the SDK version, every imported library and function count, whether symbols survive.
2. The decoder cross-check over every word of the game's code (`verify_decoder.py --game`), and `qilin profile`: anything Espresso-only shows here.
3. CFG from the relocations (PunchOutWii's `cfg.cpp` is the model, but its jump-table and prologue idioms are CodeWarrior's: read this compiler's first), then coverage with every word accounted for.
4. Survey `content/`: the shader files and their count, the archive and model formats, the audio format. Decide the open items in the roadmap.
5. The lifter and the differential test (PunchOutWii's `lift.cpp`, BeatTheBeat's `tools/difftest`), adding `lwarx`/`stwcx.` as real atomics.
6. The runtime: follow the roadmap. The settings menu is PunchOutWii's `punchout/src/menu.cpp`, matched, plus the GamePad-screen choice.

## Conventions

- **Push without asking, as in the sister projects, but only what is 100% legal and above board to share with the world, checked before every push:** audit every unpushed commit (every path added, binaries, anything named like game data or game-derived output, copied third-party text or code, personal details such as the owner's local paths, name or e-mail). No game data or anything derived from it, no copied third-party text or code. If anything fails the audit, fix it first; never force-push published history.
- Work on `main`; push with `git push origin main`. Releases are `vX.Y.Z`; the version lives only in `project(... VERSION ...)`. Every release gets a `CHANGELOG.md` entry (Keep a Changelog); never rewrite past entries.
- Prose in docs and commit messages: plain, specific, British spelling.
- UI conventions are shared with the other Qilin recomps (`docs/naming.md`, `docs/roadmap-and-design-targets.md`): keep them in step when either side changes.
