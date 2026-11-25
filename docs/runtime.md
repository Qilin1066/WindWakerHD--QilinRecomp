# Runtime

What runs the lifted program: the guest machine (`runtime/`), and the game's executable built around it (`windwaker/`). As of v0.3.0 a program is loaded, gets its heaps, runs threads on three cores with Cafe OS's scheduling rules and synchronisation objects, sets alarms and prints. There are no files, graphics, sound or input yet, and the settings menu comes with the window (roadmap step 5).

## The guest machine (`runtime/`)

- **Memory** (`memory.*`, `system.*`): 4 GB of host address space reserved, guest address `a` at `base + a`. `rt::map` backs ranges on request, in 64 KiB pages; anything else faults, and the fault is reported with the guest's registers and call stack (`report.*`).
- **Dispatch**: `rt::call` finds a guest function by address (a small cache in front of a binary search) for indirect calls; a target that isn't the start of a function stops the runtime, naming it.
- **Imports**: the generated program lists everything the executable imports (`Program::imports`: address, library, name). Native functions are registered by library and name (`rt::provide`); an imported function's entry in the function table is a thunk that runs the native function or stops with `no native code yet for <name> (<library>), called from <address>`. Nothing is found by address and nothing is stubbed to return a guess.
- `QILIN_TRACE=1` logs every call into a native function; `QILIN_LIST_UNPROVIDED=1` lists at start-up what the game imports that isn't written yet (the to-do list).

## The game's executable (`windwaker/`)

Built by `cmake -DQILIN_GAME=<your copy>`: `qilin lift` writes the game's code as C++ into the build tree, and `windwakerhd` is that code plus the runtime. It runs only the executable it was built from (checked by SHA-256), and reads the program's data from the player's copy at start-up.

- `boot.*`: the executable's sections are copied to their linked addresses, so none of its relocations needs applying. The main thread gets a stack of the size the file information asks for.
- `guest_format.*`: `printf` for format strings and arguments in the guest, read as the PowerPC EABI passes them (register pairs for 64-bit integers, doubles in `f1`–`f8`, the stack after that, and `va_list`). An unsupported conversion stops the runtime.
- `coreinit.cpp`: debug output and clocks; `provide_cafe()` registers every file's table.
- `kernel.*`: the scheduler and the thread functions; `sync.cpp`: the synchronisation objects; `alarm.cpp`: alarms; `memory.*`: the address map and the heaps.

### The window

With the window (the game's build: `QILIN_WINDOW`), the host's main thread keeps the window, the settings menu and the picture, and the program runs on a thread of its own as the guest's main thread. Without (the test programs), the program runs on the main thread and there is no window. The window is the host layer from PunchOutWii--QilinRecomp (`host/`: SDL3, Vulkan through volk), given this game's names and data folder, and the left stick reported on its own. Until GX2 is in, the picture is black.

The settings menu is the other recomps' (`menu.*`, `settings.*`; `docs/roadmap-and-design-targets.md` lists its pages). Opening it pauses the game: every guest thread stops at its next switch point (`kernel::request_pause`), and the menu opens once no guest code runs, or after a second if a thread doesn't reach one (logged). Closing it saves `windwakerhd.ini` and lets the threads go on.

The GamePad's picture is shown as the settings say (`gamepad_screen`): in the window's bottom-right corner over the television's (the default; `gamepad_size`% of the window's width, never over half its height, a margin of 1.5% of the smaller side: `host/include/qilin/host/layout.hpp`), swapped in with Tab (one picture at a time, filling the window), in a window of its own (`Display::open_second_window`: a second SDL window and swapchain on the same device, presented without waiting for its display (mailbox, else immediate) so the main window keeps its own pace; the picture fit with black around; the mouse over it is the touch screen; closing it puts the picture back in the corner), or hidden. The host draws the second picture with the plain look, always smooth (`Display::present_pair` for uploaded pictures, `present_images` for ones drawn on its GPU, which GX2's will be). Until GX2 is in, the television's picture is black and the GamePad's dark grey, so its place shows.

The touch screen is the mouse on the GamePad's picture, wherever it is shown: the left button held there is a touch, where the pointer is (0 to 1 across and down, which `vpad.cpp` turns into the GamePad's raw coordinates). A click there is a touch only, not also the GamePad button bound to the mouse, if one is.

