# Recompiler core

The decoder, the function discovery and control-flow pass, the lifter and their checks. All of it came from PunchOutWii--QilinRecomp (v0.20.0), whose `docs/recompiler-core.md` describes the design at length; this page records what is the same, what the Wii U changes, and what has been checked here. **None of it has met the game's own code yet.**

## What carries over unchanged

- **Decoder** (`recomp/src/decoder.*`): table-driven, the 750 family's 222 instructions with the paired singles; reserved bits and invalid forms decode as invalid. Checked against GNU binutils over a sweep of the encoding space in CI (`tools/check/verify_decoder.py --sweep`).
- **Lifter** (`recomp/src/lift.*`, `idle.*`): one C++ function per guest function over `qilin::rt::Cpu`; guest registers in host locals, written back around calls (only those the function assigns: one it only reads still holds the `Cpu`'s value there; before a direct call to a function that keeps the calling convention, not the callee-saved ones, r14-r31, f14-f31 and CR2-CR4, which the callee keeps and the caller doesn't read back); guest memory through a local copy of the base (`m`), since a store may alias the `Cpu` as far as the compiler knows and `c.mem` was reloaded after every store; floating point and paired singles bit-exact, by the rules the Wii recomps established for Broadway.
- **Differential test** (`recomp/tests/difftest`): random encodings of every instruction the lifter handles, lifted at build time and run against an independent reference interpreter; and the floating-point helpers against exact rational arithmetic (`recomp/tests/fp`). Both run in CI on every platform.

## What the Wii U changes

- **The image** (`recomp/src/image.*`). The passes read an `Image` built from the RPX: its loaded sections at their linked addresses, plus three things an RPX states and a DOL leaves to be guessed:
  - **function symbols** seed function discovery as strong evidence (origin `symbol`);
  - **relocations mark which words of data hold addresses**: with them, only those words are taken as pointers into code (for function starts, for the checks that nothing points into a switch's region, for dead-code accounting). Without them (the tests' hand-built images) any word may be one, as on the Wii;
  - **imports**: each imported function's address is a callable target, lifted as a thunk into the runtime's registry (`runtime.md`).
- **Branch relocations.** A branch whose relocation names another target than the instruction encodes is counted if it goes through code of the program (a linker's trampoline, which is analysed and lifted like any code) and otherwise refused by `qilin lift`, loudly: the passes read targets from instructions. Whether the game's own calls to Cafe OS are encoded or left to their relocations is the first thing the real executable will show.
- **Memory.** A Wii U game's address space holds no hardware registers, so a lifted load or store is one host access with no range check (the Wii recomps test for the mirrors and the write-gather pipe).
- **`lwarx` / `stwcx.`** are atomic against other host threads, because guest threads run in parallel on three cores: `stwcx.` is a compare-and-swap against the word `lwarx` read. One difference from the hardware, as on any host without load-linked/store-conditional: a word changed and changed back in between goes unnoticed.

## Open

- **The compiler's idioms.** The control-flow pass's jump-table shapes, prologue and epilogue recognition and register save/restore chains are CodeWarrior's. The Wii U's compiler will differ; with relocations marking every jump table's entries, much of the guessing may become unnecessary. To be reworked on the real code, until `qilin coverage` accounts for every word.
- **Espresso against Broadway.** The floating-point rules (the estimate tables of `fres` and `frsqrte`, non-IEEE mode, the 25-bit multiplier rounding) are Broadway's as measured for the Wii. Espresso is of the same family; whether it matches in every case a game can see has no source yet. The differences that matter can be measured against Cemu only for behaviour, not as proof: recorded here when settled.
- **The differential test on the game's own functions** (BeatTheBeat's `tools/difftest` model), once there is code to run it on.

## Checked so far

| Check | Result |
|---|---|
| Unit tests of the control-flow pass and lifter (the Wii recomps' synthetic programs) | pass |
| Differential test: every lifted instruction against the reference interpreter | 0 differences (`ctest`) |
| Floating-point helpers against exact arithmetic, 40,000 cases | pass |
| A C program compiled for the 750 by Clang, linked and converted to an RPX by wut's `elf2rpl` (a local check: the file is not in the repository) | loads with every CRC matching; 7 functions, every word of code accounted for; all 7 lifted; runs to its first unprovided import |
| A hand-assembled test program, built in CI as an RPX (`windwaker/tests/make_test_rpx.cpp`) | lifted, built and run on all six CI configurations |
