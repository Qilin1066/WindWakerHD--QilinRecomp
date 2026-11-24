// Unit tests: no game files needed. Run by ctest.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

#include "assets.hpp"
#include "bytes.hpp"
#include "accumulate.hpp"
#include "cfg.hpp"
#include "decoder.hpp"
#include "idle.hpp"
#include "image.hpp"
#include "latte.hpp"
#include "latte_spirv.hpp"
#include "inflate.hpp"
#include "lift.hpp"
#include "qilin/rt/cpu.hpp"
#include "rpx.hpp"
#include "rpx_builder.hpp"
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

using rpxb::be_words;
using rpxb::put_be16;
using rpxb::put_be32;
using rpxb::RpxBuilder;
using rpxb::zlib_stored;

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

void put_be64(std::vector<uint8_t>& d, size_t o, uint64_t v) {
    put_be32(d, o, static_cast<uint32_t>(v >> 32));
    put_be32(d, o + 4, static_cast<uint32_t>(v));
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

// Import sections linked elsewhere than the file puts them (as Nintendo's
// linker leaves them, for the loader to relocate): moved to where the code's
// references point, or refused when the references disagree.
void test_rpx_import_placement() {
    RpxBuilder b = make_rpx();
    b.secs[1].data = be_words({0x48000101, 0x4E800020});  // bl 0x02000100: OSReport as linked
    auto rpx = Rpx::parse(b.build());
    if (!rpx) std::println(stderr, "  {}", rpx.error());
    CHECK(rpx.has_value());
    if (rpx) {
        CHECK(rpx->imports_placed == 1);
        CHECK(rpx->sections[5].address == 0x020000F8u);
        CHECK(rpx->symbols[1].value == 0x02000100u && rpx->symbols[2].value == 0x02000108u);
        const Image image(*rpx);
        CHECK(image.branch_mismatches.empty());
        CHECK(image.import_at(0x02000100u) && image.import_at(0x02000100u)->name == "OSReport");
    }
    // A word in data that has OSExit somewhere the branch's offset doesn't put it.
    b.secs[2].data = be_words({0x02000200, 0x12345678});
    b.secs[9].data = be_words({0x10000000, 2u << 8 | 1, 0});
    rpx = Rpx::parse(b.build());
    CHECK(!rpx && rpx.error().find("don't agree") != std::string::npos);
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

// ---------------------------------------------------------------- CFG

// A synthetic program with one function for each way a function is found,
// a CodeWarrior switch, a register-save chain, the get-PC idiom, an indirect
// tail call, padding and dead code. Code at 0x80003100-0x80003300, data at
// 0x80005000 (the Wii recomps' test program, at their addresses: the pass
// doesn't care where a program sits). The bytes hold the code at 0x100 and
// the data at 0x300.
struct Program {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(0x400, 0);
    static constexpr uint32_t kText = 0x80003100, kData = 0x80005000;

    void word(uint32_t a, uint32_t w) {
        put_be32(bytes, a >= kData ? 0x300 + (a - kData) : 0x100 + (a - kText), w);
    }
    static uint32_t b(uint32_t pc, uint32_t to, bool link = false) {
        return 0x48000000u | ((to - pc) & 0x03FFFFFCu) | (link ? 1u : 0u);
    }
    static uint32_t bc(uint32_t pc, unsigned bo, unsigned bi, uint32_t to) {
        return (16u << 26) | (bo << 21) | (bi << 16) | ((to - pc) & 0xFFFCu);
    }
    static uint32_t li(unsigned rd, int16_t v) { return (14u << 26) | (rd << 21) | static_cast<uint16_t>(v); }

    Program() {

        // 80003100 entry: calls, a lis/addi pointer, then a tail call.
        word(0x80003100, 0x9421FFF0);                     // stwu r1,-16(r1)
        word(0x80003104, b(0x80003104, 0x80003140, true)); // bl switch
        word(0x80003108, b(0x80003108, 0x80003180, true)); // bl save chain, first entry
        word(0x8000310C, b(0x8000310C, 0x80003184, true)); // bl save chain, second entry
        word(0x80003110, b(0x80003110, 0x800031A0, true)); // bl get-PC user
        word(0x80003114, 0x3C608000);                     // lis r3,0x8000
        word(0x80003118, 0x386331D0);                     // addi r3,r3,0x31D0: thread entry
        word(0x8000311C, 0x38210010);                     // addi r1,r1,16
        word(0x80003120, b(0x80003120, 0x800031C0));      // b: tail call
        // 80003140 switch (r3) with cases 0, 1, 2 and a default.
        word(0x80003140, 0x28030002);                     // cmplwi r3,2
        word(0x80003144, bc(0x80003144, 12, 1, 0x80003170)); // bgt default
        word(0x80003148, 0x3C808000);                     // lis r4,0x8000
        word(0x8000314C, 0x5460103A);                     // slwi r0,r3,2
        word(0x80003150, 0x38845000);                     // addi r4,r4,0x5000
        word(0x80003154, 0x7C04002E);                     // lwzx r0,r4,r0
        word(0x80003158, 0x7C0903A6);                     // mtctr r0
        word(0x8000315C, 0x4E800420);                     // bctr
        word(0x80003160, li(3, 0));
        word(0x80003164, 0x4E800020);
        word(0x80003168, li(3, 1));
        word(0x8000316C, 0x4E800020);
        word(0x80003170, li(3, -1));                      // default
        word(0x80003174, 0x4E800020);
        word(0x80003178, li(3, 2));                       // case 2, after the default
        word(0x8000317C, 0x4E800020);
        // 80003180 register-save chain: two entry points, the first falls into the second.
        word(0x80003180, 0x91CBFFF8);                     // stw r14,-8(r11)
        word(0x80003184, 0x91EBFFFC);                     // stw r15,-4(r11)
        word(0x80003188, 0x4E800020);
        // 800031A0 reads the PC: bl to the next instruction is not a call.
        word(0x800031A0, b(0x800031A0, 0x800031A4, true));
        word(0x800031A4, 0x7C6802A6);                     // mflr r3
        word(0x800031A8, 0x4E800020);
        word(0x800031C0, 0x3C008000);                     // reached only by the tail call: lis r0,0x8000
        word(0x800031C4, 0x300031CC);                     // addic r0,r0,0x31CC (Green Hills' way)
        word(0x800031C8, 0x4E800020);
        word(0x800031CC, 0x4E800020);                     // a function that is only a blr, after a blr
        word(0x800031D0, li(3, 6));                       // reached only through lis/addi
        word(0x800031D4, 0x4E800020);
        word(0x800031E0, li(3, 7));                       // reached only through a vtable in data
        word(0x800031E4, b(0x800031E4, 0x800031EC));
        word(0x800031E8, li(3, 9));                       // dead: nothing reaches it
        word(0x800031EC, 0x4E800020);
        word(0x80003200, li(3, 8));                       // referenced by nothing: a gap
        word(0x80003204, 0x4E800020);
        word(0x80003210, 0x81830000);                     // lwz r12,0(r3)
        word(0x80003214, 0x7D8903A6);                     // mtctr r12
        word(0x80003218, 0x4E800420);                     // bctr: an indirect tail call
        // 80003220 tail-calls a function that sets up a frame inside its own
        // bound, leaving its blr unreachable after the tail call.
        word(0x80003220, li(3, 1));
        word(0x80003224, b(0x80003224, 0x8000322C));
        word(0x80003228, 0x4E800020);                     // leftover blr: dead
        word(0x8000322C, 0x9421FFF0);                     // stwu r1,-16(r1): a function
        word(0x80003230, 0x38210010);
        word(0x80003234, 0x4E800020);
        // 80003240 ends with a call through bctr; its epilogue stays behind.
        word(0x80003240, 0x9421FFF0);
        word(0x80003244, 0x7C6903A6);                     // mtctr r3
        word(0x80003248, 0x4E800420);                     // bctr
        word(0x8000324C, 0x38210010);                     // leftover epilogue: dead
        word(0x80003250, 0x4E800020);

        word(0x80005000, 0x80003160);                     // the switch's table
        word(0x80005004, 0x80003168);
        word(0x80005008, 0x80003178);
        word(0x8000500C, 0x800031E0);                     // a vtable
        word(0x80005010, 0x80003210);
        word(0x80005014, 0x80003220);
        word(0x80005018, 0x80003240);
    }
};

// The program as an image: no relocations, so any word of data may be a pointer.
std::optional<Image> image_of(const std::vector<uint8_t>& bytes) {
    Image image;
    image.entry = Program::kText;
    const auto at = [&](size_t lo, size_t hi) { return std::vector<uint8_t>(bytes.begin() + static_cast<std::ptrdiff_t>(lo), bytes.begin() + static_cast<std::ptrdiff_t>(hi)); };
    if (!image.add({"text", true, Program::kText, 0x200, at(0x100, 0x300)})) return std::nullopt;
    if (!image.add({"data", false, Program::kData, 0x100, at(0x300, 0x400)})) return std::nullopt;
    return image;
}

void test_cfg() {
    const Program p;
    auto dol = image_of(p.bytes);
    CHECK(dol.has_value());
    if (!dol) return;
    Cfg cfg(*dol);
    cfg.run();
    const auto& fs = cfg.functions();
    const std::vector<std::pair<uint32_t, Origin>> expected = {
        {0x80003100, Origin::Entry},   {0x80003140, Origin::Call},    {0x80003180, Origin::Call},
        {0x80003184, Origin::Call},    {0x800031A0, Origin::Call},    {0x800031C0, Origin::TailCall},
        {0x800031CC, Origin::ImmPtr},  {0x800031D0, Origin::ImmPtr},  {0x800031E0, Origin::DataPtr},
        {0x80003200, Origin::Gap},
        {0x80003210, Origin::DataPtr}, {0x80003220, Origin::DataPtr}, {0x8000322C, Origin::TailCall},
        {0x80003240, Origin::DataPtr},
    };
    CHECK(fs.size() == expected.size());
    for (const auto& [start, origin] : expected) {
        auto it = fs.find(start);
        if (it == fs.end() || it->second.origin != origin)
            std::println(stderr, "  function {:08x}: {}", start, it == fs.end() ? "missing" : origin_name(it->second.origin));
        CHECK(it != fs.end() && it->second.origin == origin);
    }
    if (fs.size() != expected.size()) return;

    const Function& entry = fs.at(0x80003100);
    CHECK(entry.calls == (std::set<uint32_t>{0x80003140, 0x80003180, 0x80003184, 0x800031A0}));
    CHECK(entry.tails == (std::set<uint32_t>{0x800031C0}));
    CHECK(entry.insns.size() == 9);
    const Function& sw = fs.at(0x80003140);
    CHECK(sw.jtabs.size() == 1);
    if (sw.jtabs.size() == 1) {
        CHECK(sw.jtabs[0].proven);
        CHECK(sw.jtabs[0].table == 0x80005000);
        CHECK(sw.jtabs[0].entries == (std::vector<uint32_t>{0x80003160, 0x80003168, 0x80003178}));
    }
    CHECK(sw.insns.size() == 16);
    CHECK(sw.leaders.contains(0x80003178) && sw.leaders.contains(0x80003170));
    CHECK(fs.at(0x80003180).falls_into == 0x80003184 && fs.at(0x80003180).insns.size() == 1);
    CHECK(fs.at(0x800031A0).calls.empty() && fs.at(0x800031A0).insns.size() == 3);
    CHECK(fs.at(0x800031E0).insns.size() == 3);
    CHECK(fs.at(0x800031C0).insns.size() == 3 && fs.at(0x800031CC).insns.size() == 1);
    CHECK(fs.at(0x80003210).itails == (std::vector<uint32_t>{0x80003218}));
    CHECK(fs.at(0x80003220).tails == (std::set<uint32_t>{0x8000322C}) && fs.at(0x80003220).insns.size() == 2);
    CHECK(fs.at(0x80003240).itails == (std::vector<uint32_t>{0x80003248}));
    CHECK(cfg.suspects().empty());
    CHECK(cfg.rejected().empty());

    const auto cov = cfg.coverage();
    CHECK(cov.size() == 1);
    if (cov.size() == 1) {
        CHECK(cov[0].code == 53);
        CHECK(cov[0].dead == 4);  // 800031E8, the leftover blr at 80003228, the epilogue at 8000324C
        CHECK(cov[0].unknown == 0);
        CHECK(cov[0].padding == 128 - 57);
    }
    CHECK(cfg.to_json().contains("\"falls_into\": \"0x80003184\""));
    CHECK(percent(1, 3, 2) == "33.33%" && percent(2, 3, 0) == "67%" && percent(0, 0, 1) == "n/a");

    // Weak evidence that reaches an invalid word is rejected: a data pointer
    // to a clean boundary whose code runs into a reserved encoding.
    Program q;
    q.word(0x80003260, Program::li(3, 1));
    q.word(0x80003264, 0x7C83202F);  // lwzx with the record bit: invalid
    q.word(0x80005020, 0x80003260);
    auto dol2 = image_of(q.bytes);
    CHECK(dol2.has_value());
    if (!dol2) return;
    Cfg cfg2(*dol2);
    cfg2.run();
    CHECK(!cfg2.functions().contains(0x80003260));
    CHECK(cfg2.rejected() == (std::vector<uint32_t>{0x80003260}));
    CHECK(cfg2.coverage()[0].unknown == 2);
}

// Switches found in Punch-Out!!: each case adds one function at 0x80003260,
// reached through a pointer in data (0x80005048), with its table at
// 0x80005040 (two entries). `run` returns that function's tables.
struct SwitchCase {
    std::vector<std::pair<uint32_t, uint32_t>> code;
    std::vector<uint32_t> table;
    std::vector<std::pair<uint32_t, uint32_t>> extra_data = {};
};

std::optional<Function> run_switch(const SwitchCase& c, std::vector<uint32_t>* starts = nullptr) {
    Program p;
    for (const auto& [a, w] : c.code) p.word(a, w);
    for (size_t k = 0; k < c.table.size(); ++k) p.word(0x80005040 + 4 * static_cast<uint32_t>(k), c.table[k]);
    p.word(0x80005048, 0x80003260);
    for (const auto& [a, w] : c.extra_data) p.word(a, w);
    auto dol = image_of(p.bytes);
    if (!dol) return std::nullopt;
    Cfg cfg(*dol);
    cfg.run();
    if (starts)
        for (const auto& [s, f] : cfg.functions()) starts->push_back(s);
    auto it = cfg.functions().find(0x80003260);
    if (it == cfg.functions().end()) return std::nullopt;
    return it->second;
}

bool proven_two(const std::optional<Function>& f, uint32_t c0, uint32_t c1) {
    return f && f->jtabs.size() == 1 && f->jtabs[0].proven && f->jtabs[0].table == 0x80005040 &&
           f->jtabs[0].entries == std::vector<uint32_t>{c0, c1};
}

// The lifter on the synthetic program: control flow (its semantics are the
// differential test's job, qilin_difftest).
void test_lift() {
    const Program p;
    auto dol = image_of(p.bytes);
    CHECK(dol.has_value());
    if (!dol) return;
    Cfg cfg(*dol);
    cfg.run();
    const auto& fs = cfg.functions();
    auto lifted = [&](uint32_t a) { return lift(lift_input(cfg, fs.at(a))); };
    const Lifted entry = lifted(0x80003100);
    CHECK(entry.ok);
    CHECK(entry.code.contains("void fn_80003100(Cpu& c)"));
    CHECK(entry.code.contains("fn_80003140(c);"));          // a call
    CHECK(entry.code.contains("fn_800031C0(c); return;"));  // the tail call
    const Lifted sw = lifted(0x80003140);
    CHECK(sw.ok);
    CHECK(sw.code.contains("switch (ctr) { case 0x80003160u: goto L_80003160; case 0x80003168u: goto L_80003168; case 0x80003178u: goto L_80003178;"));
    const Lifted pc = lifted(0x800031A0);  // the get-PC idiom: LR gets the next address, no call
    CHECK(pc.ok && pc.code.contains("lr = 0x800031A4u;") && !pc.code.contains("fn_800031A4"));
    const Lifted itail = lifted(0x80003210);
    CHECK(itail.ok && itail.code.contains("c.hooks->call(c, ctr & ~3u); return;"));
    const Lifted chain = lifted(0x80003180);  // falls into the next entry point
    CHECK(chain.ok && chain.code.contains("fn_80003184(c); return;"));
    // Floating point: ps0 locals, single-precision results in both halves.
    LiftInput fp;
    fp.start = 0x80003000;
    fp.insns = {{0x80003000, ppc::decode(0xFC21102Au)},   // fadd f1,f1,f2
                {0x80003004, ppc::decode(0xEC6400B2u)},   // fmuls f3,f4,f2
                {0x80003008, ppc::decode(0x4E800020u)}};  // blr
    const Lifted fl = lift(fp);
    CHECK(fl.ok && fl.code.contains("f1 = fp::flush(fp::add(f1, f2));"));
    CHECK(fl.code.contains("fp::single(fp::mul(f4, fp::round25(f2)))") && fl.code.contains("p3 = t;"));
    // Outside the slice: the reason, and where.
    LiftInput ps;
    ps.start = 0x80003000;
    ps.insns = {{0x80003000, ppc::decode(0x100327ECu)}, {0x80003004, ppc::decode(0x4E800020u)}};  // dcbz_l r3,r4; blr
    const Lifted no = lift(ps);
    CHECK(!no.ok && no.why == "locked cache (dcbz_l)" && no.why_at == 0x80003000);
    // Paired singles: both halves from the old values, then written.
    LiftInput pa;
    pa.start = 0x80003000;
    pa.insns = {{0x80003000, ppc::decode(0x1021102Au)}, {0x80003004, ppc::decode(0x4E800020u)}};  // ps_add f1,f1,f2; blr
    const Lifted pl = lift(pa);
    CHECK(pl.ok && pl.code.contains("const double t0 = fp::single(fp::add(f1, f2)); const double t1 = fp::single(fp::add(p1, p2)); f1 = t0; p1 = t1;"));
    std::string why;
    CHECK(!in_slice(ppc::decode(0x7C632614u), &why) && why.contains("overflow-enable"));  // addo r3,r3,r4
}

// The floating-point primitives lifted code and the differential test's
// reference both use (rt::fp), against known answers.
void test_fp() {
    namespace fp = ::qilin::rt::fp;
    auto b = [](double d) { return fp::bits(d); };
    auto d = [](uint64_t x) { return fp::from_bits(x); };
    // GQR quantisation (psq_l / psq_st): types 4 u8, 5 u16, 6 s8, 7 s16, 0 float;
    // the 6-bit scale is signed (63 means -1), loads multiply by 2^-s, stores by 2^s.
    CHECK(fp::dequantize(4, 0, 0xFF) == 255.0 && fp::dequantize(6, 0, 0x80) == -128.0);
    CHECK(fp::dequantize(5, 4, 4096) == 256.0 && fp::dequantize(7, 63, 0xFFFF) == -2.0);
    CHECK(fp::dequantize(7, 8, 0x0180) == 1.5 && fp::dequantize(0, 17, 0x3F800000u) == 1.0);  // float ignores the scale
    CHECK(fp::quantize(7, 0, 1e6) == 0x7FFF && fp::quantize(7, 0, -1e6) == 0x8000);              // clamped
    CHECK(fp::quantize(6, 0, -200.0) == 0x80 && fp::quantize(4, 0, -3.0) == 0 && fp::quantize(5, 0, 70000.0) == 0xFFFF);
    CHECK(fp::quantize(6, 0, 2.9) == 2 && fp::quantize(6, 0, -2.9) == 0xFE);                     // toward zero
    CHECK(fp::quantize(4, 1, 3.0) == 6 && fp::quantize(7, 63, 9.0) == 4);                         // 2^1, 2^-1 (4.5 → 4)
    CHECK(fp::quantize(7, 0, std::numeric_limits<double>::quiet_NaN()) == 0);
    CHECK(fp::quantize(0, 0, 1.0) == 0x3F800000u && fp::quantize(0, 0, -0.0) == 0x80000000u);
    CHECK(fp::quantize(0, 0, d(0x3800000000000000ull)) == 0 && fp::quantize(0, 0, -d(0x3800000000000000ull)) == 0x80000000u);  // 2^-127: single subnormal → signed zero
    CHECK(fp::quantize(0, 0, d(0x3810000000000000ull)) == 0x00800000u);                          // 2^-126: smallest normal kept
    // frsqrte: input and Broadway's result, from the Dolphin project's hardware-derived
    // unit tests (Source/UnitTests/Common/FloatUtilsTest.cpp, Core/PowerPC/TestValues.h).
    static const std::pair<uint64_t, uint64_t> rsqrt[] = {
        {0x0000000000000000ull, 0x7FF0000000000000ull}, {0x0000000000000001ull, 0x617FFE8000000000ull}, {0x0000000001000000ull, 0x60BFFE8000000000ull},
        {0x000FFFFFFFFFFFFFull, 0x5FE000082C000000ull}, {0x0010000000000000ull, 0x5FDFFE8000000000ull}, {0x0010000000000002ull, 0x5FDFFE8000000000ull},
        {0x3FF0000000000000ull, 0x3FEFFE8000000000ull}, {0x7FEFFFFFFFFFFFFFull, 0x1FF000082C000000ull}, {0x7FF0000000000000ull, 0x0000000000000000ull},
        {0x7FF0000000000001ull, 0x7FF8000000000001ull}, {0x7FF7FFFFFFFFFFFFull, 0x7FFFFFFFFFFFFFFFull}, {0x7FF8000000000000ull, 0x7FF8000000000000ull},
        {0x7FFFFFFFFFFFFFFFull, 0x7FFFFFFFFFFFFFFFull}, {0x8000000000000000ull, 0xFFF0000000000000ull}, {0x8000000000000001ull, 0x7FF8000000000000ull},
        {0x8000000001000000ull, 0x7FF8000000000000ull}, {0x800FFFFFFFFFFFFFull, 0x7FF8000000000000ull}, {0x8010000000000000ull, 0x7FF8000000000000ull},
        {0x8010000000000002ull, 0x7FF8000000000000ull}, {0xBFF0000000000000ull, 0x7FF8000000000000ull}, {0xFFEFFFFFFFFFFFFFull, 0x7FF8000000000000ull},
        {0xFFF0000000000000ull, 0x7FF8000000000000ull}, {0xFFF0000000000001ull, 0xFFF8000000000001ull}, {0xFFF7FFFFFFFFFFFFull, 0xFFFFFFFFFFFFFFFFull},
        {0xFFF8000000000000ull, 0xFFF8000000000000ull}, {0xFFFFFFFFFFFFFFFFull, 0xFFFFFFFFFFFFFFFFull}, {0x3800000000000000ull, 0x43E69FA000000000ull},
        {0x3810000000000000ull, 0x43DFFE8000000000ull}, {0xB800000000000000ull, 0x7FF8000000000000ull}, {0xB810000000000000ull, 0x7FF8000000000000ull},
        {0x3800123456789ABCull, 0x43E6936060000000ull}, {0x3810123456789ABCull, 0x43DFED3070000000ull}, {0xB800123456789ABCull, 0x7FF8000000000000ull},
        {0xB810123456789ABCull, 0x7FF8000000000000ull}, {0x3680000000000000ull, 0x44A69FA000000000ull}, {0x36A0000000000000ull, 0x44969FA000000000ull},
        {0x36B0000000000000ull, 0x448FFE8000000000ull}, {0xB680000000000000ull, 0x7FF8000000000000ull}, {0xB6A0000000000000ull, 0x7FF8000000000000ull},
        {0xB6B0000000000000ull, 0x7FF8000000000000ull}, {0x3680123456789ABCull, 0x44A6936060000000ull}, {0x36A0123456789ABCull, 0x4496936060000000ull},
        {0x36B0123456789ABCull, 0x448FED3070000000ull}, {0xB680123456789ABCull, 0x7FF8000000000000ull}, {0xB6A0123456789ABCull, 0x7FF8000000000000ull},
        {0xB6B0123456789ABCull, 0x7FF8000000000000ull}, {0x47C0000000000000ull, 0x3C069FA000000000ull}, {0x47D0000000000000ull, 0x3BFFFE8000000000ull},
        {0xC7C0000000000000ull, 0x7FF8000000000000ull}, {0xC7D0000000000000ull, 0x7FF8000000000000ull}, {0x37F0000000000000ull, 0x43EFFE8000000000ull},
        {0x37E0000000000000ull, 0x43F69FA000000000ull}, {0xB7F0000000000000ull, 0x7FF8000000000000ull}, {0xB7E0000000000000ull, 0x7FF8000000000000ull},
        {0x3FF8000000000000ull, 0x3FEA204000000000ull}, {0x408F400000000000ull, 0x3FA0310800000000ull}, {0xC008000000000000ull, 0x7FF8000000000000ull}};
    for (const auto& [in, want] : rsqrt) {
        if (b(fp::estimate_rsqrt(d(in))) != want) std::println(stderr, "  frsqrte({:016X}) = {:016X}, not {:016X}", in, b(fp::estimate_rsqrt(d(in))), want);
        CHECK(b(fp::estimate_rsqrt(d(in))) == want);
    }
    CHECK(b(fp::estimate_reciprocal(1.0)) == 0x3FEFFF0000000000ull);  // the table's first entry, by hand
    // fmadds rounds once: the case found in Mario Strikers Charged, where a double fma
    // rounded again to single gives 0xBF55BF18 instead of hardware's 0xBF55BF17.
    const double ma = fp::load_single(0x42480000u), mc = fp::load_single(0xBC88CC38u), mb = fp::load_single(0x1B1C72A0u);
    CHECK(fp::store_single(fp::single(fp::madd_single(ma, mc, mb, false))) == 0xBF55BF17u);
    CHECK(fp::store_single(static_cast<double>(static_cast<float>(std::fma(ma, mc, mb)))) == 0xBF55BF18u);
    // lfs / stfs: the manual's bitwise conversions.
    CHECK(fp::load_single(0x3F800000u) == 1.0);
    CHECK(b(fp::load_single(0x7F800001u)) == 0x7FF0000020000000ull);  // a signalling NaN stays signalling
    CHECK(b(fp::load_single(0x00000001u)) == 0x36A0000000000000ull);  // the smallest subnormal single, normalised
    CHECK(fp::store_single(1.0) == 0x3F800000u);
    CHECK(fp::store_single(d(0x36A0000000000000ull)) == 0x00000001u);  // 2^-149
    CHECK(fp::store_single(d(0x36B0000000000000ull)) == 0x00000002u);  // 2^-148
    CHECK(fp::store_single(d(0x3FF0000010000001ull)) == 0x3F800000u);  // truncates, doesn't round
    // frC's 25-bit rounding.
    CHECK(b(fp::round25(d(0x3FF0000004000000ull))) == 0x3FF0000000000000ull);
    CHECK(b(fp::round25(d(0x3FF0000008000000ull))) == 0x3FF0000010000000ull);
    // fctiw / fctiwz.
    CHECK(b(fp::to_int(3.7, true)) == 0xFFF8000000000003ull);
    CHECK(b(fp::to_int(2.5, false)) == 0xFFF8000000000002ull);  // ties to even
    CHECK(b(fp::to_int(-0.5, true)) == 0xFFF8000100000000ull);  // negative, converts to zero
    CHECK(b(fp::to_int(1e10, true)) == 0xFFF800007FFFFFFFull);
    CHECK(b(fp::to_int(-1e10, true)) == 0xFFF8000080000000ull);
    CHECK(b(fp::to_int(d(fp::kDefaultNan), true)) == 0xFFF8000080000000ull);
    // NaNs: the first NaN operand made quiet, else the default NaN (positive, unlike x86's).
    CHECK(b(fp::add(d(0x7FF0000000000001ull), 1.0)) == 0x7FF8000000000001ull);
    CHECK(b(fp::add(1.0, d(0xFFF8000000000005ull))) == 0xFFF8000000000005ull);
    CHECK(b(fp::sub(std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity())) == fp::kDefaultNan);
    CHECK(b(fp::madd(1.0, d(0x7FF8000000000003ull), d(0x7FF8000000000002ull), true)) == 0x7FF8000000000002ull);  // b before c, unnegated
    // FPSCR[NI]: subnormal results become signed zeros.
    CHECK(b(fp::flush(d(0x8000000000000001ull))) == 0x8000000000000000ull);
    CHECK(b(fp::single(d(0xB800000000000000ull))) == 0x8000000000000000ull);  // -2^-127: a subnormal single
    CHECK(fp::single(d(0x3810000000000000ull)) == d(0x3810000000000000ull));   // 2^-126: the smallest normal single
    CHECK(fp::compare(1.0, d(fp::kDefaultNan)) == 1 && fp::compare(1.0, 2.0) == 8 && fp::compare(-0.0, 0.0) == 2);
}

void test_cfg_switches() {
    using P = Program;
    const uint32_t blr = 0x4E800020, mtctr_r0 = 0x7C0903A6, bctr = 0x4E800420;

    // A word in data that happens to equal a case label must not make the
    // label a function: that would cut the switch's function short.
    {
        const SwitchCase c{{{0x80003260, 0x28030001},                            // cmplwi r3,1
                            {0x80003264, P::bc(0x80003264, 12, 1, 0x80003284)},  // bgt default
                            {0x80003268, 0x3C808000},                            // lis r4,0x8000
                            {0x8000326C, 0x5460103A},                            // slwi r0,r3,2
                            {0x80003270, 0x38845040},                            // addi r4,r4,0x5040
                            {0x80003274, 0x7C04002E},                            // lwzx r0,r4,r0
                            {0x80003278, mtctr_r0},
                            {0x8000327C, bctr},
                            {0x80003280, P::li(3, 0)},
                            {0x80003284, blr},
                            {0x80003288, P::li(3, 1)},
                            {0x8000328C, P::b(0x8000328C, 0x80003284)}},
                           {0x80003280, 0x80003288},
                           {{0x80005050, 0x80003288}}};  // the stray "pointer"
        std::vector<uint32_t> starts;
        const auto f = run_switch(c, &starts);
        CHECK(proven_two(f, 0x80003280, 0x80003288));
        CHECK(std::ranges::find(starts, 0x80003288u) == starts.end());
    }
    // The bound check after the shift, and the index register reused for the
    // table's address after the check.
    {
        const SwitchCase c{{{0x80003260, 0x5469103A},                            // slwi r9,r3,2
                            {0x80003264, 0x28030001},                            // cmplwi r3,1
                            {0x80003268, P::bc(0x80003268, 12, 1, 0x80003288)},  // bgt default
                            {0x8000326C, 0x3C608000},                            // lis r3,0x8000
                            {0x80003270, 0x38635040},                            // addi r3,r3,0x5040
                            {0x80003274, 0x7C63482E},                            // lwzx r3,r3,r9
                            {0x80003278, 0x7C6903A6},                            // mtctr r3
                            {0x8000327C, bctr},
                            {0x80003280, P::li(3, 0)},
                            {0x80003284, blr},
                            {0x80003288, P::li(3, 1)},
                            {0x8000328C, blr}},
                           {0x80003280, 0x80003288}};
        CHECK(proven_two(run_switch(c), 0x80003280, 0x80003288));
        // ... but not if the index changes between the shift and the check.
        SwitchCase d = c;
        d.code.insert(d.code.begin() + 1, {0x80003264, 0x38630001});  // addi r3,r3,1 (overrides the cmplwi)
        d.code.erase(d.code.begin() + 2);
        d.code.push_back({0x80003290, 0x28030001});  // keep a check, but out of line
        const auto g = run_switch(d);
        CHECK(g && (g->jtabs.empty() || !g->jtabs[0].proven));
    }
    // A loop whose table base is set (lis r31) after an earlier, unrelated use
    // of r31: constant from the loop's head on.
    const std::vector<std::pair<uint32_t, uint32_t>> loop_base = {
        {0x80003260, P::li(31, 0)},                         // li r31,0
        {0x80003264, 0x7FE3FB78},                           // mr r3,r31
        {0x80003268, 0x3FE08000},                           // lis r31,0x8000 (the region's head)
        {0x8000326C, 0x28040001},                           // cmplwi r4,1 (loop top)
        {0x80003270, P::bc(0x80003270, 12, 1, 0x80003294)}, // bgt latch
        {0x80003274, 0x5480103A},                           // slwi r0,r4,2
        {0x80003278, 0x38BF5040},                           // addi r5,r31,0x5040
        {0x8000327C, 0x7CA5002E},                           // lwzx r5,r5,r0
        {0x80003280, 0x7CA903A6},                           // mtctr r5
        {0x80003284, bctr},
        {0x80003288, P::li(3, 0)},
        {0x8000328C, P::b(0x8000328C, 0x80003294)},
        {0x80003290, P::li(3, 1)},
        {0x80003294, 0x38840001},                           // addi r4,r4,1 (latch)
        {0x80003298, 0x2C040004},                           // cmpwi r4,4
        {0x8000329C, P::bc(0x8000329C, 12, 0, 0x8000326C)}, // blt loop top
        {0x800032A0, blr}};
    CHECK(proven_two(run_switch({loop_base, {0x80003288, 0x80003290}}), 0x80003288, 0x80003290));
    {
        SwitchCase c{loop_base, {0x80003288, 0x80003290}};
        c.code.push_back({0x80003290, 0x3BE00000});  // case 1 rewrites r31 inside the loop
        const auto f = run_switch(c);
        CHECK(f && (f->jtabs.empty() || !f->jtabs[0].proven));
    }
    // A loop with a strength-reduced index: the table is indexed by r19 (+4 a
    // turn) and bounds-checked on r24 (+1 a turn).
    const std::vector<std::pair<uint32_t, uint32_t>> loop_scaled = {
        {0x80003260, P::li(24, 0)},
        {0x80003264, P::li(19, 0)},
        {0x80003268, 0x28180001},                           // cmplwi r24,1 (loop top)
        {0x8000326C, P::bc(0x8000326C, 12, 1, 0x80003290)}, // bgt latch
        {0x80003270, 0x3C608000},                           // lis r3,0x8000
        {0x80003274, 0x38635040},                           // addi r3,r3,0x5040
        {0x80003278, 0x7C63982E},                           // lwzx r3,r3,r19
        {0x8000327C, 0x7C6903A6},                           // mtctr r3
        {0x80003280, bctr},
        {0x80003284, P::li(5, 0)},
        {0x80003288, P::b(0x80003288, 0x80003290)},
        {0x8000328C, P::li(5, 1)},
        {0x80003290, 0x3B180001},                           // addi r24,r24,1
        {0x80003294, 0x3A730004},                           // addi r19,r19,4
        {0x80003298, 0x2C180007},                           // cmpwi r24,7
        {0x8000329C, P::bc(0x8000329C, 12, 0, 0x80003268)}, // blt loop top
        {0x800032A0, blr}};
    CHECK(proven_two(run_switch({loop_scaled, {0x80003284, 0x8000328C}}), 0x80003284, 0x8000328C));
    {
        SwitchCase c{loop_scaled, {0x80003284, 0x8000328C}};
        c.code.push_back({0x80003294, 0x3A730008});  // r19 steps by 8: not 4 * r24
        const auto f = run_switch(c);
        CHECK(f && f->jtabs.empty());
    }
}



// Poll loops (idle.hpp): waiting on memory, not scanning it.
void test_poll_loops() {
    using namespace qilin;
    const auto loop = [](std::initializer_list<uint32_t> words) {
        std::vector<std::pair<uint32_t, ppc::Insn>> v;
        uint32_t a = 0x80001000;
        for (uint32_t w : words) v.emplace_back(a, ppc::decode(w)), a += 4;
        return poll_loop(v, 0x80001000, a - 4, [](uint32_t, RegEffects&) { return false; });
    };
    // lwz r0,-14408(r13); cmpwi r0,0; beq back: waits for a flag.
    CHECK(loop({0x800DC7B8, 0x2C000000, 0x4182FFF8}));
    // A local kept on its own frame doesn't change that: + stw r0,8(r1).
    CHECK(loop({0x800DC7B8, 0x90010008, 0x2C000000, 0x4082FFF4}));
    // lbzu r0,1(r3); cmpwi; bne back: a scan (r3 advances).
    CHECK(!loop({0x8C030001, 0x2C000000, 0x4082FFF8}));
    // lbz r0,0(r3); addi r3,r3,1; cmpwi; bne back: the same scan, spelt out.
    CHECK(!loop({0x88030000, 0x38630001, 0x2C000000, 0x4082FFF4}));
    // A store anywhere but the frame: stw r0,0(r4).
    CHECK(!loop({0x800DC7B8, 0x90040000, 0x2C000000, 0x4082FFF4}));
    // A list walk through a local: lwz r5,8(r1); lwz r4,0(r5); stw r4,8(r1); cmpwi; bne back.
    CHECK(!loop({0x80A10008, 0x80850000, 0x90810008, 0x2C000000, 0x4082FFF0}));
    // A list walk where the write to r3 is on another path: cmpwi r31,0; bne +12;
    // li r3,1; b out; lwz r3,0(r3); cmpwi r3,0; bne back.
    CHECK(!loop({0x2C1F0000, 0x4082000C, 0x38600001, 0x48000014, 0x80630000, 0x2C030000, 0x4082FFE8}));
    // bdnz counts down CTR: a delay loop, not a poll.
    CHECK(!loop({0x800DC7B8, 0x4200FFF8}));
}

}  // namespace

void test_assets() {
    using namespace qilin;
    const auto be = [](std::vector<uint8_t>& v, uint32_t x, int n) {
        for (int i = n - 1; i >= 0; --i) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
    };
    const auto text = [](std::vector<uint8_t>& v, std::string_view s) { v.insert(v.end(), s.begin(), s.end()); };

    // Yaz0: two literals, then eight bytes copied from two back ("abababababab"
    // overlapping its own output); then the long form (N = 0: third byte + 0x12).
    std::vector<uint8_t> y;
    text(y, "Yaz0");
    be(y, 10 + 19, 4);
    be(y, 0, 4), be(y, 0, 4);
    y.insert(y.end(), {0b11010000, 'a', 'b', 0x60, 0x01, 'x', 0x00, 0x00, 0x00});
    auto out = assets::yaz0_decode(y);
    CHECK(out && out->size() == 29);
    if (out) {
        CHECK(std::string(out->begin(), out->begin() + 10) == "ababababab");
        CHECK((*out)[10] == 'x' && (*out)[28] == 'x' && (*out)[27] == 'x');
    }
    y.resize(y.size() - 2);  // cut short: an error, not a short result
    CHECK(!assets::yaz0_decode(y));
    std::vector<uint8_t> early;  // a copy from before the start
    text(early, "Yaz0");
    be(early, 4, 4), be(early, 0, 4), be(early, 0, 4);
    early.insert(early.end(), {0x00, 0x20, 0x05});
    CHECK(!assets::yaz0_decode(early));

    // SARC, big-endian: two named files.
    std::vector<uint8_t> sarc;
    text(sarc, "SARC");
    be(sarc, 0x14, 2), be(sarc, 0xFEFF, 2), be(sarc, 0x58 + 8, 4), be(sarc, 0x58, 4), be(sarc, 0x0100, 2), be(sarc, 0, 2);
    text(sarc, "SFAT");
    be(sarc, 0x0C, 2), be(sarc, 2, 2), be(sarc, 0x65, 4);
    be(sarc, 0x1111, 4), be(sarc, 0x01000000, 4), be(sarc, 0, 4), be(sarc, 4, 4);
    be(sarc, 0x2222, 4), be(sarc, 0x01000002, 4), be(sarc, 4, 4), be(sarc, 7, 4);
    text(sarc, "SFNT");
    be(sarc, 8, 2), be(sarc, 0, 2);
    text(sarc, std::string_view("a.bin\0\0\0dir/b\0\0\0", 16));
    CHECK(sarc.size() == 0x58);
    text(sarc, "ABCDxyz");
    sarc.push_back(0);
    auto files = assets::sarc_files(sarc);
    CHECK(files && files->size() == 2);
    if (files && files->size() == 2) {
        CHECK((*files)[0].name == "a.bin" && (*files)[0].hash == 0x1111);
        CHECK(std::string((*files)[0].data.begin(), (*files)[0].data.end()) == "ABCD");
        CHECK((*files)[1].name == "dir/b" && (*files)[1].data.size() == 3 && (*files)[1].data[0] == 'x');
    }
    sarc[0x3F] = 0x40;  // the second file's end past the archive
    CHECK(!assets::sarc_files(sarc));

    // Gfx2: a vertex program block of eight bytes, then the end.
    std::vector<uint8_t> g;
    text(g, "Gfx2");
    be(g, 0x20, 4), be(g, 7, 4), be(g, 1, 4), be(g, 2, 4), be(g, 0, 4), be(g, 0, 4), be(g, 0, 4);
    const auto block = [&](uint32_t type, uint32_t size) {
        text(g, "BLK{");
        be(g, 0x20, 4), be(g, 1, 4), be(g, 0, 4), be(g, type, 4), be(g, size, 4), be(g, 0, 4), be(g, 3, 4);
        for (uint32_t i = 0; i < size; ++i) g.push_back(static_cast<uint8_t>(i));
    };
    block(assets::kGfx2VertexProgram, 8);
    block(assets::kGfx2End, 0);
    auto blocks = assets::gfx2_blocks(g);
    CHECK(blocks && blocks->size() == 2);
    if (blocks && blocks->size() == 2)
        CHECK((*blocks)[0].type == assets::kGfx2VertexProgram && (*blocks)[0].data.size() == 8 && (*blocks)[0].index == 3);
    g.resize(g.size() - 0x20);  // no end block
    CHECK(!assets::gfx2_blocks(g));
    CHECK(assets::magic(std::vector<uint8_t>{0x01, 'A', 'B', 'C'}) == "01414243");

    // Gfx2 shaders: a pixel shader's header (its program's size at 0xA4) and
    // its program, with a padding block between.
    std::vector<uint8_t> ps;
    g.clear();
    text(g, "Gfx2");
    be(g, 0x20, 4), be(g, 7, 4), be(g, 1, 4), be(g, 2, 4), be(g, 0, 4), be(g, 0, 4), be(g, 0, 4);
    block(assets::kGfx2PixelHeader, 0xC0);
    block(assets::kGfx2Pad, 4);
    block(assets::kGfx2PixelProgram, 16);
    block(assets::kGfx2End, 0);
    auto gs = assets::gfx2_shaders(g);
    CHECK(gs && gs->size() == 1);
    if (gs && gs->size() == 1)
        CHECK((*gs)[0].kind == assets::ShaderKind::Pixel && !(*gs)[0].little_endian && (*gs)[0].header.size() == 0xAC &&
              (*gs)[0].program.size() == 16);

    // BAHS, little-endian: a name, then two records (a vertex shader and a
    // pixel shader), each a structure with its program after it.
    const auto le = [](std::vector<uint8_t>& v, uint32_t x) {
        for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
    };
    const auto record = [&](std::vector<uint8_t>& v, uint32_t kind, uint32_t size_at, uint32_t program_bytes) {
        const uint32_t body = size_at + 8 + 4 + program_bytes;  // the structure, 4 bytes more, the program
        le(v, 16 + body), le(v, kind), le(v, 0), le(v, body);
        const size_t start = v.size();
        v.resize(start + body, 0);
        for (int i = 0; i < 4; ++i) v[start + size_at + i] = static_cast<uint8_t>(program_bytes >> (8 * i));
        for (int i = 0; i < 4; ++i) v[start + size_at + 4 + i] = static_cast<uint8_t>((size_at + 12) >> (8 * i));
        for (uint32_t i = 0; i < program_bytes; ++i) v[start + size_at + 12 + i] = static_cast<uint8_t>(0xA0 + i);
    };
    std::vector<uint8_t> records;
    record(records, 0, 0xD0, 8);
    record(records, 1, 0xA4, 12);
    std::vector<uint8_t> bahs;
    text(bahs, "BAHS");
    le(bahs, 9), le(bahs, 0), le(bahs, 1), le(bahs, 0), le(bahs, 2);
    bahs.push_back('t'), bahs.push_back(0);
    le(bahs, static_cast<uint32_t>(8 + records.size())), le(bahs, 2);
    bahs.insert(bahs.end(), records.begin(), records.end());
    const uint32_t total = static_cast<uint32_t>(bahs.size());
    for (int i = 0; i < 4; ++i) bahs[8 + i] = static_cast<uint8_t>(total >> (8 * i));
    auto bs = assets::bahs_shaders(bahs);
    CHECK(bs && bs->size() == 2);
    if (bs && bs->size() == 2) {
        CHECK((*bs)[0].kind == assets::ShaderKind::Vertex && (*bs)[0].program.size() == 8 && (*bs)[0].program[0] == 0xA0);
        CHECK((*bs)[1].kind == assets::ShaderKind::Pixel && (*bs)[1].program.size() == 12 && (*bs)[1].program[11] == 0xAB);
        CHECK((*bs)[1].little_endian && (*bs)[1].header.size() == 0xAC);
    }
    bahs[0x22 + 12] ^= 1;  // the first record's rest no longer its size less 16
    CHECK(!assets::bahs_shaders(bahs));
}

// Latte microcode, encoded by hand from the R700 ISA's tables: an ALU clause
// (a MOV of a literal, then a MUL by 0.5), a texture clause (SAMPLE) and the
// export that ends the program.
void test_latte() {
    using namespace qilin;
    std::vector<uint32_t> w(20, 0);  // 10 slots of 64 bits
    const auto slot = [&](size_t i, uint32_t a, uint32_t b) { w[2 * i] = a, w[2 * i + 1] = b; };
    slot(0, 4, (8u << 26) | (2u << 18));                       // ALU @4, 3 slots
    slot(1, 8, 1u << 23);                                      // TEX @8, 1 instruction
    slot(2, 0, (0u | 1u << 3 | 2u << 6 | 3u << 9) | 1u << 21 | 40u << 23);  // EXPORT_DONE R0.xyzw, END
    slot(4, 253u | 1u << 31, 25u << 7 | 1u << 4 | 1u << 21);  // MOV R1.x, literal.x ;
    slot(5, 0x3F800000, 0);                                    // the literals
    slot(6, 1u | 252u << 13 | 1u << 31, 1u << 7 | 1u << 4 | 1u << 21 | 1u << 29);  // MUL R1.y, R1.x, 0.5 ;
    slot(8, 16u | 1u << 16, 2u | 0u << 9 | 1u << 12 | 2u << 15 | 3u << 18);       // SAMPLE R2.xyzw, R1, t0 s0
    slot(9, 0u << 20 | 1u << 23 | 2u << 26 | 3u << 29, 0);
    std::vector<uint8_t> code;
    for (uint32_t x : w)
        for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>(x >> (8 * i)));
    auto p = latte::decode(code);
    CHECK(p.has_value());
    if (!p) {
        std::println(stderr, "  {}", p.error());
        return;
    }
    CHECK(p->cf.size() == 3 && p->clauses.size() == 2);
    CHECK(p->cf[0].format == latte::CfFormat::Alu && p->cf[0].count == 3);
    CHECK(p->cf[2].format == latte::CfFormat::Export && p->cf[2].end_of_program && p->cf[2].sel[3] == 3);
    const auto& alu = p->clauses[0].alu;
    CHECK(alu.size() == 2);
    if (alu.size() == 2) {
        CHECK(alu[0].literal_count == 1 && alu[0].literals[0] == 0x3F800000);
        CHECK(std::string_view(latte::alu_name(alu[0].insts[0])) == "MOV" && alu[0].insts[0].unit == 0);
        CHECK(std::string_view(latte::alu_name(alu[1].insts[0])) == "MUL" && alu[1].insts[0].dst_chan == 1 &&
              alu[1].insts[0].unit == 1 && alu[1].insts[0].src[1].sel == latte::kSrcHalf);
    }
    const auto& tex = p->clauses[1].tex;
    CHECK(tex.size() == 1 && tex[0].inst == 16 && tex[0].dst_gpr == 2 && tex[0].src_gpr == 1 && tex[0].src_sel[3] == 3);
    CHECK(latte::disassemble(*p).contains("SAMPLE R2.xyzw, R1, t0 s0"));

    // As a pixel shader with one input: a module (validated in full by
    // spirv-val over the game's programs; here, that it is made).
    latte::ShaderInfo info;
    info.stage = latte::Stage::Pixel;
    info.pixel_semantics = {0};
    auto spv = latte::to_spirv(*p, info);
    CHECK(spv && spv->size() > 50 && (*spv)[0] == 0x07230203u);
    if (const char* out = std::getenv("QILIN_SPIRV_TEST_OUT"); out && spv)
        std::ofstream(out, std::ios::binary).write(reinterpret_cast<const char*>(spv->data()), static_cast<std::streamsize>(spv->size() * 4));

    // A reserved ALU instruction, a clause past the end, no end at all: errors.
    auto bad = code;
    bad[6 * 8 + 4 + 1] = static_cast<uint8_t>((90u << 7) >> 8);  // MUL -> OP2 90 (reserved)
    bad[6 * 8 + 4] = static_cast<uint8_t>(((90u << 7) & 0x80) | 0x10);
    CHECK(!latte::decode(bad));
    bad = code;
    bad[0] = 9;  // the ALU clause at slot 9: runs past the end
    CHECK(!latte::decode(bad));
    bad.assign(code.begin(), code.begin() + 3 * 8);  // the control flow alone, its end cleared: runs off
    bad[2 * 8 + 6] &= static_cast<uint8_t>(~0x20);
    CHECK(!latte::decode(bad));
}

