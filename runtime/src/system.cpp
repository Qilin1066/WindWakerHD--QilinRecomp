// The guest machine: memory, dispatcher, the registry of native functions, fatal errors.
// Runtime code: no std::format (macOS 10.15, see CMakeLists.txt).
#include "qilin/rt/system.hpp"
#include "qilin/rt/profile.hpp"
#include "qilin/rt/report.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "qilin/rt/memory.hpp"

#if defined(_MSC_VER)
#include <float.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <xmmintrin.h>
#endif

namespace qilin::rt {

namespace {
bool g_fast_fp = false;
}
void set_fast_fp(bool on) { g_fast_fp = on; }
void fast_fp_thread() {
    if (!g_fast_fp) return;
#if defined(_MSC_VER)
    unsigned int was = 0;
    _controlfp_s(&was, _DN_FLUSH, _MCW_DN);
#elif defined(__x86_64__) || defined(__i386__)
    _mm_setcsr(_mm_getcsr() | 0x8040u);  // flush to zero, denormals are zero
#elif defined(__aarch64__)
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    __asm__ volatile("msr fpcr, %0" : : "r"(fpcr | (uint64_t{1} << 24)));  // FZ
#endif
}
namespace {

std::atomic<std::FILE*> g_log_file{nullptr};
thread_local Cpu* tl_cpu = nullptr;
std::string g_log_path;

// One line (or more) to stderr and the log file.
void vemit(const char* format, va_list args) {
    char small[1024];
    va_list again;
    va_copy(again, args);
    const int n = std::vsnprintf(small, sizeof small, format, args);
    std::string big;
    const char* text = small;
    if (n >= static_cast<int>(sizeof small)) {
        big.resize(static_cast<size_t>(n) + 1);
        std::vsnprintf(big.data(), big.size(), format, again);
        text = big.c_str();
    }
    va_end(again);
    if (n < 0) text = format;
    std::fputs(text, stderr);
    if (std::FILE* f = g_log_file.load(std::memory_order_acquire)) std::fputs(text, f);
}
void emit(const char* format, ...) QILIN_PRINTF(1, 2);
void emit(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vemit(format, args);
    va_end(args);
}
void flush_all() {
    std::fflush(stderr);
    if (std::FILE* f = g_log_file.load(std::memory_order_acquire)) std::fflush(f);
}

struct Range {
    uint64_t lo, hi;  // [lo, hi), whole pages
};

struct State {
    GuestMemory memory;
    Program program;
    std::vector<Native> natives;  // one per import; nullptr: not provided
    std::vector<bool> data_provided;  // one per import
    std::vector<NativeEntry> all_natives;  // everything provided, imported or not
    struct Data {
        std::string library, name;
        std::vector<uint8_t> value;
        uint32_t cell = 0;  // where it lives when it isn't imported (0: not made yet)
    };
    std::vector<Data> all_data;
    std::mutex exports_mutex;  // all_data's cells
    std::vector<Range> ranges;    // what map() has backed, sorted, merged
    std::mutex ranges_mutex;
    bool trace = false;           // QILIN_TRACE=1: log every call into a native function; =<text>: those whose
    std::string trace_library;    // library is <text>, or whose name holds it (any case)
};
State* g = nullptr;
std::string g_name = "qilin";

void vreport(Cpu* c, const char* format, va_list args);

const ImportEntry* import_at(uint32_t address) {
    const auto& imp = g->program.imports;
    const auto it = std::lower_bound(imp.begin(), imp.end(), address,
                                     [](const ImportEntry& e, uint32_t a) { return e.address < a; });
    return it != imp.end() && it->address == address ? &*it : nullptr;
}

void on_trap(Cpu& c, uint32_t pc, const char* why) { fatal(&c, "guest trap at %08X: %s", pc, why); }
// An import's thunk: run the native function, or stop and name what's missing.
NativeHook g_before = nullptr, g_after = nullptr;

struct NativeSlot {
    std::atomic<Native> fn{nullptr};
    const char* name = nullptr;
    bool missing = false;  // missing_native_address's: a function the runtime has no code for
};
NativeSlot g_native_slots[(kNativeEnd - kNativeBase) / 8];
std::atomic<uint32_t> g_native_count{0};
std::mutex g_native_mutex;
std::deque<std::string> g_missing_names;  // the names of missing_native_address's slots
// Stands for a function the runtime lacks (never called: the caller stops
// first). The slot's own flag says a function is missing, not this
// function's address: Visual Studio's linker folds identical functions
// together (/OPT:ICF), and an empty body here was the same function as every
// native that does nothing, so those stopped the game as missing.
void missing_native(Cpu& c) { fatal(&c, "a function the runtime has no code for was called (from %08X)", c.lr); }

// Whether QILIN_TRACE's text picks this function (functions found by
// OSDynLoad have a name and no library; one native shared by several
// functions has the first one's name).
bool traced(const char* library, const char* name) {
    const std::string& t = g->trace_library;
    if (t.empty() || t == library) return true;
    const auto lower = [](std::string s) {
        for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return s;
    };
    return name && lower(name).find(lower(t)) != std::string::npos;
}

void call_native_address(Cpu& c, uint32_t address) {
    const uint32_t i = (address - kNativeBase) / 8;
    const Native fn = (address & 7) == 0 && i < g_native_count.load(std::memory_order_acquire)
                          ? g_native_slots[i].fn.load(std::memory_order_acquire)
                          : nullptr;
    if (!fn) fatal(&c, "call to %08X, in the runtime's native range but not one of its functions (from %08X)", address, c.lr);
    if (g_native_slots[i].missing) fatal(&c, "no native code yet for %s, called from %08X", g_native_slots[i].name, c.lr);
    if (g->trace && traced("", g_native_slots[i].name)) [[unlikely]]
        emit("trace: %s (r3=%08X r4=%08X r5=%08X) from %08X\n", g_native_slots[i].name, c.r[3], c.r[4], c.r[5], c.lr);
    if (g_before) g_before(c);
    fn(c);
    if (g_after) g_after(c);
}

}  // namespace

// An import's thunk (table.cpp), by the import's index: on_replaced without
// the search for it.
void call_import(Cpu& c, uint32_t index) {
    const ImportEntry& e = g->program.imports[index];
    const Native fn = g->natives[index];
    if (!fn) [[unlikely]]
        fatal(&c, "no native code yet for %s (%s), called from %08X", e.name, e.library, c.lr);
    if (g->trace && traced(e.library, e.name)) [[unlikely]]
        emit("trace: %s (r3=%08X r4=%08X r5=%08X) from %08X\n", e.name, c.r[3], c.r[4], c.r[5], c.lr);
    if (g_before) g_before(c);
    fn(c);
    if (g_after) g_after(c);
}

namespace {

void on_replaced(Cpu& c, uint32_t f) {
    const ImportEntry* e = import_at(f);
    if (!e) fatal(&c, "%08X was called as an import, and isn't one (from %08X)", f, c.lr);
    const Native fn = g->natives[static_cast<size_t>(e - g->program.imports.data())];
    if (!fn) [[unlikely]]
        fatal(&c, "no native code yet for %s (%s), called from %08X", e->name, e->library, c.lr);
    if (g->trace && traced(e->library, e->name)) [[unlikely]]
        emit("trace: %s (r3=%08X r4=%08X r5=%08X) from %08X\n", e->name, c.r[3], c.r[4], c.r[5], c.lr);
    if (g_before) g_before(c);
    fn(c);
    if (g_after) g_after(c);
}

IdleHook g_idle = nullptr;
void on_idle(Cpu& c) {
    if (g_idle) g_idle(c);
}

const CpuHooks kHooks{call, on_trap, on_replaced, on_idle};  // (indirect calls straight to rt::call)

// The guest's call stack from its back chain: each frame's first word points
// to the caller's frame, whose second word holds the saved LR.
void backtrace(const Cpu& c) {
    emit("  r1=%08X lr=%08X (in %08X) r3=%08X r4=%08X r5=%08X\n", c.r[1], c.lr,
                 function_containing(c.lr), c.r[3], c.r[4], c.r[5]);
    uint32_t sp = c.r[1];
    for (int depth = 0; depth < 48 && mapped(sp, 8); ++depth) {
        const uint32_t back = peek32(sp);
        if (back == 0xFFFFFFFFu || back == 0 || !mapped(back, 8) || back <= sp) break;
        const uint32_t lr = peek32(back + 4);
        emit("  #%-2d %08X (in %08X)\n", depth, lr, function_containing(lr));
        sp = back;
    }
}

void vreport(Cpu* c, const char* format, va_list args) {
    std::string line = g_name + ": ";
    line += format;
    line += '\n';
    vemit(line.c_str(), args);
    if (c && g) backtrace(*c);
    flush_all();
}

}  // namespace

void set_program_name(const char* name) { g_name = name; }

void init(const Program& program) {
    if (g) fatal(nullptr, "init called twice");
    g = new State;
    g->program = program;
    g->natives.assign(program.imports.size(), nullptr);
    g->data_provided.assign(program.imports.size(), false);
    g_import_address_count = 0;
    for (const ImportEntry& e : program.imports) {
        if (!e.data) continue;
        if (g_import_address_count == std::size(g_import_addresses)) fatal(nullptr, "more than %zu imported variables", std::size(g_import_addresses));
        g_import_addresses[g_import_address_count++] = {e.address, e.address};  // its slot, until provided elsewhere
    }
    const char* t = std::getenv("QILIN_TRACE");
    g->trace = t && *t && std::strcmp(t, "0") != 0;
    g->trace_library = g->trace && std::strcmp(t, "1") != 0 ? t : "";
    if (!g->memory.reserve()) fatal(nullptr, "cannot reserve 4 GB of address space for the guest");
    g_guest_base = g->memory.base();
    for (size_t i = 1; i < program.functions.size(); ++i)
        if (program.functions[i - 1].address >= program.functions[i].address) fatal(nullptr, "function table isn't sorted");
    for (size_t i = 1; i < program.imports.size(); ++i)
        if (program.imports[i - 1].address >= program.imports[i].address) fatal(nullptr, "import table isn't sorted");
}

void map(uint32_t address, uint32_t size) {
    if (size == 0) return;
    constexpr uint64_t kPage = 0x10000;  // 64 KiB: a whole number of pages on every host we target
    const uint64_t lo = address & ~(kPage - 1), hi = (uint64_t{address} + size + kPage - 1) & ~(kPage - 1);
    if (hi > 0x100000000ull) fatal(nullptr, "map: %08X + %08X runs past the end of the address space", address, size);
    const std::lock_guard lock(g->ranges_mutex);
    // Back only what isn't backed yet: committing a range again would zero it on some hosts.
    uint64_t at = lo;
    std::vector<Range> add;
    for (const Range& r : g->ranges) {  // sorted, disjoint
        if (r.hi <= at) continue;
        if (r.lo >= hi) break;
        if (r.lo > at) add.push_back({at, r.lo});
        at = r.hi;
    }
    if (at < hi) add.push_back({at, hi});
    for (const Range& r : add) {
        if (!g->memory.commit(static_cast<uint32_t>(r.lo), static_cast<uint32_t>(r.hi - r.lo)))
            fatal(nullptr, "cannot back %llu bytes of guest memory at %08X", static_cast<unsigned long long>(r.hi - r.lo),
                  static_cast<uint32_t>(r.lo));
        g->ranges.push_back(r);
    }
    std::sort(g->ranges.begin(), g->ranges.end(), [](const Range& x, const Range& y) { return x.lo < y.lo; });
}

bool mapped(uint32_t address, uint32_t size) {
    if (!g) return false;
    const std::lock_guard lock(g->ranges_mutex);
    uint64_t at = address;
    const uint64_t end = uint64_t{address} + size;
    for (const Range& r : g->ranges) {  // sorted: adjacent ranges cover a span between them
        if (r.lo <= at && at < r.hi) at = r.hi;
        if (at >= end) return true;
    }
    return at >= end;
}

void provide(std::span<const NativeEntry> natives) {
    const auto& imp = g->program.imports;
    for (const NativeEntry& n : natives) {
        g->all_natives.push_back(n);
        for (size_t i = 0; i < imp.size(); ++i) {
            if (std::strcmp(imp[i].name, n.name) != 0 || std::strcmp(imp[i].library, n.library) != 0) continue;
            if (imp[i].data) fatal(nullptr, "%s (%s) is imported as data, and was provided as a function", n.name, n.library);
            if (g->natives[i]) fatal(nullptr, "%s (%s) is provided twice", n.name, n.library);
            g->natives[i] = n.fn;
        }
    }
}

unsigned unprovided(void (*each)(const ImportEntry&)) {
    unsigned count = 0;
    for (size_t i = 0; i < g->program.imports.size(); ++i) {
        if (g->program.imports[i].data || g->natives[i]) continue;
        ++count;
        if (each) each(g->program.imports[i]);
    }
    return count;
}

void set_idle(IdleHook hook) { g_idle = hook; }

void set_native_hooks(NativeHook before, NativeHook after) {
    g_before = before;
    g_after = after;
}

bool provide_data(const char* library, const char* name, std::span<const uint8_t> value) {
    if (value.size() > 8) fatal(nullptr, "data import %s (%s): %zu bytes, more than an import's slot holds", name, library, value.size());
    g->all_data.push_back({library, name, {value.begin(), value.end()}, 0});
    const auto& imp = g->program.imports;
    for (size_t i = 0; i < imp.size(); ++i) {
        if (std::strcmp(imp[i].name, name) != 0 || std::strcmp(imp[i].library, library) != 0) continue;
        if (!imp[i].data) fatal(nullptr, "%s (%s) is imported as a function, and was provided as data", name, library);
        if (g->data_provided[i]) fatal(nullptr, "data import %s (%s) is provided twice", name, library);
        if (!mapped(imp[i].address, static_cast<uint32_t>(value.size())))
            fatal(nullptr, "data import %s (%s) at %08X: its slot isn't mapped", name, library, imp[i].address);
        std::memcpy(guest_ptr(imp[i].address), value.data(), value.size());
        g->data_provided[i] = true;
        return true;
    }
    return false;
}

bool provide_data_at(const char* library, const char* name, uint32_t address) {
    const auto& imp = g->program.imports;
    for (size_t i = 0; i < imp.size(); ++i) {
        if (std::strcmp(imp[i].name, name) != 0 || std::strcmp(imp[i].library, library) != 0) continue;
        if (!imp[i].data) fatal(nullptr, "%s (%s) is imported as a function, and was provided as data", name, library);
        if (g->data_provided[i]) fatal(nullptr, "data import %s (%s) is provided twice", name, library);
        for (uint32_t k = 0; k < g_import_address_count; ++k)
            if (g_import_addresses[k].linked == imp[i].address) g_import_addresses[k].actual = address;
        g->data_provided[i] = true;
        return true;
    }
    return false;
}

bool provide_data_u32(const char* library, const char* name, uint32_t value) {
    const uint8_t be[4] = {static_cast<uint8_t>(value >> 24), static_cast<uint8_t>(value >> 16),
                           static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value)};
    return provide_data(library, name, be);
}

