# The game's frame loop

How a frame of The Wind Waker HD (Europe, v0) is made, for a true unlocked frame rate (roadmap step 8). Addresses are the executable's; names in *italics* are the GameCube original's, from the zeldaret/tww decompilation (CC0), matched by structure and by the source file names the game's assert strings keep (`f_pc_manager.cpp`, `d_camera.cpp`, `d_a_player_main.cpp`...). Found 2026-11-23 with `qilin insns`, a cross-reference script over its output and `QILIN_TRACE`.

## What's established

- **The logic is a fixed step a frame** (measured: `QILIN_SWAP_INTERVAL=1` and `QILIN_FRAME_RATE=n` let it run faster, and it does; scene changes come at the same frame numbers).
- `fn_0203593C`: the HD version's frame (*main01*'s loop body, much extended): about fifteen subsystems (pads, sound, the HD renderer's layers) around the game step `fn_025F16EC`.
- `fn_025F16EC`: counts frames (word at `1048D0A8`; every n-th frame, n the byte at `1048D0AC`, it calls `fn_025F1614`), then `fn_025F2D34`, `fn_025E15A0` and *fapGm_Execute*.
- `fn_025D42AC` = *fapGm_Execute*: *fpcM_Management*(NULL, *fapGm_After*), then `fn_0200E6EC` = *cCt_Counter*(0), the game's global frame counter.
- `fn_025D4284` = *fapGm_After*: `fn_025DC94C`, `fn_025DBEAC`, `fn_025DA710` (*fopScnM_Management*, *fopOvlpM_Management*, *fopCamM_Management*: the scene, overlap and camera managers).
- `fn_025DF908` = *fpcM_Management*(pre, post), in the decompilation's order: `fn_0200FAC4` (*MtxInit*), `fn_025F2AC8`, then `fn_025DDFE4` (*fpcDt_Handler*, deleting), `fn_025E0EA4` (*fpcPi_Handler*), `fn_025DDCAC` (*fpcCt_Handler*, creating), pre, `fn_025DE748`(`fn_025DF900`) (*fpcEx_Handler*(*fpcM_Execute*): **every process's logic**), `fn_025DE33C`(`fn_025DF8C8`, `fn_025DF8C4`) (*fpcDw_Handler*: **every process's draw**), post.
- The HD renderer's frame object (vtable at `10145078`): `fn_0274CB20` begins a frame (reads `OSGetSystemTime` once a frame: this frame's start at +128, the last one's at +120; virtual calls through its owner at +36), `fn_0274D180` ends it (`GX2DrawDone`, `GX2SwapScanBuffers`). `fn_020350C4` calls the end (with ProcUI's message loop).

## The design (revised: everything at the true rate, the owner, 2026-11-23)

Every rendered frame advances game time by s = 30 / rate (in 30 Hz steps). **Continuous state is stepped every frame by s**: positions by velocity × s, velocities by acceleration × s, per-step decays (drag, easing) to the power s, animation frames by rate × s, particles' ages, the camera. **Discrete state (whole-frame timers, state machines, spawning) advances on whole steps only**, on the frames where game time crosses one, so every timer fires at the time it does on the console and nothing can softlock on a timer run fast (the GameCube hack's failure). The continuous primitives the logic calls on a whole step are recorded, and run again, scaled, on the frames between.

## Tools

- `QILIN_FRAME_RATE=n`: the game paced to n frames a second (it runs n/30 as fast until the scaling is done).
- Overrides: every lifted function checks an override slot at its entry; `rt::override_function(address, fn)` sets one at start-up, `rt::call_original` runs the lifted code from it (no relifting to replace or wrap a function).
- `QILIN_FIND_STEPS=n`: floats that stepped by a neighbour's value between frames n and n+1 (the layouts of per-frame state).
- `QILIN_WATCH=address` (Windows): every write to that address's page, by lifted function (page protection, single-stepping each write).

## Found by the tools

- **Particles (JParticle).** Particles are 0x128-byte objects. `fn_02826F80`: the age step, age (+120) += 1.0 (the literal at `101712B8`), clamped below by `10171278`, the normalised age (+128) = age / lifetime (+124), flag 2 at +204 when it's over. `fn_02826FE0`: velocity (+64..72) += acceleration (+76..84); field forces gathered into +88..96 (zeroed, then `fn_02824BA8`), + drift (+100..108); velocity × air resistance (+112); the step (+52..60) = (velocity + fields) × (+116 × +136). `fn_0282711C`: local position (+28..36) += the step; world position (+40..48) = local × the emitter's scale + base (+16..24). Reset by `fn_02826170`, made by `fn_028253D8`.

