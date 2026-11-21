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

#include "qilin/rt/cpu.hpp"

#if defined(__GNUC__) || defined(__clang__)
#define QILIN_PRINTF(f, a) __attribute__((format(printf, f, a)))
#else
#define QILIN_PRINTF(f, a)
#endif

namespace qilin::rt {

// What qilin lift generates (functions.hpp, table.cpp).
struct FunctionEntry {
    uint32_t address;
    GuestFn fn;
};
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

// Lifted poll loops (a branch back over only loads and compares) call this on
// every pass, with the registers written back. Without one, they spin.
using IdleHook = void (*)(Cpu&);
void set_idle(IdleHook hook);

// A Cpu for a new guest thread: zeroed registers, guest memory and the hooks.
Cpu new_cpu();
uint8_t* guest_base();

// Call the guest function at `address` (lifted, or imported): fatal if there's none.
void call(Cpu& c, uint32_t address);
// The start of the function holding `address`, or 0.
uint32_t function_containing(uint32_t address);

[[noreturn]] void fatal(Cpu* c, const char* format, ...) QILIN_PRINTF(2, 3);
void log(const char* format, ...) QILIN_PRINTF(1, 2);
// The name the messages start with ("windwakerhd").
void set_program_name(const char* name);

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
