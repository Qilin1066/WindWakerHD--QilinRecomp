# Naming

**Qilin** is the author's name. It goes on the *tools*, the things that do the recompiling. It doesn't go on the game. This is the same rule as the other Qilin recomps' (GBTGhoulies--QilinRecomp, ApbArcade--QilinRecomp, RhythmHeavenFever--QilinRecomp, PunchOutWii--QilinRecomp).

| Thing | Name | Why |
|---|---|---|
| The repo / project | WindWakerHD--QilinRecomp | The game plus the toolchain that ports it |
| The recompiler CLI | `qilin` | The author's tool: short, unique, easy to type |
| C++ namespaces of the recompiler and runtime | `qilin`, `qilin::ppc` (the decoder), `qilin::rt`, `qilin::gen` | Project namespace; avoids collisions with game, SDK or system names |
| Build options, macros, CMake targets | `QILIN_*`, `qilin_*` | Same prefix as the namespace, so it's obvious what owns them |
| The game executable players run | `windwakerhd` | Named after the game. Players launch The Wind Waker HD, not a tool |
| Settings file, save folder, window title | after the game (`qilin/windwakerhd` is the data folder, `windwakerhd.ini` the settings file, `windwakerhd.log` the log) | Same reason |
| The Windows launchers | `Play Wind Waker HD.bat`, `Update Wind Waker HD.bat` | As the other recomps name theirs |
| Lifted functions | `fn_<address>`, e.g. `fn_02000050` | Named by their address in the original RPX, as linked (code starts at `0x02000000`); functions get real names where the RPX's own symbols or analysis supply them (`prior-art.md`) |
| Cafe OS functions the runtime provides | their own names, as the RPX imports them (`OSReport`, `GX2Init`, ...) | The import table names every one; nothing is found by address |

New code follows the same rule: the prefix marks the toolchain, and anything a player sees is named after the game.
