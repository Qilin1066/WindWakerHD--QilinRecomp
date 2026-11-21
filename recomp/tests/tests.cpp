// Unit tests: no game files needed. Run by ctest.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <string_view>
#include <vector>

#include "bytes.hpp"
#include "decoder.hpp"
#include "inflate.hpp"
#include "rpx.hpp"
#include "sha256.hpp"
#include "wua.hpp"

using namespace qilin;

namespace {

int failures = 0;
#define CHECK(cond)                                                                     \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            std::println(stderr, "{}:{}: CHECK failed: {}", __FILE__, __LINE__, #cond); \
            ++failures;                                                                 \
        }                                                                               \
    } while (0)

void put_be32(std::vector<uint8_t>& d, size_t o, uint32_t v) {
    d[o] = static_cast<uint8_t>(v >> 24);
    d[o + 1] = static_cast<uint8_t>(v >> 16);
    d[o + 2] = static_cast<uint8_t>(v >> 8);
    d[o + 3] = static_cast<uint8_t>(v);
}

// ---------------------------------------------------------------- SHA-256

std::vector<uint8_t> pattern(size_t n) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = static_cast<uint8_t>(i * 7 + 3);
    return v;
}

void test_sha256() {
    CHECK(sha256_hex({}) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    const std::string_view abc = "abc";
    CHECK(sha256_hex({reinterpret_cast<const uint8_t*>(abc.data()), abc.size()}) ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    // Padding edges: the length fits in the last block, just doesn't, and exact blocks.
    CHECK(sha256_hex(pattern(55)) == "e7313d333c272e639f790978283f9eb392e843d0f29b7016828bb1daa4aac70b");
    CHECK(sha256_hex(pattern(56)) == "4324d65f3c103567f5589c710bc08f8523f929a9272e3af36fc968e52abc6c27");
    CHECK(sha256_hex(pattern(63)) == "81c80242132f230c3bd41b3e63bbcff16107339549214a99614ff26664625055");
    CHECK(sha256_hex(pattern(64)) == "39e3d7b6b5d075d37d053ad89b24b41bef4f3c29760c84447cab3f3be1882241");
    CHECK(sha256_hex(pattern(119)) == "9ce7368e4daf32341631b492e80359dc9f594b48453cd0dd5bf0b19279cc177e");
    CHECK(sha256_hex(pattern(1000)) == "1e9bc38cbf860b9ec31918b065f9b52476c549a782e0e7990bed8ce3868d2371");
    const std::vector<uint8_t> million(1000000, 'a');
    CHECK(sha256_hex(million) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

// ---------------------------------------------------------------- decoder

struct Case {
    uint32_t pc, word;
    std::string_view text;
};

// Expected text from GNU objdump 2.42 `-M broadway,raw` (mftb excepted: see
// tools/check/verify_decoder.py). The sweep in CI checks millions more.
constexpr Case kCases[] = {
    {0x80003100, 0x38610008, "addi r3,r1,8"},
    {0x80003104, 0x38600000, "addi r3,0,0"},
    {0x80003108, 0x3C608000, "addis r3,0,-32768"},
    {0x8000310C, 0x3863FFFC, "addi r3,r3,-4"},
    {0x80003110, 0x80010014, "lwz r0,20(r1)"},
    {0x80003114, 0x8061FFF8, "lwz r3,-8(r1)"},
    {0x80003118, 0x9421FFE0, "stwu r1,-32(r1)"},
    {0x8000311C, 0x7C0802A6, "mfspr r0,8"},
    {0x80003120, 0x7C0803A6, "mtspr 8,r0"},
    {0x80003124, 0x7C6C42E6, "mftb r3,268"},
    {0x80003128, 0x4E800020, "bclr 20,lt,0"},
    {0x8000312C, 0x4E800421, "bcctrl 20,lt,0"},
    {0x80003130, 0x48000010, "b 0x80003140"},
    {0x80003134, 0x4BFFFFF1, "bl 0x80003124"},
    {0x80003138, 0x48000102, "ba 0x100"},
    {0x8000313C, 0x4182FFF0, "bc 12,eq,0x8000312c"},
    {0x80003140, 0x409E000C, "bc 4,4*cr7+eq,0x8000314c"},
    {0x80003144, 0x5483103A, "rlwinm r3,r4,2,0,29"},
    {0x80003148, 0x7C632214, "add r3,r3,r4"},
    {0x8000314C, 0x7C632615, "addo. r3,r3,r4"},
    {0x80003150, 0x7C032000, "cmp cr0,0,r3,r4"},
    {0x80003154, 0x2C030000, "cmpi cr0,0,r3,0"},
    {0x80003158, 0x2807FFFF, "cmpli cr0,0,r7,65535"},
    {0x8000315C, 0x4C063342, "crorc lt,4*cr1+eq,4*cr1+eq"},
    {0x80003160, 0x4C840000, "mcrf cr1,cr1"},
    {0x80003164, 0xFC20101E, "fctiwz f1,f2"},
    {0x80003168, 0xEC22182A, "fadds f1,f2,f3"},
    {0x8000316C, 0xFC2208FA, "fmadd f1,f2,f3,f1"},
    {0x80003170, 0xEC201830, "fres f1,f3,0"},
    {0x80003174, 0xFF80210C, "mtfsfi 7,2"},
    {0x80003178, 0xFDFE0D8E, "mtfsf 255,f1"},
    {0x8000317C, 0xFC20048F, "mffs. f1"},
    {0x80003180, 0xE0210008, "psq_l f1,8(r1),0,0"},
    {0x80003184, 0xF0A3FFF8, "psq_st f5,-8(r3),1,7"},
    {0x80003188, 0xE4C1C014, "psq_lu f6,20(r1),1,4"},
    {0x8000318C, 0x1062000C, "psq_lx f3,r2,r0,0,0"},
    {0x80003190, 0x1040208E, "psq_stx f2,r0,r4,0,1"},
    {0x80003194, 0x10821814, "ps_sum0 f4,f2,f0,f3"},
    {0x80003198, 0x102310FA, "ps_madd f1,f3,f3,f2"},
    {0x8000319C, 0x10642420, "ps_merge00 f3,f4,f4"},
    {0x800031A0, 0x10011040, "ps_cmpo0 cr0,f1,f2"},
    {0x800031A4, 0x100307EC, "dcbz_l r3,r0"},
    {0x800031A8, 0x7C6004AA, "lswi r3,0,32"},
    {0x800031AC, 0x44000002, "sc 0"},
    {0x800031B0, 0x7C0004AC, "sync 0"},
    {0x800031B4, 0x4C00012C, "isync"},
    {0x800031B8, 0x7C0006AC, "eieio"},
    {0x800031BC, 0x4C000064, "rfi"},
    {0x800031C0, 0x7C6FF120, "mtcrf 255,r3"},
    {0x800031C4, 0x7C64292D, "stwcx. r3,r4,r5"},
    {0x800031C8, 0x7C642828, "lwarx r3,r4,r5,0"},
    {0x800031CC, 0x7C002264, "tlbie r4,0"},
    {0x800031D0, 0x7C0018AC, "dcbf 0,r3,0"},
    {0x800031D4, 0x0C9F0000, "twi 4,r31,0"},
    {0x800031D8, 0x7FE00008, "tw 31,r0,r0"},
    {0x800031DC, 0x7C631670, "srawi r3,r3,2"},
    {0x800031E0, 0x7C640734, "extsh r4,r3"},
    {0x800031E4, 0x7C6003A6, "mtspr 0,r3"},
    {0x800031E8, 0xBBC1FFF8, "lmw r30,-8(r1)"},
    {0x800031EC, 0x7C8004A6, "mfsr r4,0"},
    {0x800031F0, 0x7C8401A4, "mtsr 4,r4"},
    {0x800031F4, 0x57E3063E, "rlwinm r3,r31,0,24,31"},
    {0x800031F8, 0x7D435378, "or r3,r10,r10"},
};

// Words that must not decode, and why.
struct Bad {
    uint32_t word;
    std::string_view why;
};
constexpr Bad kInvalid[] = {
    {0x00000000, "primary opcode 0"},
    {0x84630000, "lwzu r3,0(r3): base is the target"},
    {0x84600000, "lwzu r3,0(0): no base"},
    {0x94600000, "stwu r3,0(0): update with rA=0"},
    {0x40E00000, "bc with BO 0b00111: a z bit set"},
    {0x4E000420, "bcctr with BO 0b10000: decrements CTR"},
    {0x2C230000, "cmpi with L=1"},
    {0xFC20102C, "fsqrt: not on the 750CL"},
    {0xE4600000, "psq_lu with rA=0"},
    {0x7C641C2A, "lswx r3,r4,r3: rD = rB"},
    {0x7C83202F, "lwzx with the record bit set"},
    {0x7C632416, "mulhwu with bit 21 (OE) set"},
    {0x7C6304AA, "lswi r3,r3,32: rA among the registers it loads"},
    {0xBB9E0000, "lmw r28,0(r30): base among the loaded registers"},
    {0x44000003, "sc with bit 31 set"},
    {0x7C000265, "tlbie with the record bit set"},
    {0x7C4004AC, "sync with bit 9 set"},
    {0x7C0002E4, "tlbia: not on the 750CL"},
};

// One valid word per instruction: the opcode bits plus operand fields taken
// from a template chosen to satisfy every operand constraint (rD/BO/TO = 20,
// rA = 4, rB/NB = 5, frC = 6).
uint32_t canonical(const ppc::Spec& s) {
    constexpr uint32_t kTemplate = (20u << 21) | (4u << 16) | (5u << 11) | (6u << 6) | (7u << 1);
    uint32_t fields = 0;
    for (ppc::Opnd o : s.operands) fields |= ppc::field_mask(o);
    return s.match | (kTemplate & fields & ~s.mask);
}

void test_decoder() {
    for (const Case& c : kCases) {
        const ppc::Insn in = ppc::decode(c.word);
        const std::string text = ppc::disasm(in, c.pc);
        if (text != c.text) std::println(stderr, "  {:08x}: got '{}', want '{}'", c.word, text, c.text);
        CHECK(text == c.text);
    }
    for (const Bad& b : kInvalid) {
        const bool invalid = !ppc::decode(b.word).valid();
        if (!invalid) std::println(stderr, "  {:08x} decoded as {} ({})", b.word, ppc::disasm(ppc::decode(b.word), 0), b.why);
        CHECK(invalid);
    }

    // Every instruction decodes from its canonical word, and setting any one
    // bit it doesn't define (a reserved bit) makes the word invalid.
    CHECK(ppc::specs().size() == static_cast<size_t>(ppc::Op::count_) - 1);
    size_t checked = 0;
    for (const ppc::Spec& s : ppc::specs()) {
        const uint32_t word = canonical(s);
        const ppc::Insn in = ppc::decode(word);
        if (in.op != s.op) std::println(stderr, "  {}: canonical word {:08x} decodes as {}", s.name, word, ppc::spec(in.op).name);
        CHECK(in.op == s.op);
        CHECK(ppc::spec(s.op).name == s.name);
        uint32_t defined = s.mask;
        for (ppc::Opnd o : s.operands) defined |= ppc::field_mask(o);
        if (s.flags & (ppc::kRc | ppc::kLk)) defined |= 1;
        if (s.flags & ppc::kOe) defined |= 0x400;
        if (s.flags & ppc::kAa) defined |= 2;
        for (unsigned bit = 0; bit < 32; ++bit) {
            if (defined & (1u << bit)) continue;
            const ppc::Insn flipped = ppc::decode(word ^ (1u << bit));
            if (flipped.valid())
                std::println(stderr, "  {}: reserved bit {} set still decodes ({:08x} -> {})", s.name, bit,
                             word ^ (1u << bit), ppc::disasm(flipped, 0));
            CHECK(!flipped.valid());
        }
        ++checked;
    }
    CHECK(checked == 222);  // the 750CL's instructions, paired singles included

    // Fields and suffixes.
    CHECK(ppc::decode(0x3863FFFC).simm() == -4);
    CHECK(ppc::decode(0x4BFFFFF1).branch_target(0x80003134) == 0x80003124);
    CHECK(ppc::decode(0x4BFFFFF3).branch_target(0x80003134) == 0xFFFFFFF0);  // bla -16
    CHECK(ppc::decode(0x4182FFF0).branch_target(0x8000313C) == 0x8000312C);
    CHECK(ppc::decode(0xF0A3FFF8).psq_d() == -8);
    CHECK(ppc::decode(0xF0A3FFF8).psq_w() == 1 && ppc::decode(0xF0A3FFF8).psq_i() == 7);
    CHECK(ppc::decode(0x1040208E).psqx_w() == 0 && ppc::decode(0x1040208E).psqx_i() == 1);
    CHECK(ppc::decode(0x7C6C42E6).spr() == 268);
    CHECK(ppc::mnemonic(ppc::decode(0x4BFFFFF3)) == "bla");
    CHECK(ppc::mnemonic(ppc::decode(0x7C632615)) == "addo.");
    CHECK(ppc::mnemonic(ppc::decode(0x4E800421)) == "bcctrl");
    CHECK(ppc::spec(ppc::Op::psq_l).flags & ppc::kPaired);
    CHECK(ppc::spec(ppc::Op::mtmsr).flags & ppc::kPrivileged);
    CHECK(ppc::spec(ppc::Op::bc).flags & ppc::kBranch);
    CHECK(ppc::disasm(ppc::decode(0), 0) == ".long 0x0");
}

// ---------------------------------------------------------------- zlib

std::vector<uint8_t> unhex(std::string_view hex) {
    auto digit = [](char c) { return static_cast<uint8_t>(c <= '9' ? c - '0' : c - 'a' + 10); };
    std::vector<uint8_t> out(hex.size() / 2);
    for (size_t i = 0; i < out.size(); ++i) out[i] = static_cast<uint8_t>(digit(hex[i * 2]) << 4 | digit(hex[i * 2 + 1]));
    return out;
}

std::vector<uint8_t> bytes_of(std::string_view s) { return {s.begin(), s.end()}; }

void put_be16(std::vector<uint8_t>& d, size_t o, uint32_t v) {
    d[o] = static_cast<uint8_t>(v >> 8);
    d[o + 1] = static_cast<uint8_t>(v);
}
void put_be64(std::vector<uint8_t>& d, size_t o, uint64_t v) {
    put_be32(d, o, static_cast<uint32_t>(v >> 32));
    put_be32(d, o + 4, static_cast<uint32_t>(v));
}

// A zlib stream of stored blocks: the simplest encoder there is, for building
// test files. (The decoder's Huffman paths are tested with zlib's own output.)
std::vector<uint8_t> zlib_stored(std::span<const uint8_t> data) {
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

void test_inflate() {
    std::string fox;
    for (int i = 0; i < 40; ++i) fox += "The quick brown fox jumps over the lazy dog. ";
    const std::vector<uint8_t> text = bytes_of(fox);
    // Checksums, against zlib's own values for this text.
    CHECK(adler32(text) == 0x880A8637u);
    CHECK(crc32(text) == 0x6495C3E6u);
    CHECK(crc32(bytes_of("123456789")) == 0xCBF43926u);
    CHECK(adler32({}) == 1 && crc32({}) == 0);

    // zlib level 9's output for the text: a dynamic Huffman block with a long overlapping match.
    const std::vector<uint8_t> dynamic = unhex(
        "78da0bc94855282ccd4cce56482aca2fcf5348cbaf50c82acd2d2856c82f4b2d5228014ae72456552aa4e4a7eb29848c2a1e553caa7854"
        "f1a8e251c5c34b3100880a8637");
    auto out = zlib_inflate(dynamic, text.size());
    CHECK(out && *out == text);
    // zlib's fixed-Huffman output (Z_FIXED) for a short string with matches.
    const std::vector<uint8_t> abab = bytes_of("aaaaaaaaaabbbbbbbbbbabababab");
    out = zlib_inflate(unhex("78014b4c84812438488442009a890aab"), abab.size());
    CHECK(out && *out == abab);
    // Stored blocks, more than one (a block holds at most 65,535 bytes).
    const std::vector<uint8_t> big = pattern(150000);
    out = zlib_inflate(zlib_stored(big), big.size());
    CHECK(out && *out == big);
    out = zlib_inflate(zlib_stored({}), 0);
    CHECK(out && out->empty());

    // Everything else is an error with a reason, never a partial result.
    auto fails = [](std::vector<uint8_t> z, size_t size) {
        const auto r = zlib_inflate(z, size);
        return !r && r.error().starts_with("zlib: ");
    };
    CHECK(fails(dynamic, text.size() - 1));  // more data than stated
    CHECK(fails(dynamic, text.size() + 1));  // less data than stated
    auto damaged = dynamic;
    damaged.back() ^= 1;  // the checksum
    CHECK(fails(damaged, text.size()));
    damaged = dynamic;
    damaged.push_back(0);  // something after the stream
    CHECK(fails(damaged, text.size()));
    damaged = dynamic;
    damaged.resize(damaged.size() - 10);  // cut short
    CHECK(fails(damaged, text.size()));
    damaged = dynamic;
    damaged[1] ^= 1;  // the header's check
    CHECK(fails(damaged, text.size()));
    CHECK(fails({0x78, 0x01, 0x07, 0, 0, 0, 0, 1}, 0));  // block type 3 is reserved
    CHECK(fails({}, 0));
    // No single flipped bit changes the result unnoticed: the only flips
    // accepted are of the padding bits after the last block, which hold nothing.
    size_t accepted = 0, wrong = 0;
    for (size_t i = 0; i < dynamic.size() * 8; ++i) {
        damaged = dynamic;
        damaged[i / 8] ^= static_cast<uint8_t>(1u << (i % 8));
        const auto r = zlib_inflate(damaged, text.size());
        if (!r) continue;
        ++accepted;
        if (*r != text || i / 8 != dynamic.size() - 5) ++wrong;
    }
    CHECK(wrong == 0 && accepted < 8);
}

// ---------------------------------------------------------------- .wua

struct TempFile {
    std::filesystem::path path;
    TempFile(std::string_view name, std::span<const uint8_t> bytes)
        : path(std::filesystem::temp_directory_path() / std::filesystem::path(name)) {
        std::ofstream f(path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    ~TempFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

// The three blocks' contents: a pattern, zeros, and bytes that don't compress.
uint8_t wua_byte(uint64_t at) {
    if (at < kWuaBlock) return static_cast<uint8_t>(at * 7 + 3);
    if (at < 2 * kWuaBlock) return 0;
    const uint64_t i = at - 2 * kWuaBlock;
    return static_cast<uint8_t>((i * i) >> 3 ^ i >> 8);
}

// A small archive: one title with code/app.rpx (spanning the first two
// blocks) and meta/meta.xml (in the third). Blocks 1 and 2 are Zstandard
// frames made by the zstd library; block 3 is stored.
std::vector<uint8_t> make_wua() {
    const std::vector<uint8_t> frame0 = unhex(
        "28b52ffd6000ff5d08000410030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b2229"
        "30373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6edf4fb020910171e252c333a41484f565d646b727980878e959ca3aa"
        "b1b8bfc6cdd4dbe2e9f0f7fe050c131a21282f363d444b525960676e757c838a91989fa6adb4bbc2c9d0d7dee5ecf3fa01080f161d242b"
        "323940474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1e8eff6fd040b121920272e353c434a51585f666d747b828990979ea5ac"
        "b3bac1c8cfd6dde4ebf2f900070e151c232a31383f464d545b626970777e858c939aa1a8afb6bdc4cbd2d9e0e7eef5fc010000fdfe017d"
        "4d01");
    const std::vector<uint8_t> frame1 = unhex("28b52ffd6000ff5500001000000100fb7f1d6001");
    std::vector<uint8_t> f = frame0;
    f.insert(f.end(), frame1.begin(), frame1.end());
    for (uint64_t i = 0; i < kWuaBlock; ++i) f.push_back(wua_byte(2 * kWuaBlock + i));
    const uint64_t data_size = f.size();

    const size_t records = f.size();
    f.resize(f.size() + 40);
    put_be64(f, records, 0);
    put_be16(f, records + 8, static_cast<uint32_t>(frame0.size() - 1));
    put_be16(f, records + 10, static_cast<uint32_t>(frame1.size() - 1));
    put_be16(f, records + 12, kWuaBlock - 1);

    const size_t names = f.size();
    std::vector<uint32_t> name_at;
    for (const std::string_view n : {"0005000012345600_v0", "code", "meta", "app.rpx", "meta.xml"}) {
        name_at.push_back(static_cast<uint32_t>(f.size() - names));
        f.push_back(static_cast<uint8_t>(n.size()));
        f.insert(f.end(), n.begin(), n.end());
    }
    const size_t names_size = f.size() - names;

    const size_t tree = f.size();
    f.resize(f.size() + 6 * 16);
    auto dir = [&](size_t i, uint32_t name, uint32_t first, uint32_t count) {
        put_be32(f, tree + i * 16, name);
        put_be32(f, tree + i * 16 + 4, first);
        put_be32(f, tree + i * 16 + 8, count);
    };
    auto file = [&](size_t i, uint32_t name, uint64_t offset, uint64_t size) {
        put_be32(f, tree + i * 16, name | 0x80000000u);
        put_be32(f, tree + i * 16 + 4, static_cast<uint32_t>(offset));
        put_be32(f, tree + i * 16 + 8, static_cast<uint32_t>(size));
        put_be32(f, tree + i * 16 + 12, static_cast<uint32_t>(size >> 32) << 16 | static_cast<uint32_t>(offset >> 32));
    };
    dir(0, 0x7FFFFFFF, 1, 1);
    dir(1, name_at[0], 2, 2);
    dir(2, name_at[1], 4, 1);
    dir(3, name_at[2], 5, 1);
    file(4, name_at[3], 100, 70000);
    file(5, name_at[4], 2 * kWuaBlock + 5, 1000);

    const size_t footer = f.size();
    f.resize(f.size() + 144);
    put_be64(f, footer, 0), put_be64(f, footer + 8, data_size);
    put_be64(f, footer + 16, records), put_be64(f, footer + 24, 40);
    put_be64(f, footer + 32, names), put_be64(f, footer + 40, names_size);
    put_be64(f, footer + 48, tree), put_be64(f, footer + 56, 6 * 16);
    put_be64(f, footer + 64, footer), put_be64(f, footer + 80, footer);
    put_be64(f, footer + 128, f.size());
    put_be32(f, footer + 136, 0x61BF3A01);
    put_be32(f, footer + 140, 0x169F52D6);
    return f;
}

void test_wua() {
    const std::vector<uint8_t> archive = make_wua();
    {
        const TempFile tmp("qilin_test.wua", archive);
        auto wua = Wua::open(tmp.path);
        if (!wua) std::println(stderr, "  {}", wua.error());
        CHECK(wua.has_value());
        if (wua) {
            CHECK(wua->entries().size() == 5);
            CHECK(wua->entries()[0].path == "0005000012345600_v0" && !wua->entries()[0].file);
            const Wua::Entry* rpx = wua->find("0005000012345600_v0/CODE/app.RPX");  // case-insensitive
            const Wua::Entry* xml = wua->find("/0005000012345600_v0/meta/meta.xml");
            CHECK(rpx && rpx->file && rpx->size == 70000);
            CHECK(xml && xml->size == 1000);
            CHECK(!wua->find("0005000012345600_v0/code/other.rpx"));
            if (rpx && xml) {
                auto bytes = wua->read(*rpx);  // across a compressed block into the next
                CHECK(bytes && bytes->size() == 70000);
                bool same = bytes.has_value();
                for (size_t i = 0; same && i < bytes->size(); ++i) same = (*bytes)[i] == wua_byte(100 + i);
                CHECK(same);
                bytes = wua->read(*xml);  // from a stored block
                same = bytes.has_value();
                for (size_t i = 0; same && i < bytes->size(); ++i) same = (*bytes)[i] == wua_byte(2 * kWuaBlock + 5 + i);
                CHECK(same);
                std::vector<uint8_t> part(16);
                CHECK(wua->read(*rpx, 69990, std::span(part).first(10)).has_value());
                CHECK(part[0] == wua_byte(100 + 69990));
                CHECK(!wua->read(*rpx, 69990, part));               // past the end of the file
                CHECK(!wua->read(wua->entries()[0], 0, part));      // a directory
            }
        }
    }
    // Damage is reported when the archive is opened, or when the block is read.
    auto opens = [](std::vector<uint8_t> bytes) {
        const TempFile tmp("qilin_test_bad.wua", bytes);
        const auto r = Wua::open(tmp.path);
        return r.has_value() || !r.error().starts_with("wua: ");
    };
    const size_t footer = archive.size() - 144;
    auto damaged = archive;
    damaged.pop_back();  // truncated: no magic number where it should be
    CHECK(!opens(damaged));
    damaged = archive;
    put_be64(damaged, footer + 128, archive.size() + 1);  // the recorded size
    CHECK(!opens(damaged));
    damaged = archive;
    put_be64(damaged, footer + 56, 7 * 16);  // a file tree running past the file's end
    CHECK(!opens(damaged));
    const size_t tree = static_cast<size_t>(read_be64(archive.data() + footer + 48));
    damaged = archive;
    put_be32(damaged, tree + 16 + 8, 9);  // a directory with entries outside the tree
    CHECK(!opens(damaged));
    damaged = archive;
    put_be32(damaged, tree + 2 * 16 + 4, 5);  // code/ claiming meta/'s file: one node twice, one never
    CHECK(!opens(damaged));
    damaged = archive;
    put_be32(damaged, tree + 5 * 16 + 8, 17 * kWuaBlock);  // a file larger than the blocks the records cover
    CHECK(!opens(damaged));
    damaged = archive;
    damaged[30] ^= 0xFF;  // inside the first Zstandard frame
    {
        const TempFile tmp("qilin_test_bad.wua", damaged);
        auto wua = Wua::open(tmp.path);
        CHECK(wua.has_value());
        if (wua) {
            // Either the frame no longer decodes, or it decodes to other bytes
            // (a .wua's frames carry no checksum of their own).
            const auto bytes = wua->read(*wua->find("0005000012345600_v0/code/app.rpx"));
            bool same = bytes.has_value();
            for (size_t i = 0; same && i < bytes->size(); ++i) same = (*bytes)[i] == wua_byte(100 + i);
            CHECK(!same);
        }
    }
    CHECK(!Wua::open("no-such-file.wua"));
}

// ---------------------------------------------------------------- RPX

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

std::vector<uint8_t> be_words(std::initializer_list<uint32_t> words) {
    std::vector<uint8_t> d(words.size() * 4);
    size_t o = 0;
    for (const uint32_t w : words) put_be32(d, o, w), o += 4;
    return d;
}

RpxBuilder make_rpx() {
    RpxBuilder b;
    // 1 .text: bl to the import's stub, blr.
    b.secs.push_back({".text", kShtProgbits, kShfAlloc | kShfExec, 0x02000000, be_words({0x48000001, 0x4E800020})});
    b.secs.back().zlib = true;
    // 2 .rodata, 3 .bss
    b.secs.push_back({".rodata", kShtProgbits, kShfAlloc, 0x10000000, be_words({0x02000004, 0x12345678})});
    b.secs.push_back({".bss", kShtNobits, kShfAlloc | kShfWrite, 0x10000100, {}, 0, 0, 0x40});
    // 4 .fexports: one function, "main".
    std::vector<uint8_t> exports = be_words({1, 0x11111111, 0x02000000, 16});
    for (const char c : std::string_view("main")) exports.push_back(static_cast<uint8_t>(c));
    exports.push_back(0);
    b.secs.push_back({".fexports", kShtRplExports, kShfAlloc | kShfExec, 0xC0000000, exports});
    // 5 .fimport_coreinit: two functions taken; the stubs' space follows the name.
    std::vector<uint8_t> imports = be_words({2, 0x22222222});
    for (const char c : std::string_view("coreinit")) imports.push_back(static_cast<uint8_t>(c));
    imports.resize(8 + 16 + 16, 0);
    b.secs.push_back({".fimport_coreinit", kShtRplImports, kShfAlloc | kShfExec, 0x01000000, imports});
    // 6 .symtab (links to 7 .strtab)
    const std::string_view strings("\0OSReport\0OSExit\0main\0", 22);
    std::vector<uint8_t> symtab(4 * 16, 0);
    auto symbol = [&](size_t i, uint32_t name, uint32_t value, uint8_t info, uint16_t section) {
        put_be32(symtab, i * 16, name), put_be32(symtab, i * 16 + 4, value);
        symtab[i * 16 + 12] = info;
        put_be16(symtab, i * 16 + 14, section);
    };
    symbol(1, 1, 0x01000008, 0x12, 5);   // OSReport: global function in the import section
    symbol(2, 10, 0x01000010, 0x12, 5);  // OSExit
    symbol(3, 17, 0x02000000, 0x12, 1);  // main
    b.secs.push_back({".symtab", kShtSymtab, kShfAlloc, 0xC0001000, symtab, 7});
    b.secs.back().zlib = true;
    b.secs.push_back({".strtab", kShtStrtab, kShfAlloc, 0xC0002000, {strings.begin(), strings.end()}});
    // 8 .rela.text: the bl is a REL24 to OSReport; 9 .rela.rodata: an ADDR32 to main + 4.
    b.secs.push_back({".rela.text", kShtRela, 0, 0xC0003000, be_words({0x02000000, 1u << 8 | 10, 0}), 6, 1});
    b.secs.push_back({".rela.rodata", kShtRela, 0, 0xC0004000, be_words({0x10000000, 3u << 8 | 1, 4}), 6, 2});
    // 10 .rplcrcs, 11 .rplfileinfo, 12 .shstrtab
    b.secs.push_back({".rplcrcs", kShtRplCrcs, 0, 0, {}});
    std::vector<uint8_t> info(0x60, 0);
    put_be32(info, 0, 0xCAFE0402), put_be32(info, 4, 8), put_be32(info, 0x0C, 0x140);
    put_be32(info, 0x24, 0x10008000), put_be32(info, 0x28, 0x10000000), put_be32(info, 0x2C, 0x10000);
    put_be32(info, 0x38, 0x8000), put_be32(info, 0x3C, 0x60), put_be32(info, 0x50, 21204), put_be32(info, 0x54, 12345);
    for (const std::string_view tag : {"compiler=test", "sdk=1"}) {
        info.insert(info.end(), tag.begin(), tag.end());
        info.push_back(0);
    }
    info.push_back(0);
    b.secs.push_back({".rplfileinfo", kShtRplFileInfo, 0, 0, info});
    b.secs.push_back({".shstrtab", kShtStrtab, 0, 0xC0005000, {}});
    return b;
}

void test_rpx() {
    const RpxBuilder good = make_rpx();
    const std::vector<uint8_t> file = good.build();
    const auto rpx = Rpx::parse(file);
    if (!rpx) std::println(stderr, "  {}", rpx.error());
    CHECK(rpx.has_value());
    if (rpx) {
        CHECK(rpx->sha256 == sha256_hex(file));
        CHECK(rpx->entry == 0x02000000 && rpx->elf_type == 0xFE01);
        CHECK(rpx->sections.size() == 13);
        const RpxSection* text = rpx->find(".text");
        CHECK(text && text->code() && text->compressed() && text->size == 8 && text->file_size > 8);
        CHECK(rpx->u32(0x02000004) == 0x4E800020 && rpx->u32(0x10000004) == 0x12345678);
        CHECK(rpx->u32(0x10000100) == 0);  // .bss
        CHECK(rpx->mapped(0x1000013C, 4) && !rpx->mapped(0x1000013D, 4) && !rpx->mapped(0x03000000));
        CHECK(!rpx->mapped(0xC0001000));  // the loader's tables are not part of the program
        CHECK(rpx->section_at(0x10000004) == rpx->find(".rodata"));
        bool threw = false;
        try {
            (void)rpx->u32(0x03000000);
        } catch (const RpxError&) {
            threw = true;
        }
        CHECK(threw);
        CHECK(rpx->info.sda_base == 0x10008000 && rpx->info.stack_size == 0x10000 && rpx->info.heap_size == 0x8000);
        CHECK(rpx->info.cafe_sdk_version == 21204 && rpx->info.cafe_sdk_revision == 12345);
        CHECK(rpx->info.tags == std::vector<std::string>({"compiler=test", "sdk=1"}));
        CHECK(rpx->imports.size() == 1);
        if (rpx->imports.size() == 1) {
            const RpxImport& m = rpx->imports[0];
            CHECK(m.library == "coreinit" && !m.data && m.count == 2 && m.signature == 0x22222222);
            CHECK(m.names == std::vector<std::string>({"OSExit", "OSReport"}));
        }
        CHECK(rpx->exports.size() == 1 && rpx->exports[0].name == "main" && rpx->exports[0].value == 0x02000000);
        CHECK(rpx->symbols.size() == 4 && rpx->symbols[3].name == "main" && rpx->symbols[3].type == 2);
        CHECK(rpx->relocations == 2 && rpx->relocation_counts.size() == 2);
        CHECK(relocation_name(10) == "R_PPC_REL24" && relocation_name(1) == "R_PPC_ADDR32" && relocation_name(999).empty());
        CHECK(to_json(*rpx).contains("\"library\": \"coreinit\""));
    }

    // Whatever is wrong is an error with a reason.
    auto fails = [](const std::vector<uint8_t>& bytes) {
        const auto r = Rpx::parse(bytes);
        return !r && r.error().starts_with("rpx: ");
    };
    auto with = [&](auto change) {
        RpxBuilder b = make_rpx();
        change(b);
        return b.build();
    };
    CHECK(fails({}));
    auto damaged = file;
    damaged[5] = 1;  // little-endian
    CHECK(fails(damaged));
    damaged = file;
    damaged[7] = 0;  // not Cafe OS's ABI
    CHECK(fails(damaged));
    damaged = file;
    damaged.back() ^= 1;  // a byte of .shstrtab: its CRC no longer matches
    CHECK(fails(damaged));
    damaged = file;
    damaged.resize(damaged.size() - 4);  // the last section runs off the end
    CHECK(fails(damaged));
    CHECK(fails(with([](RpxBuilder& b) { b.entry = 0x10000000; })));              // an entry point in data
    CHECK(fails(with([](RpxBuilder& b) { b.secs[3].address = 0x10000004; })));    // .bss over .rodata
    CHECK(fails(with([](RpxBuilder& b) { b.secs.erase(b.secs.begin() + 10); }))); // no CRC section
    CHECK(fails(with([](RpxBuilder& b) { put_be32(b.secs[11].data, 0, 0xCAFE0500); })));  // unknown file information
    CHECK(fails(with([](RpxBuilder& b) { put_be32(b.secs[8].data, 4, 9u << 8 | 10); })));  // a relocation's symbol
    CHECK(fails(with([](RpxBuilder& b) { put_be32(b.secs[8].data, 0, 0x02000008); })));    // a relocation outside .text
    CHECK(fails(with([](RpxBuilder& b) { put_be32(b.secs[4].data, 0, 5); })));             // more exports than held
    CHECK(fails(with([](RpxBuilder& b) { put_be32(b.secs[6].data, 16, 500); })));          // a symbol's name
}

}  // namespace

int main() {
    test_sha256();
    test_decoder();
    test_inflate();
    test_wua();
    test_rpx();
    if (failures) {
        std::println(stderr, "{} check(s) failed", failures);
        return 1;
    }
    std::println("all tests passed");
    return 0;
}