// Updates in place (accumulate.hpp): what a function moves on a step at a time.
void test_updates() {
    const uint32_t base = 0x80003100;
    const std::vector<uint32_t> code = {
        0xC0030008,  // lfs f0,8(r3)      a float field, added to
        0xEC00082A,  // fadds f0,f0,f1
        0xD0030008,  // stfs f0,8(r3)
        0xA883000C,  // lha r4,12(r3)     a timer: one less while it isn't zero
        0x2C040000,  // cmpi cr0,0,r4,0
        0x4182000C,  // bc 12,eq,+12
        0x3884FFFF,  // addi r4,r4,-1
        0xB083000C,  // sth r4,12(r3)
        0xC0430010,  // lfs f2,16(r3)     a copy to another field: not one
        0xD0430014,  // stfs f2,20(r3)
        0x80A30018,  // lwz r5,24(r3)     two fields summed: the one stored to
        0x80C3001C,  // lwz r6,28(r3)
        0x7CA53214,  // add r5,r5,r6
        0x90A30018,  // stw r5,24(r3)
        0xC0630020,  // lfs f3,32(r3)     set from another register after a call: not one
        0x48000011,  // bl +16
        0xD0630020,  // stfs f3,32(r3)
        0x4E800020,  // blr
        0x00000000,
        0x4E800020,  // the function called: blr
    };
    std::vector<uint8_t> bytes;
    for (const uint32_t w : code)
        for (int shift = 24; shift >= 0; shift -= 8) bytes.push_back(static_cast<uint8_t>(w >> shift));
    Image image;
    image.entry = base;
    CHECK(image.add({"text", true, base, static_cast<uint32_t>(bytes.size()), bytes}));
    Cfg cfg(image);
    cfg.run();
    const auto it = cfg.functions().find(base);
    CHECK(it != cfg.functions().end());
    if (it == cfg.functions().end()) return;
    const std::vector<Update> found = find_updates(cfg, it->second);
    CHECK(found.size() == 3);
    if (found.size() != 3) return;
    CHECK(found[0].load_at == base && found[0].store_at == base + 8 && found[0].width == UpdateWidth::f32 &&
          found[0].place == UpdatePlace::field && found[0].base == 3 && found[0].offset == 8 && found[0].added && !found[0].constant);
    CHECK(found[1].store_at == base + 0x1C && found[1].width == UpdateWidth::s16 && found[1].offset == 12 && found[1].constant && found[1].by == -1);
    CHECK(found[2].store_at == base + 0x34 && found[2].width == UpdateWidth::w32 && found[2].offset == 24 && found[2].added && !found[2].eased);
    CHECK(describe(found[1]).contains("r3+C") && describe(found[1]).contains("-1"));

    // Paired singles: two floats loaded, added to and stored back; one alone (W) the same.
    const std::vector<uint32_t> paired = {
        0xE0230000,  // psq_l f1,0(r3),0,0
        0x1021102A,  // ps_add f1,f1,f2
        0xF0230000,  // psq_st f1,0(r3),0,0
        0xE0238008,  // psq_l f1,8(r3),1,0
        0x1021102A,  // ps_add f1,f1,f2
        0xF0238008,  // psq_st f1,8(r3),1,0
        0xE0230010,  // psq_l f1,16(r3),0,0   stored elsewhere: not one
        0xF0230018,  // psq_st f1,24(r3),0,0
        0x4E800020,  // blr
    };
    std::vector<uint8_t> paired_bytes;
    for (const uint32_t w : paired)
        for (int shift = 24; shift >= 0; shift -= 8) paired_bytes.push_back(static_cast<uint8_t>(w >> shift));
    Image image2;
    image2.entry = base;
    CHECK(image2.add({"text", true, base, static_cast<uint32_t>(paired_bytes.size()), paired_bytes}));
    Cfg cfg2(image2);
    cfg2.run();
    const auto it2 = cfg2.functions().find(base);
    CHECK(it2 != cfg2.functions().end());
    if (it2 == cfg2.functions().end()) return;
    const std::vector<Update> found2 = find_updates(cfg2, it2->second);
    CHECK(found2.size() == 2);
    if (found2.size() != 2) return;
    CHECK(found2[0].width == UpdateWidth::pair && found2[0].offset == 0 && found2[0].store_at == base + 8 && found2[0].added);
    CHECK(found2[1].width == UpdateWidth::f32 && found2[1].offset == 8 && found2[1].store_at == base + 0x14);
    // A program without the engine's process profiles has nothing to pass through the runtime.
    CHECK(stepped_stores(cfg2).empty() && stepped_calls(cfg2).empty());
}

int main() {
    test_sha256();
    test_decoder();
    test_inflate();
    test_wua();
    test_rpx();
    test_rpx_import_placement();
    test_cfg();
    test_cfg_switches();
    test_lift();
    test_fp();
    test_poll_loops();
    test_updates();
    test_assets();
    test_latte();
    if (failures) {
        std::println(stderr, "{} check(s) failed", failures);
        return 1;
    }
    std::println("all tests passed");
    return 0;
}
