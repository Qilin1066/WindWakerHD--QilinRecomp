// The game's Yaz0 decoder, natively.
//
// 0275F480 (r3 = out, r4 = the Yaz0 data, from its "Yaz0" header): decodes
// a byte at a time, and while more than 306 bytes are left zeroes the cache
// block 32 bytes ahead of where it writes (dcbz: it saves the cache reading
// memory about to be overwritten; nothing reads those bytes before they are
// written, so the result is the same without it). Returns the decoded size.
// Its ends, kept here: a back-reference while more than 306 bytes are left
// is copied whole; in the last 306 one that would go past the end stops the
// decoding with nothing of it copied.
#include "yaz0.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

#include "qilin/rt/cpu.hpp"
#include "qilin/rt/system.hpp"

namespace windwaker {

namespace rt = qilin::rt;

namespace {

constexpr uint32_t kYaz0Decode = 0x0275F480u;
constexpr int32_t kMargin = 306;

// Decodes into out (host memory: the guest's own, or a copy for the check),
// reading the guest's src; the decoded size, as the game's returns it.
uint32_t decode(uint32_t src, uint8_t* out) {
    const uint8_t* m = rt::guest_base();
    const uint32_t size = rt::peek32(src + 4);
    uint32_t in = src + 16;
    uint8_t* o = out;
    uint32_t mask = 0, code = 0;
    auto next_bit = [&] {
        mask >>= 1;
        if (!mask) {
            code = m[in++];
            mask = 0x80;
        }
        return (code & mask) != 0;
    };
    // A back-reference: its length and its distance back from the next byte to write.
    auto reference = [&](uint32_t first, uint32_t& length) {
        const uint32_t second = m[in++];
        length = first >> 4;
        if (!length) length = m[in++] + 16u;
        length += 2;
        return ((first & 0xF) << 8 | second) + 1;
    };
    int32_t left = static_cast<int32_t>(size);
    if (left > kMargin) {
        left -= kMargin;
        for (;;) {
            const bool literal = next_bit();
            const uint32_t first = m[in++];
            if (literal) {
                *o++ = static_cast<uint8_t>(first);
                if (--left != 0) continue;
                break;
            }
            uint32_t length;
            const uint32_t back = reference(first, length);
            left -= static_cast<int32_t>(length);
            for (const uint8_t* from = o - back; length--;) *o++ = *from++;
            if (left > 0) continue;
            break;
        }
        left += kMargin;
    }
    while (left > 0) {
        const bool literal = next_bit();
        const uint32_t first = m[in++];
        if (literal) {
            *o++ = static_cast<uint8_t>(first);
            --left;
            continue;
        }
        uint32_t length;
        const uint32_t back = reference(first, length);
        left -= static_cast<int32_t>(length);
        if (left < 0) break;  // past the end: nothing of it copied
        for (const uint8_t* from = o - back; length--;) *o++ = *from++;
    }
    return size;
}

bool yaz0(rt::Cpu& c) {
    c.r[3] = decode(c.r[4], rt::guest_ptr(c.r[3]));
    return true;
}

// The check: decoded into a copy, the game's own run, the two compared.
std::atomic<uint64_t> g_checked{0}, g_differed{0};
bool yaz0_check(rt::Cpu& c) {
    const uint32_t dst = c.r[3], src = c.r[4];
    const uint32_t size = rt::peek32(src + 4);
    std::vector<uint8_t> mine(size + 64);
    // Back-references before anything is written read what was there: start from the guest's bytes.
    std::memcpy(mine.data(), rt::guest_ptr(dst), size);
    const uint32_t got = decode(src, mine.data());
    rt::call_original(c, kYaz0Decode);
    const bool same = c.r[3] == got && std::memcmp(mine.data(), rt::guest_ptr(dst), size) == 0;
    const uint64_t n = ++g_checked;
    if (!same && ++g_differed <= 10) rt::log("yaz0: the native decoding of %08X (%u bytes) differs from the game's", src, size);
    rt::log("yaz0: %llu decodings checked, %llu differed", static_cast<unsigned long long>(n),
            static_cast<unsigned long long>(g_differed.load()));
    return true;
}

}  // namespace

void install_native_yaz0(bool check) { rt::override_function(kYaz0Decode, check ? &yaz0_check : &yaz0); }

}  // namespace windwaker