Checked by hand (not in CI, which has no display): on a virtual X display with Mesa's software Vulkan, the window opens, the hint shows, F1 opens the menu over a running test program whose frame count stops while it's open and goes on after, and the three pages draw. For the GamePad's picture: a click on the corner picture a quarter of the way across and down reaches the program as a touch at 213, 119 of 854 × 480, a drag to its middle at 426, 239, and a release as one; in the swapped mode a click is no touch until Tab brings the GamePad's picture forward, then 427, 240 at the window's middle. For motion by the mouse: 500 pixels right with the right button held turns it 0.13 revolutions about its y axis (50 degrees: -13 hundredths, turning right being clockwise from above), 250 up 0.06 about its x. The PowerShell build script has not been run.

### The GamePad

`vpad.cpp` provides what a game reads the GamePad with. The window's thread builds the GamePad's state each frame (`input.*`): each button from its bindings in the settings (a controller's button, a key, the mouse's left button), the sticks from the controller's sticks, and keys bound to a stick's directions pushing it all the way (two at once clamped to the circle). Nothing is held while the settings menu is open. `VPADRead` (channel 0, the GamePad; the others are invalid, as there is one GamePad) returns that state as one sample, with `trigger` and `release` against the sample before.

- The touch screen's raw coordinates are 0–4095 across and down; the system's calibration maps them to 854 × 480, and a program's own (`VPADSetTPCalibrationParam`) is applied as given. Nothing touches it yet: the mouse over the GamePad's picture will, once the picture is drawn.
- The motion sensors follow a model of the GamePad being turned (`input.cpp`'s `turn`): its orientation is integrated from turning rates, kept a true rotation, and the sensors are read from it: the gyroscope in revolutions a second about its own axes, the angle as the revolutions added up, the direction as its three axes in the world, the accelerometer as gravity along its axes (held, never shaken). The axes are x to the right of its screen, y up it, z out of it towards the player, as SDL's gyroscopes have them. The rates come from the settings' choice (`motion`): a controller's gyroscope (SDL's, at `motion_speed` percent), the mouse while its right button is held (0.1 degrees a pixel at 100%; the pointer is held in the window while it turns), or nothing (held upright). **Unconfirmed against the console**: the units (revolutions), the axes' signs, and what `acc_vertical` holds (its x and y here); the game's aiming is the test.
- The rumble is on while a pattern is given (`VPADControlMotor`), on the controller, if the settings allow it; the pattern's own on and off isn't followed yet.
- The battery reads full, the volume slider in the middle, no headphones and no microphone.

### Files

`fs.cpp` provides coreinit's file system (`FS*`, 57 functions: each call and its `…Async` form, and the client, command block and result functions) over four volumes:

| Path | What | |
|---|---|---|
| `/vol/content`, `/vol/code`, `/vol/meta` | the title's own files, from the player's `.wua` (read through its block cache, one reader at a time) or a dump's folder | read-only |
| `/vol/save` | the `save/` folder in the data folder (`WINDWAKERHD_SAVE_DIR`, or the temporary folder for the test programs) | read and write |

- Names are matched without regard to case, as the console's file system does; a path relative to the client's current folder (`FSChangeDir`, starting at `/vol/content`) is resolved with `.` and `..`.
- Every command does its work when called. An `…Async` call then reports it after it returns, as on the console: to the callback its `FSAsyncData` names, run on the runtime's own "app I/O" thread (priority 16), or as a message (`FS_CMD_ASYNC`, carrying the `FSAsyncResult`) on its message queue. The result is kept in the command block's last 0x40 bytes, which only the system uses.
- An error is returned only if the call's error mask lets it through (`FS_STATUS_END` always is); any other stops the program naming the call, the path and the error, as the console stops with its error screen. A handle that isn't open, a path that runs out of memory or is over 639 bytes, or a buffer that isn't all memory stop it too.
- A path the program asks for and doesn't find (`FSGetStat`, `FSOpenFile`) is logged once (`fs: no …`): the game probes several folders for each of its files (a region's, then the shared ones), so most are expected, and the last of a series names what's really missing.
- Writing anywhere but `/vol/save` is a permission error, as on the console. Sizes and the free space are the host's; the stat's mode bits, owner and times are not filled in yet.

`nn_save` (also `fs.cpp`) is the same commands with an account's save folder in front of each path: `/vol/save/<the account's persistent ID>` for accounts 1–12 (account 1 is `80000001`), `/vol/save/common` for 0xFF, the title's shared saves. `SAVEInit` makes `common`, `SAVEInitSaveDir` an account's folder; `SAVEFlushQuota` succeeds at once (the host's files are written as they go). A save call for an account slot outside those stops the program.

### Libraries found by name

`dynload.cpp` provides `OSDynLoad_*`. Nothing is loaded: every library is part of the runtime, so `OSDynLoad_Acquire` gives a handle for any of the Wii U's system libraries (by name, with or without `.rpl`, in any case) and "not found" for anything else, as the console does for a library it hasn't got. `OSDynLoad_FindExport` gives:

- for a function the runtime provides, imported or not, its address in the native range, so a call through the pointer reaches the same code an import does;
- for a function it doesn't provide yet, an address that stops the program when called, naming the function and its library (as calling an unprovided import does): the console's library has it, so finding it isn't the error;
- for a variable, the program's own import of it if it has one (one variable either way), else a cell of system memory holding the value the library provides; a variable the runtime has no value for stops the program there.

The allocators a program sets (`OSDynLoad_SetAllocator`, `SetTLSAllocator`) are kept and given back, and not used.

### The foreground and closing

`procui.cpp` provides ProcUI. A program is always in the foreground (nothing here takes it away, as the HOME Menu does on the console) until the player closes the window: the next `ProcUIProcessMessages` then runs the program's exit callbacks (higher priorities first) and returns `PROCUI_STATUS_EXITING`, and the window waits up to five seconds for the program to finish (half a second if it never asks ProcUI). Whether the console releases the foreground (the save callback, the release callbacks) before the exit is not checked yet. `QILIN_EXIT_AFTER_MS=n` closes it after n ms without a window, for tests and scripts.

### The C library's support, and coreinit's small calls

`crt.cpp` gives a program built with Green Hills what its C library asks of coreinit: the variables (`_iob`, the `FILE` table, with room of its own: 20 `FILE`s of 16 bytes, the size taken from the game's own references and the count the runtime's; `environ`, empty; `__gh_FOPEN_MAX`; the cleanup and C++ exception hooks, null until the program sets them), its locks (`__ghsLock`, `__ghs_mtx_*`, and one recursive lock for every `FILE`), `__gh_set_errno`, and `exit`. And the small calls: the system information (bus and core clocks), the calendar from ticks, rendezvous and thread queues, the user settings (`UCReadSysConfig`: the language from the settings file, the European country; any other name stops the program, naming it), the debugger's absence, the HOME Menu and screen dimming (neither exists here), and `OSGetSharedData`, which gives the system's standard font: the console's is its own (Nintendo's, not in the game), so Noto Sans (SIL Open Font Licence 1.1) stands in for it, fetched by CMake and embedded (`QILIN_SYSTEM_FONT` names another). The game decodes it as TrueType at start; without it, it divides zero by zero in the font's metrics and carries on with NaNs. The Chinese, Korean and Taiwanese fonts aren't there (false, logged).

### What isn't here: the network, accounts, Miiverse, Wii Remotes, the system's dialogs

`offline.cpp` answers as a console with no network, no Nintendo Network ID, no Wii Remote and nothing in the GamePad's headphone socket would: the connection fails (`nn::ac::Connect`), SpotPass tasks can't register, Miiverse doesn't start (so the Tingle Bottles can't be sent or found), `WPADProbe` finds no remote on any channel, and the system's own applications don't open. Each failure is an `nn::Result` the game already handles, and the ones a player would notice are logged.

The system's two dialogs, which the game loads by name: the error viewer (`erreula`) and the software keyboard (`swkbd`). Both start and stay hidden. A program that shows the error viewer stops, with the error's code and message (nothing is hidden from the player); the keyboard (naming Link, writing a Tingle Bottle) is the player's own keyboard (`keyboard.cpp`): while the game shows its input form, a box over the game asks for the text, with the game's hint and its limit on length, typed through SDL's text input (so a tablet's or phone's on-screen keyboard comes up where there is one, and other languages' input methods work). Enter (or OK) gives the game the text, Esc (or Cancel) cancels; the GamePad gets no input meanwhile, and F1 still opens the menu. The game sees the form visible from the moment it asks until it makes it disappear (no fades), and gets the text as UTF-16. The "HOME Menu isn't available" sign is only noted.

### Sound

`ax.cpp` provides AX (`snd_core`): 96 voices, acquired by priority (a lower-priority voice is taken from its owner, whose callback says so), playing 16-bit or 8-bit PCM or DSP ADPCM from guest memory, looped or not, at a pitch (linear resampling), with a volume and its ramp, mixed every 3 ms (96 samples) at 32 kHz, AX's own rate, into stereo for the television (the host converts it to the device's rate): each voice's main bus of the front channels, the surround and centre folded in. The game's frame callbacks run before each mix on the runtime's AX thread (priority 0, the highest), as on the console. After the mix each device's final-mix callback gets it (32-bit samples, a channel after another): the GamePad's first, a copy heard nowhere yet, then the television's, which is played as the callback leaves it. The game's audio thread waits on an event its final-mix callback signals, so without them it never starts. wut leaves the callback's argument untyped; its layout is the one the game's callback reads: a pointer to the channels' pointers at +0, the channel count at +4, the samples a channel at +6. The mix goes to the host's audio (`set_audio_sink`; the settings' TV sound "mono" folds it to one channel). The voices' state and offsets are written back to their `AXVoice` structures, where a program reads them.

The aux buses with their callbacks and the voices' filters (low-pass, biquad) are in, but this game hasn't been seen using them: a run with `QILIN_AX_LOG=1` (2026-11-25: the title, the prologue's start and two minutes walking on Outset) registered no aux callback and turned on no filter, and only its music streams play through AX voices. Link's voice, the effects and, it seems, their reverb are mixed by the game's own sound engine inside its final-mix callback. `QILIN_AX_LOG` logs any aux callback, return volume or filter the game sets, should a later scene use them. Not yet, each logged once when the game first asks: the GamePad's own mix and virtual surround, and the Wii Remote's speaker (there is none). With no sound device the window's build stops at start, as the other recomps do (`SDL_AUDIODRIVER=dummy` runs it silent).

`QILIN_TIME_SCALE=<s>` runs the guest's clock at s times real time, for seeing how the game behaves when its frames take longer or shorter (a debugging aid).

### Memory

| Range | What |
|---|---|
| `0x01000000`–`0x01FF0000` | the runtime's own guest memory: the main thread's `OSThread` and stack, the system threads' stacks, `OSAllocFromSystem`'s heap (4 MB) |
| `0x01FF0000`–`0x01FF8000` | addresses that call native functions (the default heap's allocator, which coreinit hands a program through variables) |
| `0x02000000`– | the program's code, as linked; its function imports after it |
| MEM2, from 64 KB below the program's data to `0x50000000` | the program's data, as linked, and the default heap (`OSGetMemBound(OS_MEM2)`) |
| `0xE0000000`, 40 MB | the foreground bucket |
| `0xF4000000`, 32 MB (64 MB for the game's build: widescreen, `graphics.md`) | MEM1 |

The console's loader allocates a program's data from the default heap. Here the data stays at its linked address (no relocation is applied) and is taken out of whichever heap covers it, so the heap never hands it out. A program that exports `__preinit_user` makes its own heaps there (it is called with the three base heap handles to fill in); otherwise the runtime makes Cafe OS's defaults: an expanded heap over MEM2 and frame heaps over MEM1 and the foreground bucket.

The heaps are native: their bookkeeping is on the host, but each lives in the guest memory it was given, with a header of Cafe OS's size and the fields a program might read (tag, data start and end, flags), and each block of an expanded heap is preceded by a block header's worth of space. So the sizes a program sees free come out as the console's would, to within those headers. Frame heaps record their states in their own memory (16 bytes each), as on the console. Variables a program imports (`MEMAllocFromDefaultHeap` and its siblings) are written where the program reads them, the import's own slot; one with no value stops the program before it starts. The lifted code takes each imported variable's address from the runtime (`rt::import_address`, from the `lis`/`addi` pair or the load's displacement its relocation marks), so a variable too big for its 8-byte slot (the Green Hills C library's `_iob`, an array) can be given room of its own (`rt::provide_data_at`), and every reference follows it.

The cache operations change nothing a program can see (the host's memory is coherent, and the GPU's work will read and write guest memory itself), except `DCZeroRange`, which zeroes.

### Threads

Each guest thread is a host thread with a 16 MB stack (lifted code nests as deeply as the guest's). Each of the three guest cores is a token: a thread runs guest code only while it holds a core its affinity allows; waiting, sleeping and yielding give it up, to the highest-priority ready thread that may take it (the longest waiting among equals). A thread of higher priority made ready on a busy core takes it at that core's next switch point: before and after every call into Cafe OS, and at the back edge of every poll loop. So the rules a program can see hold: two threads that share a core never run at once, a better thread resumed or woken on the caller's core runs before the call returns, and a thread with interrupts disabled is not preempted. Not modelled: preemption inside a program's own code between those points, run quanta, and priority inheritance through mutexes.

- Threads start with GQR2-5 holding the fast-cast formats (u8, u16, s8, s16, unscaled: `kernel::init_context`), as the game's code expects on threads that never set them (its cloth simulation reads 16-bit angles through GQR3); **unconfirmed** on a console.
- Threads: create (suspended), resume, suspend (itself, or one not yet started), join, detach, exit (unwinding the guest's stack), priority, affinity (also on a thread object not yet created, as the game does: only its attribute byte changes, and `OSCreateThread`'s attributes decide), names, the 16 thread-specific values, the cleanup callback (on the thread, as it ends) and the deallocator (after it ends, on a stack of the runtime's since it may free the thread's own; joiners are woken after it). The `OSThread` gets its tags, state, attributes, priority, stack bounds, entry and exit value as Cafe OS lays them out.
- Mutexes and fast mutexes (recursive, owner-checked), condition variables (`OSSignalCond` wakes every waiter), events (manual and automatic), semaphores, message queues (in the guest's own array), spin locks (the uninterruptible kind disables interrupts while held).
- Alarms: one-shot and periodic, cancelled singly or by group, waited for. A periodic alarm's next firing counts from when the last was due, not from when it ran, so it doesn't drift; periods missed altogether (a host too slow) are skipped, not bunched. On Windows the runtime asks for the 1 ms timer (`timeBeginPeriod`), without which timed waits wake on a 15.6 ms tick. A host timer thread watches the deadlines; each core has a handler thread of the runtime's at a priority above any a program can give, which runs the callback at that core's next switch point.
- **The hang report**: when every guest thread waits and nothing outside the guest (a timed wait, a sleep, an alarm) will wake one, the program would hang on the console; the runtime stops instead, listing each thread and what it waits for.
- Unconfirmed: the timeout of `OSWaitEventWithTimeout` and `OSTryAcquireSpinLockWithTimeout` is taken as nanoseconds.

| Library | Provided |
|---|---|
| `vpad` | `VPADRead`, the touch calibration (get, set, calibrated points), rumble, the screen mode, and the power and TV-menu buttons (there are none) |
| `coreinit` | debug output (`OSReport`, `OSVReport`, `OSPanic`, `OSFatal`), clocks (`OSGetTime`, `OSGetSystemTime`, `OSGetTick`, `OSGetSystemTick`; 62,156,250 Hz, a quarter of the 248.625 MHz bus clock; the calendar from 2000), 32 thread functions, 44 for synchronisation, 10 for alarms, 55 for memory, heaps and caches (each file's table lists them) |

## Checks

All in CI on the six configurations:

- `qilin_program_hello`, `qilin_program_missing`: a hand-assembled program, lifted, built and run as the game is; it prints through `OSReport` and returns 7, or stops naming the function nothing provides.
- `qilin_cprog_threads`: a C program compiled for the 750 (`tools/testprog`) checking the scheduling rules above (a better thread resumed on the caller's core runs before the resume returns, a worse one only once the caller waits, equal priorities take turns only by yielding, interrupts off holds a better thread back), mutexes, `lwarx`/`stwcx.` and fast mutexes across three cores (9,000, 60,000 and 6,000 increments with none lost), condition variables, both kinds of event, semaphores, message queues, thread-specific values, cleanup and deallocator callbacks, one-shot and periodic alarms, sleeping. Run 200 times here, and 100 times pinned to a single host CPU, with no failure.
- `qilin_cprog_heaps`: the address map, the program's data, the default heap's functions, expanded heaps (head and tail, alignment, merging, resizing, zeroing), frame heaps (states), unit heaps, the system allocator, the cache operations.
- `qilin_cprog_preinit`: a program that makes its own heaps in `__preinit_user`, with its data kept out of them.
- `qilin_cprog_hang`: a program that would hang must be stopped with the report.
- `qilin_cprog_fs_folder`, `qilin_cprog_fs_wua`: the file system on a small test title (`windwaker/tests/fs-title` with the program as its `code/`), once as a dump's folder and once packed as a `.wua` by `pack_wua` (ours, for the tests: every block stored uncompressed, which the format allows). Names in any case, reading across the archive's 64 KiB blocks, positions, folders listed, writing refused on the title's volumes; writing, appending, renaming and removing in the save folder, current folders; both ways of being told an asynchronous call's result.
- `qilin_cprog_fs_*` also check `nn_save`: an account's folder, the common one, the paths as the file system sees them, an asynchronous open.
- `qilin_cprog_dynload`: libraries by name in any spelling, an unknown one not found, a function the program doesn't import called through its pointer, a variable found being the program's own, one the runtime lacks still found, the allocators. `qilin_cprog_dynmissing`: calling that last one stops the program naming it.
- `qilin_cprog_ax`: two voices, PCM at twice the pitch ending on its own and ADPCM looping, and the frame callback every 3 ms (about 66 in 200 ms).
- `qilin_cprog_procui`: a main loop in the foreground until closed, then told it is exiting, its exit callbacks run once in priority order.
- `windwaker_format_test`: the formatter's argument passing.

The C programs are committed as RPX files (`windwaker/tests/programs/`) beside their sources; CI rebuilds them with a pinned zig and fails if they differ. They are built by our own ELF-to-RPX converter (`tools/testprog/build.py`): code at `0x02000000` with the function imports right after it, so a call reaches its import directly, and the data imports after the data.

## Next

In the order the game will ask for them (each stop names the next): the rest of the start-up code's needs (thread-local storage for the Green Hills compiler's runtime, and whatever the first run names), then `gx2` and `sndcore2`. The design decisions are in `roadmap-and-design-targets.md`.

## Patches (changes to the game's own code)

`recomp/src/patches.cpp` holds instruction patches, applied to the executable's image as the tools load it (so the analysis and the lifted code both see them): each names the build (the RPX's SHA-256), the address, the word it expects there (a mismatch stops the tools, naming the patch) and the word it puts in. Only for behaviour the owner chose that the game doesn't offer as a setting:

- **No dynamic resolution** (the owner, 2026-11-22: "I don't want ANY dynamic resolution"). The game's 3D layers have a dynamic-resolution flag (+0x1670), set at the layer's set-up (`fn_02729D64`, `li r0,1` at 0x02729E64); with it set, each frame (`fn_0272AA80`) compares the layer's measured GPU time with two limits and moves between 1920x1080 and 1280x720 (and the title started at the smaller size). The patch makes it `li r0,0`: the layers are 1920x1080 always, the console's native resolution (the title's light buffers 960x540, as Cemu's resolution pack has them). Found by tracing the 1280x720 render targets back to the floats at the layer's +0x738.