unsigned unprovided_data(void (*each)(const ImportEntry&)) {
    unsigned count = 0;
    for (size_t i = 0; i < g->program.imports.size(); ++i) {
        if (!g->program.imports[i].data || g->data_provided[i]) continue;
        ++count;
        if (each) each(g->program.imports[i]);
    }
    return count;
}

Native find_native(const char* library, const char* name) {
    for (const NativeEntry& n : g->all_natives)
        if (std::strcmp(n.name, name) == 0 && std::strcmp(n.library, library) == 0) return n.fn;
    return nullptr;
}

uint32_t data_export(const char* library, const char* name, uint32_t (*alloc)(uint32_t size)) {
    for (const ImportEntry& e : g->program.imports)
        if (e.data && std::strcmp(e.name, name) == 0 && std::strcmp(e.library, library) == 0) return import_address(e.address);
    const std::lock_guard lock(g->exports_mutex);
    for (State::Data& d : g->all_data) {
        if (d.name != name || d.library != library) continue;
        if (!d.cell) {
            d.cell = alloc(8);
            std::memcpy(guest_ptr(d.cell), d.value.data(), d.value.size());
        }
        return d.cell;
    }
    return 0;
}

uint32_t native_address(Native fn, const char* name) {
    const std::lock_guard lock(g_native_mutex);
    const uint32_t n = g_native_count.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < n; ++i)
        if (!g_native_slots[i].missing && g_native_slots[i].fn.load(std::memory_order_relaxed) == fn) return kNativeBase + 8 * i;
    if (n == std::size(g_native_slots)) fatal(nullptr, "more than %zu native function addresses", std::size(g_native_slots));
    g_native_slots[n].name = name;
    g_native_slots[n].fn.store(fn, std::memory_order_release);
    g_native_count.store(n + 1, std::memory_order_release);
    return kNativeBase + 8 * n;
}

