// printf, for format strings and arguments that live in the guest: what
// OSReport and its relatives print with.
//
// Arguments are read as the PowerPC EABI passes them to a variadic function:
// integers and pointers in r3-r10 and then on the stack, doubles in f1-f8 and
// then on the stack, a 64-bit integer in a register pair that starts on an
// odd register (r3, r5, r7, r9) or eight-byte aligned on the stack. A va_list
// (the v-functions) points at the same things saved in memory.
//
// Runtime code: no std::format.
#pragma once

#include <cstdint>
#include <string>

#include "qilin/rt/cpu.hpp"

namespace windwaker {

class GuestArgs {
public:
    // The variadic arguments of a call in progress: the first is in general
    // register `first_gpr` (3-10; 11 if the fixed arguments took them all).
    // No fixed argument is a double (true of every function this is used for).
    static GuestArgs from_call(qilin::rt::Cpu& c, unsigned first_gpr);
    // A va_list at `address` in guest memory.
    static GuestArgs from_va_list(qilin::rt::Cpu& c, uint32_t address);

    uint32_t u32();
    uint64_t u64();
    double f64();

private:
    qilin::rt::Cpu* cpu_ = nullptr;
    bool saved_ = false;       // registers read from a va_list's save area
    unsigned gpr_ = 0;         // general registers taken so far (0-8)
    unsigned fpr_ = 0;         // floating-point registers taken so far (0-8)
    uint32_t save_area_ = 0;   // va_list: r3-r10, then f1-f8
    uint32_t stack_ = 0;       // the next argument on the stack
};

// A NUL-terminated guest string. Stops the runtime if it isn't mapped or runs
// past `limit` bytes.
std::string guest_string(qilin::rt::Cpu& c, uint32_t address, uint32_t limit = 1u << 20);

// The text printf would produce. An unsupported conversion stops the runtime
// naming it: nothing is printed half right.
std::string guest_format(qilin::rt::Cpu& c, uint32_t format_address, GuestArgs& args);

}  // namespace windwaker
