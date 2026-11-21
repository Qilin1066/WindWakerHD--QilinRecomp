# Runtime

What runs the lifted program: the guest machine (`runtime/`), and the game's executable built around it (`windwaker/`). v0.2.0 has the skeleton: a program is loaded, started and can print. There are no threads, heaps, files, graphics, sound or input yet, and the settings menu comes with the window (roadmap step 5).

## The guest machine (`runtime/`)

- **Memory** (`memory.*`, `system.*`): 4 GB of host address space reserved, guest address `a` at `base + a`. `rt::map` backs ranges on request, in 64 KiB pages; anything else faults, and the fault is reported with the guest's registers and call stack (`report.*`).
- **Dispatch**: `rt::call` finds a guest function by address (a small cache in front of a binary search) for indirect calls; a target that isn't the start of a function stops the runtime, naming it.
- **Imports**: the generated program lists everything the executable imports (`Program::imports`: address, library, name). Native functions are registered by library and name (`rt::provide`); an imported function's entry in the function table is a thunk that runs the native function or stops with `no native code yet for <name> (<library>), called from <address>`. Nothing is found by address and nothing is stubbed to return a guess.
- `QILIN_TRACE=1` logs every call into a native function; `QILIN_LIST_UNPROVIDED=1` lists at start-up what the game imports that isn't written yet (the to-do list).

## The game's executable (`windwaker/`)

Built by `cmake -DQILIN_GAME=<your copy>`: `qilin lift` writes the game's code as C++ into the build tree, and `windwakerhd` is that code plus the runtime. It runs only the executable it was built from (checked by SHA-256), and reads the program's data from the player's copy at start-up.

- `boot.*`: the executable's sections are copied to their linked addresses, so none of its relocations needs applying. The main thread gets a stack of the size the file information asks for.
- `guest_format.*`: `printf` for format strings and arguments in the guest, read as the PowerPC EABI passes them (register pairs for 64-bit integers, doubles in `f1`–`f8`, the stack after that, and `va_list`). An unsupported conversion stops the runtime.
- `coreinit.cpp`: the first native functions.

| Library | Provided |
|---|---|
| `coreinit` | `OSReport`, `OSVReport` (to the log, as `[game] ...`); `OSPanic`, `OSFatal` (stop, with the game's message); `OSGetSystemTick`, `OSGetSystemTime`, `OSGetTick`, `OSGetTime` (the 62,156,250 Hz timer: a quarter of the 248.625 MHz bus clock; the calendar clock counts from 2000) |

## Checks

- `qilin_program_hello` (CI): a test program written as an RPX, lifted, built and run exactly as the game is; it must print an integer, a string and a double through `OSReport`, the sum from a counted loop, and return 7.
- `qilin_program_missing` (CI): the same program calling a function nothing provides must stop, naming the function, its library and the caller.
- `windwaker_format_test` (CI): the formatter's argument passing, against hand-placed registers, stack and `va_list`.

## Next

In the order the game will ask for them (each stop names the next): the start-up code's needs from `coreinit` (the default heap and the memory API, threads and the scheduler on three host threads, mutexes and the rest, files through the game's content), then `gx2`, `vpad`, `sndcore2`, `nn_save`. The design decisions are in `roadmap-and-design-targets.md`.