uint32_t missing_native_address(const std::string& what) {
    const std::lock_guard lock(g_native_mutex);
    const uint32_t n = g_native_count.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < n; ++i)
        if (g_native_slots[i].missing && what == g_native_slots[i].name)
            return kNativeBase + 8 * i;
    if (n == std::size(g_native_slots)) fatal(nullptr, "more than %zu native function addresses", std::size(g_native_slots));
    g_native_slots[n].name = g_missing_names.emplace_back(what).c_str();
    g_native_slots[n].missing = true;
    g_native_slots[n].fn.store(missing_native, std::memory_order_release);
    g_native_count.store(n + 1, std::memory_order_release);
    return kNativeBase + 8 * n;
}

Cpu new_cpu() {
    Cpu c;
    c.mem = g->memory.base();
    c.hooks = &kHooks;
    return c;
}


bool take_written_pages(std::vector<uint32_t>& pages, uint32_t lo, uint32_t hi) { return g && g->memory.take_written_pages(pages, lo, hi); }

// Indirect calls (virtual functions, callbacks) go through a direct-mapped
// cache of recent targets in front of the binary search over every function:
// one compare for a target called before. An entry is one 64-bit word (the
// address, and the function's index in the table), read and written whole, so
// it's never seen half-updated whichever thread calls.
namespace {
std::atomic<uint64_t> g_call_cache[4096];  // address << 32 | (index + 1); 0: empty
}  // namespace

