#include "guest_format.hpp"

#include <cstdio>
#include <cstring>

#include "qilin/rt/system.hpp"

namespace windwaker {

using namespace qilin;

GuestArgs GuestArgs::from_call(rt::Cpu& c, unsigned first_gpr) {
    GuestArgs a;
    a.cpu_ = &c;
    a.gpr_ = first_gpr - 3;
    a.stack_ = c.r[1] + 8;  // the caller's parameter area: past the back chain and the LR save word
    return a;
}

GuestArgs GuestArgs::from_va_list(rt::Cpu& c, uint32_t address) {
    if (!rt::mapped(address, 12)) rt::fatal(&c, "a va_list at %08X, which isn't memory", address);
    GuestArgs a;
    a.cpu_ = &c;
    a.saved_ = true;
    a.gpr_ = rt::peek8(address);
    a.fpr_ = rt::peek8(address + 1);
    a.stack_ = rt::peek32(address + 4);
    a.save_area_ = rt::peek32(address + 8);
    if (a.gpr_ > 8 || a.fpr_ > 8) rt::fatal(&c, "a va_list at %08X with impossible register counts", address);
    return a;
}

uint32_t GuestArgs::u32() {
    if (gpr_ < 8) {
        const unsigned n = gpr_++;
        return saved_ ? rt::peek32(save_area_ + 4 * n) : cpu_->r[3 + n];
    }
    const uint32_t v = rt::peek32(stack_);
    stack_ += 4;
    return v;
}

uint64_t GuestArgs::u64() {
    if (gpr_ & 1) ++gpr_;  // a pair starts on r3, r5, r7 or r9
    if (gpr_ < 8) {
        const uint64_t hi = u32();
        return hi << 32 | u32();
    }
    gpr_ = 8;
    stack_ = (stack_ + 7) & ~7u;
    const uint64_t v = uint64_t{rt::peek32(stack_)} << 32 | rt::peek32(stack_ + 4);
    stack_ += 8;
    return v;
}

double GuestArgs::f64() {
    uint64_t bits;
    if (fpr_ < 8) {
        const unsigned n = fpr_++;
        if (!saved_) return cpu_->ps0[1 + n];
        bits = uint64_t{rt::peek32(save_area_ + 32 + 8 * n)} << 32 | rt::peek32(save_area_ + 32 + 8 * n + 4);
    } else {
        stack_ = (stack_ + 7) & ~7u;
        bits = uint64_t{rt::peek32(stack_)} << 32 | rt::peek32(stack_ + 4);
        stack_ += 8;
    }
    double d;
    std::memcpy(&d, &bits, 8);
    return d;
}

std::string guest_string(rt::Cpu& c, uint32_t address, uint32_t limit) {
    std::string s;
    for (uint32_t a = address;; ++a) {
        if ((a & 0xFFFF) == 0 || a == address) {  // map() works in 64 KiB pages: check once per page
            if (!rt::mapped(a, 1)) rt::fatal(&c, "a string at %08X runs into memory that isn't there (%08X)", address, a);
        }
        const char ch = static_cast<char>(rt::peek8(a));
        if (!ch) return s;
        if (s.size() >= limit) rt::fatal(&c, "a string at %08X has no end within %u bytes", address, limit);
        s += ch;
    }
}

namespace {

// One conversion, printed by the host's snprintf with the flags, width and
// precision the guest's format gave.
template <typename T>
void put(std::string& out, const std::string& spec, T value) {
    char small[128];
    const int n = std::snprintf(small, sizeof small, spec.c_str(), value);
    if (n < 0) return;
    if (static_cast<size_t>(n) < sizeof small) {
        out.append(small, static_cast<size_t>(n));
        return;
    }
    std::string big(static_cast<size_t>(n) + 1, '\0');
    std::snprintf(big.data(), big.size(), spec.c_str(), value);
    out.append(big.data(), static_cast<size_t>(n));
}

}  // namespace

std::string guest_format(rt::Cpu& c, uint32_t format_address, GuestArgs& args) {
    const std::string format = guest_string(c, format_address);
    std::string out;
    for (size_t i = 0; i < format.size(); ++i) {
        if (format[i] != '%') {
            out += format[i];
            continue;
        }
        const size_t begin = i++;
        auto bad = [&](const char* why) {
            rt::fatal(&c, "printf: %s in \"%s\" (at character %zu)", why, format.c_str(), begin);
        };
        if (i < format.size() && format[i] == '%') {
            out += '%';
            continue;
        }
        std::string spec = "%";
        while (i < format.size() && std::strchr("-+ #0", format[i])) spec += format[i++];
        // Width and precision: digits, or * for an int argument.
        for (int part = 0; part < 2; ++part) {
            if (part == 1) {
                if (i >= format.size() || format[i] != '.') break;
                spec += format[i++];
            }
            if (i < format.size() && format[i] == '*') {
                spec += std::to_string(static_cast<int32_t>(args.u32()));
                ++i;
            } else {
                while (i < format.size() && format[i] >= '0' && format[i] <= '9') spec += format[i++];
            }
        }
        enum { kInt, kChar, kShort, kLongLong } size = kInt;
        bool wide = false;  // one l: a long is an int here, but %lc and %ls are wide
        for (;; ++i) {
            if (i >= format.size()) bad("a conversion that ends with the string");
            const char m = format[i];
            if (m == 'h') {
                size = size == kShort ? kChar : kShort;
            } else if (m == 'l') {
                if (wide) size = kLongLong;
                wide = true;
            } else if (m == 'j') {
                size = kLongLong;  // intmax_t is 64 bits
            } else if (m == 'z' || m == 't' || m == 'L') {
                // size_t and ptrdiff_t are 32 bits; a long double is a double
            } else {
                break;
            }
        }
        const char conv = format[i];
        switch (conv) {
        case 'd': case 'i': {
            int64_t v;
            if (size == kLongLong) v = static_cast<int64_t>(args.u64());
            else {
                const int32_t w = static_cast<int32_t>(args.u32());
                v = size == kChar ? static_cast<int8_t>(w) : size == kShort ? static_cast<int16_t>(w) : w;
            }
            put(out, spec + "ll" + conv, static_cast<long long>(v));
            break;
        }
        case 'u': case 'o': case 'x': case 'X': {
            uint64_t v;
            if (size == kLongLong) v = args.u64();
            else {
                const uint32_t w = args.u32();
                v = size == kChar ? static_cast<uint8_t>(w) : size == kShort ? static_cast<uint16_t>(w) : w;
            }
            put(out, spec + "ll" + conv, static_cast<unsigned long long>(v));
            break;
        }
        case 'c':
            if (wide) bad("a wide character (%lc), which isn't supported");
            put(out, spec + 'c', static_cast<int>(args.u32() & 0xFF));
            break;
        case 's': {
            if (wide) bad("a wide string (%ls), which isn't supported");
            const uint32_t address = args.u32();
            const std::string s = address ? guest_string(c, address) : std::string("(null)");
            put(out, spec + 's', s.c_str());
            break;
        }
        case 'p': {  // as the console prints one: eight hex digits
            char text[16];
            std::snprintf(text, sizeof text, "%08X", static_cast<unsigned>(args.u32()));
            put(out, spec + 's', text);
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
            put(out, spec + conv, args.f64());
            break;
        case 'n': bad("%n, which isn't supported"); break;
        default: bad("an unknown conversion"); break;
        }
    }
    return out;
}

}  // namespace windwaker
