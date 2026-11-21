// The guest printf formatter: arguments as the PowerPC EABI passes them, from
// a call's registers and stack, and from a va_list.
#include <bit>
#include <cstdio>
#include <cstring>
#include <string>

#include "guest_format.hpp"
#include "qilin/rt/system.hpp"

using namespace qilin;
using windwaker::GuestArgs;

namespace {

int failures = 0;
constexpr uint32_t kStrings = 0x10000000, kStack = 0x10008000, kList = 0x1000C000;
uint32_t next_string = kStrings;

uint32_t put(const char* s) {
    const uint32_t at = next_string;
    std::memcpy(rt::guest_ptr(at), s, std::strlen(s) + 1);
    next_string += static_cast<uint32_t>(std::strlen(s)) + 1;
    return at;
}
void put_double(uint32_t at, double d) {
    const uint64_t bits = std::bit_cast<uint64_t>(d);
    rt::poke32(at, static_cast<uint32_t>(bits >> 32));
    rt::poke32(at + 4, static_cast<uint32_t>(bits));
}
void expect(const std::string& got, const char* want) {
    if (got == want) return;
    std::fprintf(stderr, "format_test: got \"%s\", want \"%s\"\n", got.c_str(), want);
    ++failures;
}

}  // namespace

int main() {
    rt::set_program_name("format_test");
    rt::init(rt::Program{{}, {}, ""});
    rt::map(kStrings, 0x10000);

    rt::Cpu c = rt::new_cpu();
    c.r[1] = kStack;
    auto call = [&](const char* format) {
        GuestArgs args = GuestArgs::from_call(c, 4);  // as OSReport(format, ...)
        return windwaker::guest_format(c, put(format), args);
    };

    // Integers, strings and characters from the registers.
    c.r[4] = static_cast<uint32_t>(-42), c.r[5] = 255, c.r[6] = 255, c.r[7] = 255, c.r[8] = put("hello"), c.r[9] = 'x';
    c.r[10] = 0x10000000;
    rt::poke32(kStack + 8, 0);  // the eighth argument: a null string
    expect(call("%d %5u|%-5x|%04X %s %c %p %s%%"), "-42   255|ff   |00FF hello x 10000000 (null)%");
    c.r[4] = 0x1FF, c.r[5] = 0x1FFFF, c.r[6] = 7, c.r[7] = 3, c.r[8] = 3, c.r[9] = put("abcdef");
    expect(call("%hhu %hd %*d %.*s"), "255 -1       3 abc");  // the width 7 and the precision 3 come from arguments

    // A 64-bit integer starts on an odd register: r4 is skipped, r5:r6 hold it.
    c.r[4] = 0xDEAD, c.r[5] = 0x00000001, c.r[6] = 0x00000002, c.r[7] = 9;
    expect(call("%lld %d"), "4294967298 9");
    // Past r10 the arguments are on the stack, from 8 bytes above the stack
    // pointer; a 64-bit one is eight-byte aligned there.
    for (unsigned n = 4; n <= 10; ++n) c.r[n] = n;
    rt::poke32(kStack + 8, 11);
    rt::poke32(kStack + 16, 0xFFFFFFFF), rt::poke32(kStack + 20, 0xFFFFFFFE);
    rt::poke32(kStack + 24, 12);
    expect(call("%d%d%d%d%d%d%d %d %lld %d"), "45678910 11 -2 12");
    // r10 alone can't start a pair: it is skipped and the pair comes from the stack.
    rt::poke32(kStack + 8, 0), rt::poke32(kStack + 12, 77);
    expect(call("%d%d%d%d%d%d %llu"), "456789 77");

    // Doubles come from f1-f8 whatever the integer registers hold, then from the stack.
    for (unsigned n = 1; n <= 8; ++n) c.ps0[n] = n + 0.5;
    put_double(kStack + 8, 9.25);
    c.r[4] = 1;
    expect(call("%d %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.2f"), "1 1.5 2.5 3.5 4.5 5.5 6.5 7.5 8.5 9.25");
    c.ps0[1] = 1e10, c.ps0[2] = -0.0, c.ps0[3] = 1.5;
    expect(call("%g %e %08.3f"), "1e+10 -0.000000e+00 0001.500");

    // A va_list: two integer registers and one floating-point register already
    // taken, the rest in the save area (r3-r10, then f1-f8), then the overflow area.
    rt::poke8(kList, 2), rt::poke8(kList + 1, 1);
    rt::poke32(kList + 4, kList + 0x100), rt::poke32(kList + 8, kList + 0x20);
    for (unsigned n = 0; n < 8; ++n) rt::poke32(kList + 0x20 + 4 * n, 100 + n);
    for (unsigned n = 0; n < 8; ++n) put_double(kList + 0x20 + 32 + 8 * n, n + 0.25);
    rt::poke32(kList + 0x100, 555);
    {
        GuestArgs args = GuestArgs::from_va_list(c, kList);
        expect(windwaker::guest_format(c, put("%d %.2f %d %d %d %d %d %d"), args), "102 1.25 103 104 105 106 107 555");
    }

    if (failures) return 1;
    std::puts("format_test: all passed");
    return 0;
}
