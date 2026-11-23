// For a sampling profiler: which lifted function a host instruction pointer
// is in. (Apart from system.hpp, which the lifted code includes, so that a
// change here doesn't recompile the game.)
#pragma once

#include <cstdint>

namespace qilin::rt {

// The lifted function whose host code holds `pc` (a sampled thread's
// instruction pointer): its guest address, or 0 if `pc` isn't in one.
uint32_t function_at_host(uintptr_t pc);

}  // namespace qilin::rt
