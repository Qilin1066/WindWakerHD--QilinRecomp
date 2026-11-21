// coreinit: Cafe OS's core library. What is here so far: the debug output
// (OSReport and its relatives, the ways a program reports that it is giving
// up) and the clocks.
#include <chrono>
#include <cstdlib>
#include <string>

#include "cafe.hpp"
#include "guest_format.hpp"
#include "kernel.hpp"

namespace windwaker {

using namespace qilin;

namespace {

ReportSink g_sink = nullptr;

void report(const std::string& text) {
    if (g_sink) return g_sink(text.c_str());
    // The log adds the newline a report usually ends with.
    std::string line = text;
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    rt::log("[game] %s", line.c_str());
}

// void OSReport(const char* format, ...)
void OSReport(rt::Cpu& c) {
    GuestArgs args = GuestArgs::from_call(c, 4);
    report(guest_format(c, c.r[3], args));
}
// void OSVReport(const char* format, va_list args)
void OSVReport(rt::Cpu& c) {
    GuestArgs args = GuestArgs::from_va_list(c, c.r[4]);
    report(guest_format(c, c.r[3], args));
}
// void OSPanic(const char* file, int line, const char* format, ...): the program gives up.
void OSPanic(rt::Cpu& c) {
    GuestArgs args = GuestArgs::from_call(c, 6);
    const std::string text = guest_format(c, c.r[5], args);
    const std::string file = c.r[3] ? guest_string(c, c.r[3]) : std::string("?");
    rt::fatal(&c, "the game panicked (OSPanic) at %s:%d: %s", file.c_str(), static_cast<int>(c.r[4]), text.c_str());
}
// void OSFatal(const char* message): the console's error screen.
void OSFatal(rt::Cpu& c) {
    const std::string text = c.r[3] ? guest_string(c, c.r[3]) : std::string("?");
    rt::fatal(&c, "the game stopped itself (OSFatal): %s", text.c_str());
}

const std::chrono::steady_clock::time_point g_boot = std::chrono::steady_clock::now();

}  // namespace

// Timer ticks since the program started.
uint64_t system_ticks() {
    // QILIN_TIME_SCALE=<s> runs the guest's clock at s times real time (a
    // debugging aid: how the game behaves when frames take longer or
    // shorter than they do).
    static const double scale = [] {
        const char* e = std::getenv("QILIN_TIME_SCALE");
        return e ? std::atof(e) : 1.0;
    }();
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - g_boot).count();
    if (scale != 1.0) ns = static_cast<decltype(ns)>(static_cast<double>(ns) * scale);
    const uint64_t n = static_cast<uint64_t>(ns);
    // ticks = ns * kTimerHz / 1e9, without overflowing 64 bits.
    return n / 1'000'000'000 * kTimerHz + n % 1'000'000'000 * kTimerHz / 1'000'000'000;
}

// Timer ticks since the console's epoch, 2000-01-01 00:00:00.
uint64_t calendar_ticks() {
    using namespace std::chrono;
    static const int64_t at_boot_ms = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count() -
                                      946'684'800'000;  // 1970 to 2000
    static const uint64_t base =
        static_cast<uint64_t>(at_boot_ms) / 1000 * kTimerHz + static_cast<uint64_t>(at_boot_ms) % 1000 * kTimerHz / 1000;
    return base + system_ticks();  // steady from then on: the game's clock never jumps
}

namespace {

// OSTick OSGetSystemTick(void); OSTime OSGetSystemTime(void): since start-up.
void OSGetSystemTick(rt::Cpu& c) { c.r[3] = static_cast<uint32_t>(system_ticks()); }
void OSGetSystemTime(rt::Cpu& c) { return_u64(c, system_ticks()); }
// OSTick OSGetTick(void); OSTime OSGetTime(void): since 2000.
void OSGetTick(rt::Cpu& c) { c.r[3] = static_cast<uint32_t>(calendar_ticks()); }
void OSGetTime(rt::Cpu& c) { return_u64(c, calendar_ticks()); }

const rt::NativeEntry kCoreinit[] = {
    {"coreinit", "OSReport", OSReport},
    {"coreinit", "OSVReport", OSVReport},
    {"coreinit", "OSPanic", OSPanic},
    {"coreinit", "OSFatal", OSFatal},
    {"coreinit", "OSGetSystemTick", OSGetSystemTick},
    {"coreinit", "OSGetSystemTime", OSGetSystemTime},
    {"coreinit", "OSGetTick", OSGetTick},
    {"coreinit", "OSGetTime", OSGetTime},
};

}  // namespace

void set_report_sink(ReportSink sink) { g_sink = sink; }

namespace {
std::string g_language = "english";
}
const std::string& console_language() { return g_language; }
void set_console_language(const std::string& language) { g_language = language; }

void provide_cafe() {
    rt::provide(kCoreinit);
    kernel::provide_threads();
    provide_sync();
    provide_alarms();
    provide_memory();
    provide_vpad();
    provide_fs();
    provide_dynload();
    provide_procui();
    provide_crt();
    provide_offline();
    provide_gx2();
    provide_ax();
}

}  // namespace windwaker
