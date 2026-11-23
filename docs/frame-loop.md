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

## Open

- Which of `fn_0203593C`'s calls render (the HD layers: `fn_02729330` is in the 3D layer's code, `fn_0271A27C`, `fn_0255E858`) and which are logic or sound.
- Whether the draw pass has side effects that must not run twice in a step (animation calculations, particles: *dPa_control_c* is updated somewhere still to find).
- The camera: *dCamera_c*'s update (`d_camera.cpp`'s assert at `fn_0250D4EC`) runs per step with per-step easing; at k steps a game frame it needs its rates scaled.
