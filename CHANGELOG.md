# Changelog

All notable changes to this project are recorded here. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project uses [Semantic Versioning](https://semver.org/). While the recompiler is being built, a minor bump (0.**x**) marks a milestone and a patch bump (0.x.**y**) a fix. 1.0.0 will be the first build that plays the game. Past entries are never rewritten.

## [0.1.0] - 2026-11-21

The start of the project: the tools that read the game. Nothing runs yet.

### Added
- The project's requirements, scope and roadmap, the same as the other Qilin recomps' and applied to the Wii U (`docs/roadmap-and-design-targets.md`), with the naming rules (`docs/naming.md`) and the prior art (`docs/prior-art.md`).
- `.wua` reader (`recomp/src/wua.*`): the ZArchive container Cemu uses for a whole title, with its Zstandard blocks and file tree. Checked against an archive written by the format's reference tool: 46 files extracted byte for byte. Every table is validated when the archive is opened.
- RPX loader (`recomp/src/rpx.*`): the Wii U's ELF variant. Sections are inflated with our own zlib decoder (`recomp/src/inflate.*`, from RFC 1950 and 1951) and each is checked against its CRC-32; the file information, the imports by library, the exports, the symbols and the relocations are read. Tested on a synthetic executable; not yet run on the real game (`docs/rpx-analysis.md`).
- The PowerPC decoder (`recomp/src/decoder.*`) and its check against GNU binutils (`tools/check/verify_decoder.py`), from PunchOutWii-QilinRecomp v0.20.0.
- The `qilin` tool: `info`, `imports`, `symbols`, `insns`, `disasm`, `profile`, `wua`, `extract`. It takes the game as a `.wua`, a dump's folder or the `.rpx`.
- `Analyse game.bat` (Windows): builds `qilin` and writes the first analysis of your copy to `analysis-out\`.
- CI on six configurations (Linux x64 with GCC 14 and Clang 19, Linux ARM64, macOS ARM64 and x64, Windows x64), warnings as errors, with the decoder sweep.
