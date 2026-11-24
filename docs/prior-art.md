# Prior art

What exists that bears on this port, and what we may take from each. The rule is the other Qilin recomps': **no GPL code, and nothing copied from an emulator**; permissively licensed data and public documentation are fine, cited where used. This page is a starting list (v0.1.0): each entry says how far it has been checked.

## 1. The sister projects

| Project | What carries over |
|---|---|
| [PunchOutWii--QilinRecomp](https://github.com/Qilin1066/PunchOutWii--QilinRecomp) | The newest of the family and the model for this one: the PowerPC decoder (brought over as it is, v0.1.0), the shape of the CFG pass and the lifter, the host layer (SDL3 window, input and audio, Vulkan through volk), the Dear ImGui settings menu, the Windows launchers and the player kit |
| [RhythmHeavenFever--QilinRecomp](https://github.com/Qilin1066/RhythmHeavenFever--QilinRecomp) | The differential test of lifted code, the render thread, the frame pacing and low-latency sound work, the lockstep bot for scripted play |
| [GBTGhoulies--QilinRecomp](https://github.com/Qilin1066/GBTGhoulies--QilinRecomp) | The requirements and scope all of them share; resolution scaling, widescreen and unlocked frame rate on a game that wasn't written for them; FSR 1 and SMAA |
| [ApbArcade--QilinRecomp](https://github.com/Qilin1066/ApbArcade--QilinRecomp) | Saved-data protection, input replay, checks against an independent reference |

The Wii recomps' *runtimes* do not carry over: the Wii's SDK is linked into the game and drives hardware registers, while a Wii U game calls Cafe OS through an import table (`roadmap-and-design-targets.md`).

## 2. The game

- **zeldaret/tww**: a decompilation of the GameCube game, CC0. The Wind Waker HD is a remaster built on that code, so its names for the game's functions and classes are the most likely source of names here, wherever a function survived the move from CodeWarrior on Gekko to the Wii U's compiler. Whether the RPX carries symbols of its own is the first thing `qilin symbols` answers. *Not yet examined against the RPX.*
- **Other native ports of The Wind Waker HD exist**, made by static recompilation (found by a web search on 2026-11-21: `asadsi/wwhd-recomp-mods`, a Switch port called SwitchWakerHD, and `elliotttate`'s Wind-Waker-Recomp, which those credit). *Their licences and methods have not been checked.* Until they are, nothing is read from their code. This project stands on its own requirements either way: C++23, Vulkan 1.3 only, no emulator underneath, every result checked against an independent reference.
- **`ZeldaWWHDRecomp/ZeldaWWHDRecomp`** (the owner pointed to it, 2026-11-24; its README, LICENSE and release notes read, none of its code): a static recompilation of the Wii U game to C, Cafe OS reimplemented, GX2 on Vulkan and Metal; MPL-2.0 (which may be combined with this project's GPL-3.0; reading or taking from its code stays the owner's decision, and isn't made). Its frame rates above 30 (40, 60, 120, 240) are interpolation: the logic stays at 30 steps a second and the frames between are made from the picture (v0.5.0: the game "now plays exactly as at 30 fps", "with only the picture made smoother"; an experimental mode generates every other frame on the GPU), and its README says of running the logic faster, "True 60 is retired". The owner's decision stands (2026-11-24, as on 2026-11-23): no interpolated frames here; the logic runs on every frame (`docs/frame-loop.md`).
- A static recompilation of another Wii U game, Tekken Tag Tournament 2 (`Petexy/Tekken-Tag-2-Recompiled`), shows the approach works on Cafe OS: lifted PowerPC code over reimplemented system libraries. *Licence not checked.*

## 3. The Wii U

- **Cemu** (MPL-2.0) and **decaf-emu** (GPL-3.0) are the Wii U emulators. Cemu running the original game is our **reference for behaviour, picture and sound**, as Dolphin is for the Wii recomps. Neither's code is copied. decaf's is GPL and off limits; Cemu's is not consulted for the runtime without a decision recorded here first.
- **ZArchive** (Exzap, MIT No Attribution): the `.wua` format's reference implementation. Our reader (`recomp/src/wua.*`) is written from the format as that source lays it out, and is checked against archives the reference tool writes.
- **wut** (devkitPro, zlib licence): the homebrew toolchain's headers document Cafe OS's functions and structures by name. A candidate source for the signatures of the functions the game imports. *Not yet used.*
- **The RPX format**: an ELF with Nintendo's changes (`rpx-analysis.md`). The loader is written from the ELF specification and the publicly documented RPL extensions; the owner's RPX is what confirms it.
- **GX2 and the GPU**: the Wii U's GPU ("Latte", "GPU7") is of AMD's R700 family, and games ship its shaders as compiled binaries. AMD published the R600/R700 3D register reference and instruction-set documents; those, not an emulator's decompiler, are the source for translating shaders. *To be gathered in the analysis.*
- **Zstandard** (BSD) is the one library the tools build in (`.wua` blocks). zlib's format is decoded by our own code, written from RFC 1950 and 1951.

## 4. Cemu's graphic packs for this game

- **cemu-project/cemu_graphic_packs** (CC0-1.0; a separate repository of data and short shader patches, not the emulator). **Decision (2026-11-22, at the owner's request** for the improvements players know from Cemu: less bloom, sharper shadows, higher resolution): the packs for The Wind Waker HD may be *read* for what they say about this game, and credited where a finding comes from them; no shader or patch is copied. What was taken, as facts: which render targets are the shadow maps (1024x1024, format 0x005, depth) and the light and ambient-occlusion buffers (the 1024x544, 960x540/544 and 512x512 targets in their formats), which the Resolution and Shadows packs scale; that the game's textures take a LOD bias per BC format (the LODBias pack); that the aspect ratio is three floats of 16/9 (checked in our copy: 0x1004AAF0, 0x101417E0, 0x101658A8; not yet used). The bloom's composite was found in our own frame dump, not from a pack. There is **no pack for draw distance**: that would be our own work on the game's code.