- **The frame's structure** (`QILIN_FRAME_PROFILE=1`, 2026-11-23): the HD framework's task (*GameTask*, vtables at `10004F00`/`10005018`) calculates with `fn_0203593C` and records **no drawing calls** there: the game step takes 7.4 ms on the title (the processes' logic 4.3 ms, their draw, which only fills the draw lists, 3.0 ms), the rest of its calls almost nothing. The GX2 drawing comes after, in the frame manager's end (`fn_0274D180` through `fn_0274CE10`/`fn_0274CEA4`, the render code at `0273xxxx`/`027Bxxxx`), which also swaps and waits for the GPU (`GX2DrawDone`) every frame.
- **The skeleton** (`frame_rate.cpp`, with `QILIN_FRAME_RATE=n`): game time advances by the clock (s, at most one step a frame); the game step runs whole when game time crosses a step, and on the frames between only *MtxInit* and *fpcDw_Handler*, so the HD renderer renders a frame of the current state. Checked: the title runs at its own speed (its heavy scene starts after the same number of steps as at 30). Nothing moves between steps yet: the continuous state is the next part.
- **Speed is the other half.** On the owner's PC (200% internal resolution) a frame costs about 30 ms of CPU, the HD render stage and our renderer (13.6 ms) one after the other (the game waits for the GPU each frame), so the title renders at 30 at best and there's no time for frames between. True rates above 30 need that cost cut: first, `GX2DrawDone` not waiting for the renderer to finish (it needs only what the frame reads kept), then the renderer's own time (roadmap step 2).

- **Particles: the emitter's step.** `fn_02820498` steps an emitter's particles (its list at +428; a second list, children, stepped by the function holding the call at `02820638`). For each particle: a start delay (byte +268) counted down, and when it ends `fn_02820358` (discrete: whole steps only); the age step `fn_02826F80` (flag 0x80 at +204: it's over); the velocity step `fn_02826FE0`; a per-particle callback (the object at +200, vtable +28: the game's own); `fn_0282E57C`, the processes: rotation (u16 +192) += its speed (s16 +194), then each of the emitter's process objects (count at +173, from +72; vtable +20) on the particle; children made (`fn_02827188`, `fn_028203C8`: discrete); the position step `fn_0282711C`; and, when it's over, `fn_0282046C` deletes it. To scale: the age, velocity, drag, position and rotation steps by s (drag as a power), the processes and fields by type (still to read), the delay and the children on whole steps only.

## Speed (2026-11-23, the owner's PC: Ryzen 7 5800X, GTX 1080 Ti, 200% internal resolution; the title)

The target is 144 frames a second or more (6.9 ms a frame; any rate works, the game keeping its speed by the clock: `QILIN_FRAME_RATE` takes 30 to 480). Where it stands: **144 a second held** (`QILIN_FRAME_RATE=144`, a build with zig's Clang 22, 200%), about 160 paced for 240, the game at its own speed; the game's code alone (frames not drawn) 175. On the owner's 144 Hz display (3440x1440), with vsync, about 132 new pictures a second are shown: the game's clock and the display's beat against each other, so some refreshes repeat a picture. Variable refresh (G-Sync) or pacing the game by the display's own refreshes is what's left there (a first try at the latter, waiting at the swap until the window had shown the frame before, serialised the game behind the window: 35 a second). What it took, from 30:

- The game waited in `GX2DrawDone` (after its swap) for the frame just handed over to be drawn, 13 ms a frame. Now what a frame reads of guest memory (vertex and index data, uniform blocks) is copied as each call is recorded, by a thread of its own (on the console the GPU may read a buffer as soon as a draw using it is issued, so the game leaves it alone from then until `GX2DrawDone`), and the game doesn't wait at all (0.02 ms).
- Textures were hashed again on every invalidation (the game invalidates whole ranges each frame): now only when the host's write tracking shows a page under them written (`rt::take_written_pages`, Windows), asked about the textures' own spans.
- The renderer reuses a stage's texture descriptor set while nothing it's made of changed (it rebuilt and looked up 32 samplers a draw): 7.3 to 5.2 ms a frame.
- GX2's recording: worked out once per call, not by comparing names on each of its 17,000 calls a frame; the commands' copied words in one buffer a frame, not a vector each; imports called by index. Own-thread calls (`OSGetCoreId` and the like) no longer take the scheduler's lock.
- The lifter reads back only the volatile registers after a call to a function that keeps the calling convention.
- Pacing: under `QILIN_FRAME_RATE` the swap sleeps once, precisely, until a frame's time after the last flip and flips then, so the game's own wait for its flip (a loop of `GX2WaitForVsync`, which cost 1.1 ms a frame in its round trips through the scheduler) finds it done; guest sleeps wake on time (the host's woke up to a millisecond late).
- Small leaf functions (no calls, at most 32 instructions, keeping the calling convention: 9,010 of them) are copied into each lifted file that calls them, where the compiler can inline them.
- **Clang makes the game's own code 35% faster than MSVC**: `build-zig`, configured with zig's Clang and Visual Studio's Ninja (zig's `ar`/`ranlib` through two one-line .cmd wrappers, `CMAKE_CXX_SCAN_FOR_MODULES=OFF`, the dependencies' sources from `build-game/_deps` by `FETCHCONTENT_SOURCE_DIR_*`, not its whole folder).

Tried and not kept (no gain, or worse): keeping copies of unchanged buffers by the write tracking (resetting it flushes every core's page tables: 1.1 ms a frame), copying the frame's memory on the game's thread at the swap, calling display lists by reference rather than copying them in, no switch points around GX2's calls, flips on an ideal timeline; ThinLTO (zig's MinGW C library leaves maths functions the optimiser calls late undefined at the link).

A frame now (`QILIN_FRAME_PROFILE=1`): the HD render stage `fn_02034FFC` (all 17,000 GX2 calls) 5.6 ms; the calculation 2.7 ms (the processes' draw 1.9 ms every frame, their logic 2.8 ms on whole steps); the renderer alongside, 5.2 ms. The main thread runs 82% of the time; the rest is the game's own wait for its flip.

## Open

- Which of `fn_0203593C`'s calls render (the HD layers: `fn_02729330` is in the 3D layer's code, `fn_0271A27C`, `fn_0255E858`) and which are logic or sound.
- Whether the draw pass has side effects that must not run twice in a step (animation calculations, particles: *dPa_control_c* is updated somewhere still to find).
- The camera: *dCamera_c*'s update (`d_camera.cpp`'s assert at `fn_0250D4EC`) runs per step with per-step easing; at k steps a game frame it needs its rates scaled.