void call(Cpu& c, uint32_t address) {
    if (address - kNativeBase < kNativeEnd - kNativeBase) [[unlikely]]
        return call_native_address(c, address);
    const auto& f = g->program.functions;
    std::atomic<uint64_t>& slot = g_call_cache[(address >> 2) & 4095];
    const uint64_t e = slot.load(std::memory_order_relaxed);
    if (uint32_t(e >> 32) == address && uint32_t(e) != 0) [[likely]] return f[uint32_t(e) - 1].fn(c);
    const auto it = std::lower_bound(f.begin(), f.end(), address, [](const FunctionEntry& x, uint32_t a) { return x.address < a; });
    if (it == f.end() || it->address != address) [[unlikely]]
        fatal(&c, "call to %08X, which isn't the start of a function (from %08X)", address, c.lr);
    slot.store(uint64_t{address} << 32 | uint32_t(it - f.begin() + 1), std::memory_order_relaxed);
    it->fn(c);
}

namespace {
thread_local uint32_t tl_bypass = 0;  // call_original's function: its override is skipped once
}  // namespace

bool run_override(Cpu& c, GuestOverride o, uint32_t function) {
    if (tl_bypass == function) {
        tl_bypass = 0;
        return false;
    }
    return o(c);
}

void override_function(uint32_t address, GuestOverride fn) {
    const auto& f = g->program.functions;
    const auto it = std::lower_bound(f.begin(), f.end(), address, [](const FunctionEntry& x, uint32_t a) { return x.address < a; });
    if (it == f.end() || it->address != address || !it->override_slot)
        fatal(nullptr, "override of %08X, which isn't a lifted function", address);
    *it->override_slot = fn;
}

