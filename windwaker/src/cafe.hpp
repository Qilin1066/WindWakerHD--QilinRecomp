// The native Cafe OS: every function the game imports is provided here, by
// library and name. What isn't provided yet stops the game when it is called,
// naming itself (qilin::rt::fatal): nothing is stubbed to return a guess.
#pragma once

#include <cstdint>

#include "qilin/rt/system.hpp"

namespace windwaker {

// The system timer: a quarter of the bus clock (248.625 MHz).
inline constexpr uint64_t kTimerHz = 248'625'000 / 4;

// Registers every native function written so far with the runtime.
void provide_cafe();

// Where OSReport and its relatives print, a line at a time (the console's
// debug output). Default: the runtime's log.
using ReportSink = void (*)(const char* text);
void set_report_sink(ReportSink sink);

// A 64-bit result: r3 holds the high word, r4 the low.
inline void return_u64(qilin::rt::Cpu& c, uint64_t v) {
    c.r[3] = static_cast<uint32_t>(v >> 32);
    c.r[4] = static_cast<uint32_t>(v);
}

}  // namespace windwaker
