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

## The plan

The design that keeps the game correct (the console's state, no softlocks; the GameCube 60 fps hack, which ran the logic faster with things scaled, softlocked on timers): **the world's logic steps at 30 Hz exactly; the extra frames are rendered for real between steps**, with what the player sees move computed for them: first the camera, then Link. An extra frame is the draw half of a frame without the logic half: *fpcDw_Handler* and the HD renderer's layers, with the camera's own update, and none of the pads, sound, *fpcEx_Handler*, *cCt_Counter* or the frame counter at `1048D0A8`.

## The design (revised: everything at the true rate, the owner, 2026-11-23)

Every rendered frame advances game time by s = 30 / rate (in 30 Hz steps). **Continuous state is stepped every frame by s**: positions by velocity × s, velocities by acceleration × s, per-step decays (drag, easing) to the power s, animation frames by rate × s, particles' ages, the camera. **Discrete state (whole-frame timers, state machines, spawning) advances on whole steps only**, on the frames where game time crosses one, so every timer fires at the time it does on the console and nothing can softlock on a timer run fast (the GameCube hack's failure). The continuous primitives the logic calls on a whole step are recorded, and run again, scaled, on the frames between.

## Tools

- `QILIN_FRAME_RATE=n`: the game paced to n frames a second (it runs n/30 as fast until the scaling is done).
- Overrides: every lifted function checks an override slot at its entry; `rt::override_function(address, fn)` sets one at start-up, `rt::call_original` runs the lifted code from it (no relifting to replace or wrap a function).
- `QILIN_FIND_STEPS=n`: floats that stepped by a neighbour's value between frames n and n+1 (the layouts of per-frame state).
- `QILIN_WATCH=address` (Windows): every write to that address's page, by lifted function (page protection, single-stepping each write).

## Found by the tools

- **Particles (JParticle).** Particles are 0x128-byte objects. `fn_02826F80`: the age step, age (+120) += 1.0 (the literal at `101712B8`), clamped below by `10171278`, the normalised age (+128) = age / lifetime (+124), flag 2 at +204 when it's over. `fn_02826FE0`: velocity (+64..72) += acceleration (+76..84); field forces gathered into +88..96 (zeroed, then `fn_02824BA8`), + drift (+100..108); velocity × air resistance (+112); the step (+52..60) = (velocity + fields) × (+116 × +136). `fn_0282711C`: local position (+28..36) += the step; world position (+40..48) = local × the emitter's scale + base (+16..24). Reset by `fn_02826170`, made by `fn_028253D8`.

## Open

- Which of `fn_0203593C`'s calls render (the HD layers: `fn_02729330` is in the 3D layer's code, `fn_0271A27C`, `fn_0255E858`) and which are logic or sound.
- Whether the draw pass has side effects that must not run twice in a step (animation calculations, particles: *dPa_control_c* is updated somewhere still to find).
- The camera: *dCamera_c*'s update (`d_camera.cpp`'s assert at `fn_0250D4EC`) runs per step with per-step easing; at k steps a game frame it needs its rates scaled.