void call_original(Cpu& c, uint32_t address) {
    tl_bypass = address;
    call(c, address);
}

uint32_t function_containing(uint32_t address) {
    if (!g) return 0;
    if (address - kNativeBase < kNativeEnd - kNativeBase) return address & ~7u;
    const auto& f = g->program.functions;
    const auto it = std::upper_bound(f.begin(), f.end(), address, [](uint32_t a, const FunctionEntry& e) { return a < e.address; });
    return it == f.begin() ? 0 : std::prev(it)->address;
}

uint32_t function_at_host(uintptr_t pc) {
    if (!g) return 0;
    // The lifted functions by where their host code starts; a function's
    // code is taken to run to the next one's start (or 1 MB at most).
    static const std::vector<std::pair<uintptr_t, uint32_t>> by_host = [] {
        std::vector<std::pair<uintptr_t, uint32_t>> v;
        for (const FunctionEntry& e : g->program.functions) v.push_back({reinterpret_cast<uintptr_t>(e.fn), e.address});
        std::sort(v.begin(), v.end());
        return v;
    }();
    const auto it = std::upper_bound(by_host.begin(), by_host.end(), std::pair{pc, UINT32_MAX});
    if (it == by_host.begin()) return 0;
    const auto& [start, address] = *std::prev(it);
    if (pc - start > (1u << 20) || (it == by_host.end() && pc - start > 4096)) return 0;
    return address;
}

