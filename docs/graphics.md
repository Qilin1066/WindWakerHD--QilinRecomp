# Graphics

How the game's drawing reaches the screen: GX2, the Wii U's graphics library, provided at its API and carried out on Vulkan 1.3, with the game's shaders translated when the port is built. This is the plan, and where it stands.

## What the game uses

The game imports 108 of GX2's functions (`docs/rpx-analysis.md`): initialisation and the two scan buffers (television and GamePad), surfaces and their sizes (`GX2CalcSurfaceSizeAndAlignment`), colour and depth buffers (with HiZ and AA resolves), textures and samplers, the fetch, vertex, geometry and pixel shaders and their uniform blocks, every piece of fixed-function state (blend, depth and stencil, polygon, alpha test, scissor, viewport), display lists (`GX2BeginDisplayListEx`, `GX2CallDisplayList`), context states, draws (`GX2DrawEx`, `GX2DrawIndexedEx`), clears, surface copies, and the swap. It imports nothing from GX2's "GX2R" resource layer.

## The plan

**At the API, not the hardware.** gx2.rpl is a system library: the game calls it, and never writes the GPU's registers or command packets itself (nothing in its imports or code suggests it does; checked again when the renderer runs). So each GX2 call becomes the renderer's own command, recorded and carried out on Vulkan; there is no emulation of Latte's command processor.

**Display lists** are recorded, not encoded: between `GX2BeginDisplayListEx` and `GX2EndDisplayList` the calls go into a list kept by the runtime, keyed by the buffer the game gave (each core has its own open list, as on the console: the game records on two cores at once), and `GX2CallDisplayList` on that buffer replays it. Calling a buffer nothing was recorded into stops the program (a game that writes or copies command packets by hand would need more; found then, not guessed). Context states (`GX2SetupContextStateEx`, `GX2SetContextState`) are snapshots of the recorded state.

**Shaders** are Latte (R600-family) microcode, carried in the game's files and handed to GX2 in its shader structures. The build reads every shader in `content/` (the `.gsh` files and those inside the game's archives), translates each to SPIR-V, and compiles the set into the executable, keyed by the microcode's hash; at run time a shader is looked up, never translated, and one that wasn't found at build time stops the program, naming its hash. This is the "translated at build time" requirement: no shader compiler runs in the player's copy.

**Surfaces and textures** live in guest memory, in Latte's tiled layouts. Render targets the game creates are the renderer's own images (their memory in guest RAM is a stand-in); textures loaded from the game's files are detiled once, on upload, from the tile modes GX2's surface structure names. `GX2CalcSurfaceSizeAndAlignment` must give the sizes, alignments and pitches the console does, since the game allocates by them and its files are laid out by them: its tile-mode arithmetic is written from the public descriptions of R600 tiling, and tested against the sizes recorded in the game's own texture files.

**Two pictures.** The television's (1080p) and the GamePad's (854×480) scan buffers are the renderer's images; `GX2CopyColorBufferToScanBuffer` copies into them and `GX2SwapScanBuffers` hands both to the window (`Display::present_images`), which shows the GamePad's as the settings choose.

**Pacing.** The swap waits for the display's refresh at 60 Hz times the swap interval (two for this 30 frames a second game), as the console's display does. Higher frame rates are an enhancement for later, if the game's logic allows it.

## Where it stands

- `windwaker/src/gx2.cpp`: initialisation (`GX2Init`'s attributes), the scan buffers' sizes and settings, the swap and its pacing, the swap status, and the GPU's clock (`GX2SampleTopGPUCycle` and the like, in the CPU's ticks). Every drawing call is recorded (display lists replayed into the frame, context states as commands), counted, and logged once a second. Of the recorded commands, the clears and the copies to the scan buffers are carried out at each swap, and the window shows the result: each picture in the colour it was cleared to (`qilin_cprog_gx2` checks the colours through a display list and two swaps). Fetch shaders are the console's size (the game allocates thousands from a fixed heap), their attribute streams kept by the runtime; samplers are in the GPU's register encoding; surface sizes follow Latte's tiling as described publicly (micro and macro tiles, 1D for levels smaller than a macro tile, power-of-two mips), not yet checked against the game's files.
- The game runs to its first frames (2026-11-21): the first has about 1,200 commands, 38 of them draws, with 50 surface copies, 14 context states and 38 shader pairs. It then runs its logo and title loop (about 5,300 commands a frame) without stopping.
- Next: the shaders' translation (the decoder is in: SPIR-V out next), then drawing on Vulkan 1.3, the colour buffers becoming the renderer's images; the exact surface sizes, against the game's own texture headers.

