#include "inflate.hpp"

#include <array>

namespace qilin {

uint32_t adler32(std::span<const uint8_t> data) {
    uint32_t a = 1, b = 0;
    size_t i = 0;
    while (i < data.size()) {
        // 5552 bytes is the most that can be summed before b overflows 32 bits.
        const size_t end = i + 5552 < data.size() ? i + 5552 : data.size();
        for (; i < end; ++i) {
            a += data[i];
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    return b << 16 | a;
}

namespace {

struct Fail {
    const char* why;
};

// Bits are read from the least significant end of each byte (RFC 1951, 3.1.1).
class Bits {
public:
    explicit Bits(std::span<const uint8_t> in) : in_(in) {}

    uint32_t take(unsigned n) {  // n <= 16
        while (count_ < n) {
            if (pos_ >= in_.size()) throw Fail{"the data ends inside the stream"};
            hold_ |= uint32_t(in_[pos_++]) << count_;
            count_ += 8;
        }
        const uint32_t v = hold_ & ((1u << n) - 1);
        hold_ >>= n;
        count_ -= n;
        return v;
    }
    void to_byte_boundary() {
        hold_ = 0;
        count_ = 0;
    }
    uint8_t byte() {  // only at a byte boundary
        if (pos_ >= in_.size()) throw Fail{"the data ends inside the stream"};
        return in_[pos_++];
    }
    size_t pos() const { return pos_; }

private:
    std::span<const uint8_t> in_;
    size_t pos_ = 0;
    uint32_t hold_ = 0;
    unsigned count_ = 0;
};

// A canonical Huffman code (RFC 1951, 3.2.2), decoded a bit at a time by
// counting codes per length: slow next to a table, and plenty for the tools.
class Huffman {
public:
    // False if the lengths over-subscribe the code space. An incomplete code
    // is accepted only when `allow_incomplete` (a single distance code).
    bool build(std::span<const uint8_t> lengths, bool allow_incomplete) {
        count_.fill(0);
        for (const uint8_t l : lengths) ++count_[l];
        count_[0] = 0;
        int left = 1;
        for (unsigned len = 1; len <= 15; ++len) {
            left = left * 2 - count_[len];
            if (left < 0) return false;
        }
        if (left > 0 && !allow_incomplete) return false;
        std::array<uint16_t, 16> offset{};
        for (unsigned len = 1; len < 15; ++len) offset[len + 1] = static_cast<uint16_t>(offset[len] + count_[len]);
        for (size_t s = 0; s < lengths.size(); ++s)
            if (lengths[s]) symbol_[offset[lengths[s]]++] = static_cast<uint16_t>(s);
        return true;
    }

    unsigned decode(Bits& bits) const {
        int code = 0, first = 0, index = 0;
        for (unsigned len = 1; len <= 15; ++len) {
            code |= static_cast<int>(bits.take(1));
            const int count = count_[len];
            if (code - count < first) return symbol_[static_cast<size_t>(index + (code - first))];
            index += count;
            first = (first + count) * 2;
            code *= 2;
        }
        throw Fail{"a code that is not in the Huffman table"};
    }

private:
    std::array<uint16_t, 16> count_{};
    std::array<uint16_t, 288> symbol_{};
};

constexpr std::array<uint16_t, 29> kLengthBase = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                                  31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr std::array<uint8_t, 29> kLengthExtra = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                                  2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr std::array<uint16_t, 30> kDistBase = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,
                                                33,  49,  65,  97,  129, 193,  257,  385,  513,  769,
                                                1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr std::array<uint8_t, 30> kDistExtra = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                                6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

void block(Bits& bits, const Huffman& lit, const Huffman& dist, std::vector<uint8_t>& out, size_t limit) {
    for (;;) {
        const unsigned sym = lit.decode(bits);
        if (sym < 256) {
            if (out.size() >= limit) throw Fail{"more data than the stated size"};
            out.push_back(static_cast<uint8_t>(sym));
        } else if (sym == 256) {
            return;
        } else {
            if (sym > 285) throw Fail{"a reserved length code"};
            const size_t length = kLengthBase[sym - 257] + bits.take(kLengthExtra[sym - 257]);
            const unsigned dsym = dist.decode(bits);
            if (dsym > 29) throw Fail{"a reserved distance code"};
            const size_t distance = kDistBase[dsym] + bits.take(kDistExtra[dsym]);
            if (distance > out.size()) throw Fail{"a distance that reaches before the start"};
            if (length > limit - out.size()) throw Fail{"more data than the stated size"};
            // Byte by byte: the source may overlap what is being written.
            size_t from = out.size() - distance;
            for (size_t i = 0; i < length; ++i) out.push_back(out[from++]);
        }
    }
}

void inflate(Bits& bits, std::vector<uint8_t>& out, size_t limit) {
    for (bool last = false; !last;) {
        last = bits.take(1) != 0;
        const uint32_t type = bits.take(2);
        if (type == 0) {
            bits.to_byte_boundary();
            const unsigned len_lo = bits.byte(), len_hi = bits.byte(), nlen_lo = bits.byte(), nlen_hi = bits.byte();
            const unsigned len = len_lo | len_hi << 8, nlen = nlen_lo | nlen_hi << 8;
            if ((len ^ nlen) != 0xFFFF) throw Fail{"a stored block whose length check fails"};
            if (len > limit - out.size()) throw Fail{"more data than the stated size"};
            for (unsigned i = 0; i < len; ++i) out.push_back(bits.byte());
        } else if (type == 1) {
            std::array<uint8_t, 288> l{};
            for (size_t i = 0; i < 288; ++i) l[i] = static_cast<uint8_t>(i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8);
            std::array<uint8_t, 30> d{};
            d.fill(5);
            Huffman lit, dist;
            lit.build(l, false);
            dist.build(d, true);  // 30 of the 32 five-bit codes
            block(bits, lit, dist, out, limit);
        } else if (type == 2) {
            const unsigned nlit = bits.take(5) + 257, ndist = bits.take(5) + 1, ncode = bits.take(4) + 4;
            if (nlit > 286 || ndist > 30) throw Fail{"too many length or distance codes"};
            static constexpr std::array<uint8_t, 19> order = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                                              11, 4,  12, 3, 13, 2, 14, 1, 15};
            std::array<uint8_t, 19> cl{};
            for (unsigned i = 0; i < ncode; ++i) cl[order[i]] = static_cast<uint8_t>(bits.take(3));
            Huffman code;
            if (!code.build(cl, false)) throw Fail{"a bad code-length code"};
            std::array<uint8_t, 286 + 30> lengths{};
            for (unsigned i = 0; i < nlit + ndist;) {
                const unsigned sym = code.decode(bits);
                if (sym < 16) {
                    lengths[i++] = static_cast<uint8_t>(sym);
                    continue;
                }
                uint8_t value = 0;
                unsigned repeat = 0;
                if (sym == 16) {
                    if (i == 0) throw Fail{"a repeat with nothing before it"};
                    value = lengths[i - 1];
                    repeat = 3 + bits.take(2);
                } else if (sym == 17) {
                    repeat = 3 + bits.take(3);
                } else {
                    repeat = 11 + bits.take(7);
                }
                if (i + repeat > nlit + ndist) throw Fail{"a repeat past the end of the code lengths"};
                while (repeat--) lengths[i++] = value;
            }
            if (lengths[256] == 0) throw Fail{"no end-of-block code"};
            Huffman lit, dist;
            if (!lit.build(std::span(lengths).first(nlit), false)) throw Fail{"a bad literal/length code"};
            // zlib writes one distance code of one bit when a block has a single
            // distance (or none): the only incomplete code RFC 1951 allows.
            unsigned used = 0;
            for (unsigned i = 0; i < ndist; ++i) used += lengths[nlit + i] != 0;
            if (!dist.build(std::span(lengths).subspan(nlit, ndist), used <= 1)) throw Fail{"a bad distance code"};
            block(bits, lit, dist, out, limit);
        } else {
            throw Fail{"a reserved block type"};
        }
    }
}

}  // namespace

std::expected<std::vector<uint8_t>, std::string> zlib_inflate(std::span<const uint8_t> in, size_t expected_size) {
    try {
        if (in.size() < 6) throw Fail{"too short for a zlib stream"};
        const unsigned cmf = in[0], flg = in[1];
        if ((cmf & 15) != 8 || (cmf >> 4) > 7) throw Fail{"not DEFLATE with a window of 32 KB or less"};
        if ((cmf * 256 + flg) % 31 != 0) throw Fail{"the zlib header's check fails"};
        if (flg & 0x20) throw Fail{"a preset dictionary"};
        std::vector<uint8_t> out;
        out.reserve(expected_size);
        Bits bits(in.subspan(2));
        inflate(bits, out, expected_size);
        if (out.size() != expected_size) throw Fail{"less data than the stated size"};
        const size_t end = 2 + bits.pos();
        if (in.size() - end != 4) throw Fail{"the stream does not end with its checksum alone"};
        const uint32_t stored =
            uint32_t(in[end]) << 24 | uint32_t(in[end + 1]) << 16 | uint32_t(in[end + 2]) << 8 | in[end + 3];
        if (stored != adler32(out)) throw Fail{"the Adler-32 checksum does not match"};
        return out;
    } catch (const Fail& f) {
        return std::unexpected(std::string("zlib: ") + f.why);
    }
}

}  // namespace qilin