void set_log_file(std::FILE* file) { g_log_file.store(file, std::memory_order_release); }
void set_thread_cpu(Cpu* c) { tl_cpu = c; }
Cpu* thread_cpu() { return tl_cpu; }
void set_log_path(const char* path) { g_log_path = path ? path : ""; }

void report_crash(const char* what) {
    emit("%s: crashed: %s\n", g_name.c_str(), what);
    if (tl_cpu && g) {
        emit("  the guest's thread here:\n");
        backtrace(*tl_cpu);
    } else {
        emit("  (not on a guest thread)\n");
    }
    if (!g_log_path.empty()) emit("  this is in the log: %s\n", g_log_path.c_str());
    flush_all();
}

namespace {
std::atomic<void (*)(const char*)> g_show_fatal{nullptr};  // on_fatal
}  // namespace

void on_fatal(void (*show)(const char* message)) { g_show_fatal.store(show, std::memory_order_release); }

void fatal(Cpu* c, const char* format, ...) {
    va_list args;
    va_start(args, format);
    const auto show = g_show_fatal.load(std::memory_order_acquire);
    char text[1024] = "";
    if (show) {
        va_list again;
        va_copy(again, args);
        std::vsnprintf(text, sizeof text, format, again);
        va_end(again);
    }
    vreport(c, format, args);
    va_end(args);
    if (!g_log_path.empty()) emit("  this is in the log: %s\n", g_log_path.c_str());
    std::fflush(nullptr);
    if (show) show(text);
    std::_Exit(70);  // EX_SOFTWARE; other guest threads may be parked: no static destructors
}

void log(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vreport(nullptr, format, args);
    va_end(args);
}

// QILIN_FP_NAN_TRAP's stopping point (cpu.hpp): defined here, so not inlined
// into lifted code, and a debugger can break on it. The counter keeps the
// call from being optimised away.
namespace fp {
void new_nan() {
    static std::atomic<uint64_t> made{0};
    made.fetch_add(1, std::memory_order_relaxed);
}
void new_inf() {
    static std::atomic<uint64_t> made{0};
    made.fetch_add(1, std::memory_order_relaxed);
}
}  // namespace fp

}  // namespace qilin::rt
