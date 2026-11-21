// What coreinit gives a program compiled with Green Hills beyond the Cafe OS
// calls: its C library's variables and locks, exit; and coreinit's small
// calls that fit nowhere else (system information, the calendar, the user
// settings, rendezvous, thread queues, the debugger, dimming).
//
// Some layouts here are the runtime's own guesses where the game only passes
// a value back to coreinit (the C library's locks); each guess is named where
// it's made. Names and structure layouts are from wut's headers (zlib licence).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <string>

#include "cafe.hpp"
#include "kernel.hpp"
#include "qilin/rt/system.hpp"

namespace windwaker {

using namespace qilin;

namespace {

// ---------------------------------------------------------------- calling our own natives

// Runs one of the runtime's own native functions (OSLockMutex, say) from
// another, with `arg` in r3, leaving the caller's registers as they were.
uint32_t call_native(rt::Cpu& c, const char* name, uint32_t arg) {
    const rt::Native fn = rt::find_native("coreinit", name);
    if (!fn) rt::fatal(&c, "crt: the runtime has no %s", name);
    uint32_t saved[10];
    std::memcpy(saved, &c.r[3], sizeof saved);
    const uint32_t lr = c.lr;
    c.r[3] = arg;
    fn(c);
    const uint32_t result = c.r[3];
    std::memcpy(&c.r[3], saved, sizeof saved);
    c.lr = lr;
    return result;
}

constexpr uint32_t kMutexSize = 0x2C;  // OSMutex

uint32_t new_mutex(rt::Cpu& c) {
    const uint32_t m = kernel::system_alloc(kMutexSize, 8);
    call_native(c, "OSInitMutex", m);
    return m;
}

// ---------------------------------------------------------------- the C library

// The C library's FILE table (`_iob`): the game indexes it 16 bytes a FILE
// (stdout at +16), and walks __gh_FOPEN_MAX of them. Both numbers are the
// runtime's: the size from the game's own references, the count chosen. The
// FILEs start zeroed (unused).
constexpr uint32_t kFileSize = 16, kFopenMax = 20;

std::mutex g_mutex;
uint32_t g_global_lock = 0;  // __ghsLock's
uint32_t g_files_lock = 0;   // every FILE's lock: one, held recursively
std::once_flag g_locks_made;

void make_locks(rt::Cpu& c) {
    std::call_once(g_locks_made, [&] {
        g_global_lock = new_mutex(c);
        g_files_lock = new_mutex(c);
    });
}

// void __ghsLock(void), __ghsUnlock(void): the C library's own lock.
void __ghsLock(rt::Cpu& c) {
    make_locks(c);
    call_native(c, "OSLockMutex", g_global_lock);
}
void __ghsUnlock(rt::Cpu& c) {
    make_locks(c);
    call_native(c, "OSUnlockMutex", g_global_lock);
}

// void __ghs_mtx_init(void* mtx): a lock for the program, its handle kept in
// the word at `mtx` (the runtime's choice: the program only hands it back).
void __ghs_mtx_init(rt::Cpu& c) {
    const uint32_t at = c.r[3];
    rt::poke32(at, new_mutex(c));
}
void __ghs_mtx_dst(rt::Cpu& c) { rt::poke32(c.r[3], 0); }  // the mutex's memory is the system's: left
void __ghs_mtx_lock(rt::Cpu& c) {
    const uint32_t m = rt::peek32(c.r[3]);
    if (!m) rt::fatal(&c, "__ghs_mtx_lock on a lock __ghs_mtx_init didn't make (%08X)", c.r[3]);
    call_native(c, "OSLockMutex", m);
}
void __ghs_mtx_unlock(rt::Cpu& c) {
    const uint32_t m = rt::peek32(c.r[3]);
    if (!m) rt::fatal(&c, "__ghs_mtx_unlock on a lock __ghs_mtx_init didn't make (%08X)", c.r[3]);
    call_native(c, "OSUnlockMutex", m);
}

// The FILE locks: __ghs_flock_ptr(FILE*) gives a lock's address for a FILE,
// __ghs_flock_file and __ghs_funlock_file take and drop it,
// __ghs_flock_destroy ends it. One lock serves every FILE (the runtime's
// choice: coarser, never wrong), so the address is a token.
void __ghs_flock_ptr(rt::Cpu& c) {
    make_locks(c);
    c.r[3] = g_files_lock;
}
void __ghs_flock_file(rt::Cpu& c) {
    make_locks(c);
    call_native(c, "OSLockMutex", g_files_lock);
}
void __ghs_funlock_file(rt::Cpu& c) {
    make_locks(c);
    call_native(c, "OSUnlockMutex", g_files_lock);
}
void __ghs_flock_destroy(rt::Cpu&) {}

// void __gh_set_errno(int): kept per thread; nothing here reads it back (the
// library's errno is the program's own).
thread_local uint32_t t_errno = 0;
void __gh_set_errno(rt::Cpu& c) { t_errno = c.r[3]; }

// void exit(int), _Exit(int): the program ends there.
void exit_program(rt::Cpu& c) {
    rt::log("the program called exit(%d)", static_cast<int32_t>(c.r[3]));
    std::fflush(nullptr);
    std::_Exit(static_cast<int>(c.r[3] & 0xFF));
}

void OSBlockThreadsOnExit(rt::Cpu&) {}

// ---------------------------------------------------------------- system information

// OSSystemInfo* OSGetSystemInfo(void): bus and core clocks, the base time.
uint32_t g_system_info = 0;
void OSGetSystemInfo(rt::Cpu& c) {
    {
        const std::lock_guard g(g_mutex);
        if (!g_system_info) {
            g_system_info = kernel::system_alloc(0x20, 8);
            rt::poke32(g_system_info + 0x0, 248'625'000);    // bus
            rt::poke32(g_system_info + 0x4, 1'243'125'000);  // core
            rt::poke32(g_system_info + 0x8, 0);              // baseTime: the calendar starts at 2000 here
            rt::poke32(g_system_info + 0xC, 0);
        }
    }
    c.r[3] = g_system_info;
}

std::atomic<bool> g_home_menu{true};
// BOOL OSEnableHomeButtonMenu(BOOL): there is no HOME Menu here; kept and given back.
void OSEnableHomeButtonMenu(rt::Cpu& c) {
    g_home_menu = c.r[3] != 0;
    c.r[3] = 1;
}

void OSIsDebuggerPresent(rt::Cpu& c) { c.r[3] = 0; }
void OSIsDebuggerInitialized(rt::Cpu& c) { c.r[3] = 0; }

// OSExceptionCallbackFn OSSetExceptionCallback(OSExceptionType, fn): kept, and
// never called (a fault in the lifted code stops the runtime with its report).
std::map<uint32_t, uint32_t> g_exception_callbacks;
void OSSetExceptionCallback(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    uint32_t& slot = g_exception_callbacks[c.r[3]];
    const uint32_t previous = slot;
    slot = c.r[4];
    c.r[3] = previous;
}

// void OSConsoleWrite(const char*, uint32_t)
void OSConsoleWrite(rt::Cpu& c) {
    const uint32_t at = c.r[3], n = std::min<uint32_t>(c.r[4], 4096);
    if (!rt::mapped(at, n)) rt::fatal(&c, "OSConsoleWrite of %u bytes at %08X, which isn't memory", c.r[4], at);
    std::string s(reinterpret_cast<const char*>(rt::guest_ptr(at)), n);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    rt::log("[game] %s", s.c_str());
}

// BOOL OSIsAddressRangeDCValid(void*, uint32_t)
void OSIsAddressRangeDCValid(rt::Cpu& c) { c.r[3] = rt::mapped(c.r[3], std::max<uint32_t>(c.r[4], 1)) ? 1 : 0; }

// BOOL OSGetSharedData(OSSharedDataType, uint32_t, void**, uint32_t*): the
// system's fonts, from the console's own system files, which a copy of the
// game doesn't include. Not there: false, which the console also answers
// for a type it hasn't got. (Named in the log: the game's text may need them.)
void OSGetSharedData(rt::Cpu& c) {
    rt::log("OSGetSharedData(%u): the system's fonts aren't available here", c.r[3]);
    if (c.r[5]) rt::poke32(c.r[5], 0);
    if (c.r[6]) rt::poke32(c.r[6], 0);
    c.r[3] = 0;
}

// int32_t ENVGetEnvironmentVariable(const char*, char*, uint32_t): none are set.
void ENVGetEnvironmentVariable(rt::Cpu& c) {
    if (c.r[4] && c.r[5]) rt::poke8(c.r[4], 0);
    c.r[3] = static_cast<uint32_t>(-1);
}

// IMError IMEnableDim(void), IMDisableDim(void), IMIsDimEnabled(BOOL*): the
// screen dims after a while untouched on the console; never here.
void IMEnableDim(rt::Cpu& c) { c.r[3] = 0; }
void IMDisableDim(rt::Cpu& c) { c.r[3] = 0; }
void IMIsDimEnabled(rt::Cpu& c) {
    if (c.r[3]) rt::poke32(c.r[3], 0);
    c.r[3] = 0;
}

// int32_t FSGetLastErrorCodeForViewer(FSClient*): the code the console's
// error screen would show; no file error here goes unreported otherwise.
void FSGetLastErrorCodeForViewer(rt::Cpu& c) { c.r[3] = 0; }

// ---------------------------------------------------------------- the calendar

// void OSTicksToCalendarTime(OSTime, OSCalendarTime*): ticks since 2000-01-01.
void OSTicksToCalendarTime(rt::Cpu& c) {
    const int64_t ticks = static_cast<int64_t>((uint64_t{c.r[3]} << 32) | c.r[4]);
    const uint32_t out = c.r[5];
    const int64_t hz = static_cast<int64_t>(kTimerHz);
    int64_t seconds = ticks / hz, rest = ticks % hz;
    if (rest < 0) rest += hz, --seconds;
    int64_t days = seconds / 86400, in_day = seconds % 86400;
    if (in_day < 0) in_day += 86400, --days;
    // Days since 2000-01-01 to a civil date (H. Hinnant's algorithm), from 0000-03-01.
    const int64_t z = days + 730425;  // 2000-01-01 is day 730425 from 0000-03-01
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    const int64_t mday = doy - (153 * mp + 2) / 5 + 1;
    const int64_t mon = mp < 10 ? mp + 2 : mp - 10;  // 0-11
    const int64_t year = yoe + era * 400 + (mon < 2 ? 1 : 0);
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    static constexpr int kBefore[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    const int64_t yday = kBefore[mon] + mday - 1 + (leap && mon > 1 ? 1 : 0);
    const int64_t wday = ((days % 7) + 7 + 6) % 7;  // 2000-01-01 was a Saturday
    const int64_t usec = rest * 1'000'000 / hz;
    const int32_t fields[10] = {static_cast<int32_t>(in_day % 60), static_cast<int32_t>(in_day / 60 % 60),
                                static_cast<int32_t>(in_day / 3600), static_cast<int32_t>(mday), static_cast<int32_t>(mon),
                                static_cast<int32_t>(year), static_cast<int32_t>(wday), static_cast<int32_t>(yday),
                                static_cast<int32_t>(usec / 1000), static_cast<int32_t>(usec % 1000)};
    for (int i = 0; i < 10; ++i) rt::poke32(out + 4 * i, static_cast<uint32_t>(fields[i]));
}

// ---------------------------------------------------------------- rendezvous

// OSRendezvous: a word a core for each core that has arrived. Waiting polls,
// sleeping briefly between looks (the cores meet once, at start-up).
void OSInitRendezvous(rt::Cpu& c) { std::memset(rt::guest_ptr(c.r[3]), 0, 16); }
void OSWaitRendezvous(rt::Cpu& c) {
    const uint32_t at = c.r[3], mask = c.r[4];
    const int core = kernel::core_of(kernel::current());
    if (core < 0 || core > 2) rt::fatal(&c, "OSWaitRendezvous from a thread holding no core");
    rt::poke32(at + 4 * static_cast<uint32_t>(core), 1);
    for (;;) {
        bool all = true;
        for (uint32_t k = 0; k < 3; ++k)
            if ((mask & (1u << k)) && !rt::peek32(at + 4 * k)) all = false;
        if (all) break;
        // A short sleep, not a yield: the others may be of a lower priority.
        kernel::sleep_until(kernel::Clock::now() + std::chrono::microseconds(100));
    }
    c.r[3] = 1;
}

// ---------------------------------------------------------------- thread queues

// OSThreadQueue: OSSleepThread waits on it until OSWakeupThread wakes every
// thread waiting there. The guest structure is zeroed and kept as it is; the
// waiting happens on the runtime's queue for its address.
std::map<uint32_t, kernel::WaitQueue> g_queues;
void OSInitThreadQueue(rt::Cpu& c) { std::memset(rt::guest_ptr(c.r[3]), 0, 16); }
void OSInitThreadQueueEx(rt::Cpu& c) {
    std::memset(rt::guest_ptr(c.r[3]), 0, 16);
    rt::poke32(c.r[3] + 8, c.r[4]);
}
void OSSleepThread(rt::Cpu& c) {
    auto lk = kernel::lock();
    kernel::wait(lk, g_queues[c.r[3]], "OSSleepThread", c.r[3]);
}
void OSWakeupThread(rt::Cpu& c) {
    auto lk = kernel::lock();
    kernel::wake_all(g_queues[c.r[3]]);
}

// ---------------------------------------------------------------- the user settings (UC)

// UCHandle UCOpen(void), UCError UCClose(UCHandle), UCError
// UCReadSysConfig(UCHandle, uint32_t count, UCSysConfig*): the console's
// settings by name. Those the game asks for that the runtime knows are
// answered from the settings file; any other stops the program, naming it.
constexpr int32_t kUcOk = 0, kUcInvalidType = -0x200006;
constexpr uint32_t kUcByte = 1, kUcShort = 2, kUcInt = 3, kUcSignedInt = 4;
constexpr uint32_t kUcEntry = 0x54;

void UCOpen(rt::Cpu& c) { c.r[3] = 1; }
void UCClose(rt::Cpu& c) { c.r[3] = kUcOk; }

uint32_t language_code() {
    const std::string& l = console_language();
    if (l == "french") return 2;
    if (l == "german") return 3;
    if (l == "italian") return 4;
    if (l == "spanish") return 5;
    return 1;  // english
}

std::optional<uint32_t> setting(const std::string& name) {
    if (name == "cafe.language") return language_code();
    if (name == "cafe.cntry_reg") return 110;  // the United Kingdom (the European release's)
    if (name == "cafe.initial_launch") return 255;  // set up long ago
    if (name == "cafe.eco") return 0;
    if (name == "cafe.version") return 0;
    if (name == "parent.enable") return 0;  // no parental controls
    if (name == "p_acct1.network_launcher" || name.starts_with("p_acct")) return 0;
    return std::nullopt;
}

void UCReadSysConfig(rt::Cpu& c) {
    const uint32_t count = c.r[4], at = c.r[5];
    int32_t result = kUcOk;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t e = at + kUcEntry * i;
        char name[65] = {};
        std::memcpy(name, rt::guest_ptr(e), 64);
        const auto v = setting(name);
        if (!v) rt::fatal(&c, "UCReadSysConfig(\"%s\"): a console setting the runtime doesn't know yet", name);
        const uint32_t type = rt::peek32(e + 0x44), size = rt::peek32(e + 0x4C), data = rt::peek32(e + 0x50);
        int32_t error = kUcOk;
        switch (type) {
        case kUcByte: if (size >= 1) rt::poke8(data, static_cast<uint8_t>(*v)); break;
        case kUcShort: if (size >= 2) rt::poke16(data, static_cast<uint16_t>(*v)); break;
        case kUcInt: case kUcSignedInt: if (size >= 4) rt::poke32(data, *v); break;
        default: error = kUcInvalidType; break;
        }
        rt::poke32(e + 0x48, static_cast<uint32_t>(error));
        if (error) result = error;
    }
    c.r[3] = static_cast<uint32_t>(result);
}

const rt::NativeEntry kCrt[] = {
    {"coreinit", "__ghsLock", __ghsLock},
    {"coreinit", "__ghsUnlock", __ghsUnlock},
    {"coreinit", "__ghs_mtx_init", __ghs_mtx_init},
    {"coreinit", "__ghs_mtx_dst", __ghs_mtx_dst},
    {"coreinit", "__ghs_mtx_lock", __ghs_mtx_lock},
    {"coreinit", "__ghs_mtx_unlock", __ghs_mtx_unlock},
    {"coreinit", "__ghs_flock_ptr", __ghs_flock_ptr},
    {"coreinit", "__ghs_flock_file", __ghs_flock_file},
    {"coreinit", "__ghs_funlock_file", __ghs_funlock_file},
    {"coreinit", "__ghs_flock_destroy", __ghs_flock_destroy},
    {"coreinit", "__gh_set_errno", __gh_set_errno},
    {"coreinit", "exit", exit_program},
    {"coreinit", "_Exit", exit_program},
    {"coreinit", "OSBlockThreadsOnExit", OSBlockThreadsOnExit},
    {"coreinit", "OSGetSystemInfo", OSGetSystemInfo},
    {"coreinit", "OSEnableHomeButtonMenu", OSEnableHomeButtonMenu},
    {"coreinit", "OSIsDebuggerPresent", OSIsDebuggerPresent},
    {"coreinit", "OSIsDebuggerInitialized", OSIsDebuggerInitialized},
    {"coreinit", "OSSetExceptionCallback", OSSetExceptionCallback},
    {"coreinit", "OSConsoleWrite", OSConsoleWrite},
    {"coreinit", "OSIsAddressRangeDCValid", OSIsAddressRangeDCValid},
    {"coreinit", "OSGetSharedData", OSGetSharedData},
    {"coreinit", "ENVGetEnvironmentVariable", ENVGetEnvironmentVariable},
    {"coreinit", "IMEnableDim", IMEnableDim},
    {"coreinit", "IMDisableDim", IMDisableDim},
    {"coreinit", "IMIsDimEnabled", IMIsDimEnabled},
    {"coreinit", "FSGetLastErrorCodeForViewer", FSGetLastErrorCodeForViewer},
    {"coreinit", "OSTicksToCalendarTime", OSTicksToCalendarTime},
    {"coreinit", "OSInitRendezvous", OSInitRendezvous},
    {"coreinit", "OSWaitRendezvous", OSWaitRendezvous},
    {"coreinit", "OSInitThreadQueue", OSInitThreadQueue},
    {"coreinit", "OSInitThreadQueueEx", OSInitThreadQueueEx},
    {"coreinit", "OSSleepThread", OSSleepThread},
    {"coreinit", "OSWakeupThread", OSWakeupThread},
    {"coreinit", "UCOpen", UCOpen},
    {"coreinit", "UCClose", UCClose},
    {"coreinit", "UCReadSysConfig", UCReadSysConfig},
};

}  // namespace

void provide_crt() {
    rt::provide(kCrt);
    // The C library's variables: the FILE table with room of its own, and
    // the rest in their slots.
    const uint32_t iob = kernel::system_alloc(kFileSize * kFopenMax, 8);
    std::memset(rt::guest_ptr(iob), 0, kFileSize * kFopenMax);
    rt::provide_data_at("coreinit", "_iob", iob);
    const uint32_t environment = kernel::system_alloc(8, 8);  // char*[]{nullptr}
    rt::poke32(environment, 0);
    rt::provide_data_u32("coreinit", "environ", environment);
    rt::provide_data_u32("coreinit", "__gh_FOPEN_MAX", kFopenMax);
    for (const char* hook : {"__atexit_cleanup", "__stdio_cleanup", "__cpp_exception_init_ptr", "__cpp_exception_cleanup_ptr"})
        rt::provide_data_u32("coreinit", hook, 0);  // none: the program sets its own
}

}  // namespace windwaker
