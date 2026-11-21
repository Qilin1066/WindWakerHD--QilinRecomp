// The native Cafe OS: every function the game imports is provided here, by
// library and name. What isn't provided yet stops the game when it is called,
// naming itself (qilin::rt::fatal): nothing is stubbed to return a guess.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "qilin/rt/system.hpp"

namespace windwaker {

// The system timer: a quarter of the bus clock (248.625 MHz).
inline constexpr uint64_t kTimerHz = 248'625'000 / 4;

// Registers every native function written so far with the runtime, and the
// values of the data the program imports. Call after the program is loaded.
void provide_cafe();

// The library's parts (each file's table).
void provide_sync();
void provide_alarms();
void provide_memory();
void provide_vpad();
void provide_fs();
void provide_dynload();
void provide_procui();
void provide_crt();
void provide_offline();
void provide_gx2();
void provide_ax();

// Where each swap's two pictures go: for now the colours the television's
// and the GamePad's pictures were cleared to (0xRRGGBBAA), from the game's
// thread. Set by main (the window, or the log for the test programs).
void set_present_sink(void (*sink)(uint32_t tv, uint32_t drc, uint64_t frame));

// Where AX's mix goes: interleaved 16-bit stereo frames at `rate` Hz, from
// the AX thread (the window's build sets the host's audio; without, it's dropped).
void set_audio_sink(void (*sink)(const int16_t* left_right, size_t frames, unsigned rate));

// The console's own language, as the settings choose it (english, french,
// german, spanish, italian): what UCReadSysConfig gives.
const std::string& console_language();
void set_console_language(const std::string& language);

// The clocks, in timer ticks: since start-up, and since 2000-01-01 (OSGetTime's).
uint64_t system_ticks();
uint64_t calendar_ticks();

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
