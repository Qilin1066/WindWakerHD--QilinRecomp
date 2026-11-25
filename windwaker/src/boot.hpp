// Putting the program in memory and starting it, as Cafe OS's loader does.
#pragma once

#include <cstdint>

#include "memory.hpp"
#include "qilin/rt/system.hpp"
#include "rpx.hpp"

namespace windwaker {

struct Loaded {
    uint32_t entry = 0;
    uint32_t preinit = 0;             // the program's __preinit_user, if it exports one
    uint32_t data_lo = 0, data_hi = 0; // its data and BSS
    uint32_t stack_size = 0;          // the main thread's
    uint32_t sda = 0, sda2 = 0;       // the small-data bases (r13, r2)
    Layout layout;
};

// Copies the executable's sections to their linked addresses (so none of its
// relocations needs applying), backs its import slots, and lays out the
// memory around it. rt::init must have run.
// mem1_size: MEM1's size (0: the console's 32 MB).
Loaded load_program(const qilin::Rpx& rpx, uint32_t mem1_size = 0);

// On this host thread, as the main guest thread: the heaps (the program's
// __preinit_user, or the system's defaults), then the program from its entry
// point to its return. Returns what it left in r3, or what it gave
// OSExitThread.
uint32_t run_program(const Loaded& loaded);

}  // namespace windwaker
