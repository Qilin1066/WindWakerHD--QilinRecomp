// Putting the program in memory and starting it, as Cafe OS's loader does.
#pragma once

#include <cstdint>

#include "qilin/rt/system.hpp"
#include "rpx.hpp"

namespace windwaker {

struct Loaded {
    uint32_t entry = 0;
    uint32_t stack_low = 0, stack_high = 0;  // the main thread's stack
};

// Copies the executable's sections to their linked addresses (so none of its
// relocations needs applying) and gives the main thread its stack, of the
// size the executable asks for. rt::init must have run.
Loaded load_program(const qilin::Rpx& rpx);

// Runs the program from its entry point on this host thread, to its return.
// Returns what it left in r3.
uint32_t run_program(const qilin::Rpx& rpx, const Loaded& loaded);

}  // namespace windwaker
