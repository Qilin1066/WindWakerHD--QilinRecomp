// Builds RPX files in memory, for the tests and for the test program the
// runtime's own test lifts and runs (windwaker/tests). Sections may be stored
// as zlib streams (of stored blocks: the simplest encoder there is; the
// decoder's Huffman paths are tested with zlib's own output), and the CRCs
// are computed, so what comes out is a well-formed executable.
#pragma once

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <span>
#include <string>
#include <vector>

#include "inflate.hpp"
#include "rpx.hpp"

namespace qilin::rpxb {

inline void put_be16(std::vector<uint8_t>& d, size_t o, uint32_t v) {
    d[o] = static_cast<uint8_t>(v >> 8);
    d[o + 1] = static_cast<uint8_t>(v);
}
inline void put_be32(std::vector<uint8_t>& d, size_t o, uint32_t v) {
    d[o] = static_cast<uint8_t>(v >> 24);
    d[o + 1] = static_cast<uint8_t>(v >> 16);
    d[o + 2] = static_cast<uint8_t>(v >> 8);
    d[o + 3] = static_cast<uint8_t>(v);
}

inline std::vector<uint8_t> zlib_stored(std::span<const uint8_t> data) {
    std::vector<uint8_t> z = {0x78, 0x01};
    size_t at = 0;
    do {
        const size_t n = std::min<size_t>(data.size() - at, 65535);
        z.push_back(static_cast<uint8_t>(at + n == data.size() ? 1 : 0));
        z.push_back(static_cast<uint8_t>(n));
        z.push_back(static_cast<uint8_t>(n >> 8));
        z.push_back(static_cast<uint8_t>(~n));
        z.push_back(static_cast<uint8_t>(~n >> 8));
        z.insert(z.end(), data.begin() + static_cast<std::ptrdiff_t>(at), data.begin() + static_cast<std::ptrdiff_t>(at + n));
        at += n;
    } while (at < data.size());
    const uint32_t a = adler32(data);
    for (int shift = 24; shift >= 0; shift -= 8) z.push_back(static_cast<uint8_t>(a >> shift));
    return z;
}

// A synthetic RPX: code at 0x02000000 calling an imported function, data and
// BSS at 0x10000000, and the loader's tables at 0xC0000000, some stored as
// zlib streams, with correct CRCs.
struct RpxBuilder {
    struct Sec {
        std::string name;
        uint32_t type, flags, address;
        std::vector<uint8_t> data;
        uint32_t link = 0, info = 0, nobits_size = 0;
        bool zlib = false;
    };
    std::vector<Sec> secs{{"", 0, 0, 0, {}}};
    uint32_t entry = 0x02000000;

    std::vector<uint8_t> build() const {
        const size_t n = secs.size();
        std::vector<uint8_t> shstr{0};
        std::vector<uint32_t> name_at(n, 0);
        for (size_t i = 1; i < n; ++i) {
            name_at[i] = static_cast<uint32_t>(shstr.size());
            shstr.insert(shstr.end(), secs[i].name.begin(), secs[i].name.end());
            shstr.push_back(0);
        }
        std::vector<uint8_t> f(52 + n * 40);
        const uint8_t ident[9] = {0x7F, 'E', 'L', 'F', 1, 2, 1, 0xCA, 0xFE};
        std::copy(std::begin(ident), std::end(ident), f.begin());
        put_be16(f, 16, 0xFE01), put_be16(f, 18, 20);
        put_be32(f, 20, 1), put_be32(f, 24, entry), put_be32(f, 32, 52);
        put_be16(f, 40, 52), put_be16(f, 46, 40), put_be16(f, 48, static_cast<uint32_t>(n));
        size_t crcs = 0;
        for (size_t i = 1; i < n; ++i) {
            if (secs[i].name == ".shstrtab") put_be16(f, 50, static_cast<uint32_t>(i));
            if (secs[i].type == kShtRplCrcs) crcs = i;
        }
        std::vector<uint8_t> crc_data(n * 4, 0);
        for (size_t i = 1; i < n; ++i) {
            if (i == crcs) continue;
            const auto& d = secs[i].name == ".shstrtab" ? shstr : secs[i].data;
            if (!d.empty()) put_be32(crc_data, i * 4, crc32(d));
        }
        for (size_t i = 1; i < n; ++i) {
            const Sec& s = secs[i];
            std::vector<uint8_t> d = i == crcs ? crc_data : s.name == ".shstrtab" ? shstr : s.data;
            uint32_t flags = s.flags;
            if (s.zlib) {
                std::vector<uint8_t> z(4);
                put_be32(z, 0, static_cast<uint32_t>(d.size()));
                const std::vector<uint8_t> stream = zlib_stored(d);
                z.insert(z.end(), stream.begin(), stream.end());
                d = z;
                flags |= kShfRplZlib;
            }
            const size_t h = 52 + i * 40;
            put_be32(f, h, name_at[i]), put_be32(f, h + 4, s.type), put_be32(f, h + 8, flags);
            put_be32(f, h + 12, s.address);
            put_be32(f, h + 16, s.type == kShtNobits ? 0 : static_cast<uint32_t>(f.size()));
            put_be32(f, h + 20, s.type == kShtNobits ? s.nobits_size : static_cast<uint32_t>(d.size()));
            put_be32(f, h + 24, s.link), put_be32(f, h + 28, s.info), put_be32(f, h + 32, 4);
            f.insert(f.end(), d.begin(), d.end());
        }
        return f;
    }
};

inline std::vector<uint8_t> be_words(std::initializer_list<uint32_t> words) {
    std::vector<uint8_t> d(words.size() * 4);
    size_t o = 0;
    for (const uint32_t w : words) put_be32(d, o, w), o += 4;
    return d;
}

}  // namespace qilin::rpxb