## The game's files

`qilin assets <content folder> [--list] [--check <folder>]` opens what the build will need to read (Yaz0 and SARC as deep as they go, GX2's `Gfx2` files alone or inside others, the engine's `BAHS` shader archives) and counts the rest by their first four bytes; `recomp/src/assets.cpp` holds the readers. Over the whole of `content/` (1,009 files, 1.8 GB; 12 s):

- **Shaders**: 2,794 `BAHS` archives (`.sharcfb`: one or more a model, inside the `.szs` archives, plus the engine's own `agl_*`) and 4 `Gfx2` files (2 alone, 2 inside `Misc.bfres`): 49,503 vertex and 49,503 pixel programs, of which **11,765 vertex and 18,246 pixel are distinct**; no geometry shaders. These are what the build translates.
- **Models**: 1,158 `FRES` (NintendoWare's model and texture format, whose textures are GX2 surfaces), so the texture survey reads them.
- **Layouts and fonts**: `FLYT`/`FLAN` (2D layouts and their animations), `FFNT` (fonts), `MsgS` (text).

**The `BAHS` layout**, worked out from the game's files (every archive parses this way, each record chain filling its section exactly) and from the programs the game hands GX2 (all found in them byte for byte): little-endian; "BAHS", a version (9), the file's size, 1, 0, the name's length and the name; then the programs' section: its size (from its own start), a count, and that many records back to back. A record is its size, its kind (0 vertex, 1 pixel), flags, the size of what follows, then GX2's shader structure as the console lays it out but little-endian, its pointers offsets from the structure's start, with the microcode where its program pointer says. The variations' names and macros follow the programs (not read yet: the translation is by program, so they aren't needed).

**Decoding**: `recomp/src/latte.cpp` decodes Latte's microcode (control flow, ALU groups and their literals, texture and vertex fetches), written from the encodings in AMD's published *R700-Family Instruction Set Architecture* (chapter 10). `qilin assets <content> --decode` decodes every distinct program and counts what they use; `--show <hash>` disassembles one. All 30,011 decode. They use 57 ALU instructions (mostly `DOT4`, `MUL`, `MULADD`, `MOV`, `ADD`; transcendental `RECIP_IEEE`, `RECIPSQRT_IEEE`, `EXP_IEEE`, `LOG_CLAMPED`, `SQRT_IEEE`, `SIN`/`COS`; integer arithmetic, `CUBE`, `KILLE_INT`, predicates; no double precision), 9 texture instructions (`SAMPLE` and its `_L`, `_LB`, `_LZ`, `_C` forms, `FETCH4`, `LD`, `GET_TEXTURE_RESINFO`, `SET_CUBEMAP_INDEX`) plus vertex fetches inside texture clauses (uniform reads), and the control flow of ALU, TEX, EXPORT(_DONE), CALL_FS, JUMP, ELSE, POP and a few loops. That is the instruction set the SPIR-V translation has to cover.

**Checking**: `QILIN_SHADER_DUMP=<folder>` makes the game write each shader program it sets (once, named by its microcode's FNV-1a hash); `qilin assets <content> --check <folder>` fails if any isn't among those the files hold. The logo and title (24 programs) check clean. The same check will run against the build's translations: a program the game sets that the build didn't translate stops the program, naming its hash.

## Open

- **open**: whether any of the game's draws depend on Latte behaviour Vulkan has no direct match for (the order of blending and alpha test, the exact rounding of its depth formats), and what to do about each.
