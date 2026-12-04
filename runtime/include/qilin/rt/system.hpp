// The guest machine the lifted program runs on: its memory, the function
// table the dispatcher searches, the registry of native Cafe OS functions, and
// the one way the runtime stops when something isn't handled: fatal(), which
// names what was reached and prints the guest call stack.
//
// One guest per process, so this is a set of free functions over one state.
//
// Runtime code: no std::format here (macOS 10.15, see CMakeLists.txt).
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "qilin/rt/cpu.hpp"

#if defined(__GNUC__) || defined(__clang__)
#define QILIN_PRINTF(f, a) __attribute__((format(printf, f, a)))
#else
#define QILIN_PRINTF(f, a)
#endif

namespace qilin::rt {

// A native function run in place of a lifted one (override_function): true
// if it did the function's work, false to run the lifted code after all.
using GuestOverride = bool (*)(Cpu&);

// What qilin lift generates (functions.hpp, table.cpp).
struct FunctionEntry {
    uint32_t address;
    GuestFn fn;
    GuestOverride* override_slot;  // the lifted function's (an import's thunk: null)
};

// Each lifted function starts with this, for the override set on it (if any).
bool run_override(Cpu& c, GuestOverride o, uint32_t function);
// Something the executable imports from a Cafe OS library. `address` is the
// import's own address in the executable (what a pointer to it holds); a
// function's entry in the function table is a thunk into the registry.
struct ImportEntry {
    uint32_t address;
    const char* library;
    const char* name;
    bool data;  // an object, not a function
};
struct Program {
    std::span<const FunctionEntry> functions;  // sorted by address; import thunks included
    std::span<const ImportEntry> imports;      // sorted by address
    const char* sha256;                        // of the RPX the code was lifted from
};

// A native Cafe OS function: arguments in r3-r10 and f1-f8, results in r3
// (r4) or f1, as the PowerPC EABI passes them.
using Native = void (*)(Cpu&);
struct NativeEntry {
    const char* library;
    const char* name;
    Native fn;
};

// Reserve the 4 GB guest address space. Nothing is backed yet. Fails loudly.
void init(const Program& program);
// Back a range with zeroed, writable memory (whole pages). Fails loudly.
void map(uint32_t address, uint32_t size);
// Is [address, address + size) inside what map() has backed?
bool mapped(uint32_t address, uint32_t size);

// Register native functions. A library may provide more than this game
// imports (those are ignored); providing one name twice stops the runtime.
void provide(std::span<const NativeEntry> natives);
// The imports that have no native function yet, for a report at start-up.
unsigned unprovided(void (*each)(const ImportEntry&));

// Data the program imports (a variable of a Cafe OS library). Its import's
// address stands for the variable: the program reads it there, because no
// relocation is applied (the program sits at its linked address). So the
// value is written at that address, which must be mapped; at most 8 bytes
// (an import's slot). False if the program doesn't import it.
bool provide_data(const char* library, const char* name, std::span<const uint8_t> value);
bool provide_data_u32(const char* library, const char* name, uint32_t value);
// An imported variable that needs more room than its slot (an array, a
// structure): it lives at `address` (memory the caller made, holding its
// value), and the program's references to it go there (rt::import_address).
// False if the program doesn't import it.
bool provide_data_at(const char* library, const char* name, uint32_t address);

// Where an imported variable is, by its address as linked: the lifted code
// asks for each reference (a handful of variables: a short scan).
struct ImportAddress {
    uint32_t linked, actual;
};
inline ImportAddress g_import_addresses[64];
inline uint32_t g_import_address_count = 0;
inline uint32_t import_address(uint32_t linked) {
    for (uint32_t i = 0; i < g_import_address_count; ++i)
        if (g_import_addresses[i].linked == linked) return g_import_addresses[i].actual;
    return linked;
}

// The data imports with no value yet: before the program starts, any is an error.
unsigned unprovided_data(void (*each)(const ImportEntry&));

// What a program can find at run time (OSDynLoad_FindExport) as well as
// import: any native function provided, imported or not (nullptr if none),
// and the address of a variable provided with provide_data: its import's slot
// if the program imports it (so both ways reach one variable), else a cell
// made with `alloc` the first time it is asked for (0 if nothing provided
// one by that name).
Native find_native(const char* library, const char* name);
uint32_t data_export(const char* library, const char* name, uint32_t (*alloc)(uint32_t size));

// A guest address that, called, runs a native function: for function pointers
// the runtime gives the program (the default heap's allocator in a variable
// it imports, say). Such addresses lie in [kNativeBase, kNativeEnd), where
// nothing else is; at most 4096 of them.
inline constexpr uint32_t kNativeBase = 0x01FF0000u, kNativeEnd = 0x01FF8000u;
uint32_t native_address(Native fn, const char* name);
// An address in that range for a function the runtime has no code for (one a
// program found by name at run time): calling it stops the runtime, naming
// `what`. One address per `what`.
uint32_t missing_native_address(const std::string& what);

// Called before and after every native function the program imports, on the
// calling thread (a scheduler's preemption point).
using NativeHook = void (*)(Cpu&);
void set_native_hooks(NativeHook before, NativeHook after);

// Lifted poll loops (a branch back over only loads and compares) call this on
// every pass, with the registers written back. Without one, they spin.
using IdleHook = void (*)(Cpu&);
void set_idle(IdleHook hook);

// A Cpu for a new guest thread: zeroed registers, guest memory and the hooks.
Cpu new_cpu();
// The guest's memory (set once, when it is reserved). Inline: the native
// functions reach guest memory through it on every call.
inline uint8_t* g_guest_base = nullptr;
inline uint8_t* guest_base() { return g_guest_base; }

// Call the guest function at `address` (lifted, or imported): fatal if there's none.
void call(Cpu& c, uint32_t address);
// The start of the function holding `address`, or 0.
uint32_t function_containing(uint32_t address);

// The guest pages written since the last call (GuestMemory::take_written_pages).
bool take_written_pages(std::vector<uint32_t>& pages, uint32_t lo = 0, uint32_t hi = 0xFFFFFFFFu);

// Run `fn` in place of the lifted function at `address` from now on (before
// the program starts: the slots are read without a lock). It's given the
// guest's registers as the function would be; call_original from it runs
// the lifted code. Stops if `address` isn't a lifted function.
void override_function(uint32_t address, GuestOverride fn);
// The lifted code of the function at `address`, bypassing its override once
// (from an override, to wrap the original).
void call_original(Cpu& c, uint32_t address);

[[noreturn]] void fatal(Cpu* c, const char* format, ...) QILIN_PRINTF(2, 3);
// Also given fatal's message, after it is written and before the program
// ends: where nobody sees stderr or the log (an iPad app), the host shows it.
// Unset (the desktops), nothing more happens.
void on_fatal(void (*show)(const char* message));
void log(const char* format, ...) QILIN_PRINTF(1, 2);
// The name the messages start with ("windwakerhd").
void set_program_name(const char* name);

// The fast floating point (QILIN_FAST_FP): the program says so at its
// start (set_fast_fp), and each guest thread then has the CPU flush
// subnormal results and operands to zero (fast_fp_thread), as Broadway's
// non-IEEE mode does.
void set_fast_fp(bool on);
void fast_fp_thread();

// Guest memory from native code, in the guest's byte order.
inline uint8_t* guest_ptr(uint32_t a) { return guest_base() + a; }
inline uint32_t peek32(uint32_t a) {
    uint32_t v;
    std::memcpy(&v, guest_ptr(a), 4);
    return std::byteswap(v);
}
inline uint16_t peek16(uint32_t a) {
    uint16_t v;
    std::memcpy(&v, guest_ptr(a), 2);
    return std::byteswap(v);
}
inline uint8_t peek8(uint32_t a) { return *guest_ptr(a); }
inline void poke32(uint32_t a, uint32_t v) {
    v = std::byteswap(v);
    std::memcpy(guest_ptr(a), &v, 4);
}
inline void poke16(uint32_t a, uint16_t v) {
    v = std::byteswap(v);
    std::memcpy(guest_ptr(a), &v, 2);
}
inline void poke8(uint32_t a, uint8_t v) { *guest_ptr(a) = v; }

}  // namespace qilin::rt
