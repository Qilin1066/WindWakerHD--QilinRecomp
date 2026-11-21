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
- Next: reading the shader archives (below), then the shaders' translation and drawing on Vulkan 1.3, the colour buffers becoming the renderer's images; the exact surface sizes, against the game's own texture headers.

## The game's files

`qilin assets <content folder> [--list]` opens what the build will need to read (Yaz0 and SARC as deep as they go, GX2's `Gfx2` files) and counts the rest by their first four bytes; `assets.cpp` holds the readers. In the boot files (108 files, 340 MB, of 1,009; the stages, objects and streamed music not yet looked at):

- **Shaders**: 2 `Gfx2` files (the system's primitive renderer: 2 vertex and 2 pixel programs) and **945 shader archives** (`.sharcfb`, magic `BAHS`, little-endian), one or more a model, inside the `.szs` archives in `Common/Pack/`, plus the engine's own (`agl_*.sharcfb`) and 6 `AAHS` ones. Reading `BAHS` (its programs, their variations and their GX2 shader headers) is the next step for the translation.
- **Models**: 372 `FRES` (NintendoWare's model and texture format, whose textures are GX2 surfaces), so the texture survey reads them.
- **Layouts and fonts**: `FLYT`/`FLAN` (2D layouts and their animations), `FFNT` (fonts), `MsgS` (text).

## Open

- **open**: the layout of the `BAHS` shader archives (to be worked out from the files and from how the game's code reads them; no outside reader is used).
- **open**: whether any of the game's draws depend on Latte behaviour Vulkan has no direct match for (the order of blending and alpha test, the exact rounding of its depth formats), and what to do about each.
