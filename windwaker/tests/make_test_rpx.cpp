// Writes a small Wii U program as an RPX, for the runtime's own test: it is
// lifted, built and run like the game (CMakeLists.txt), with no game files.
//
//   make_test_rpx <out.rpx> [missing]
//
// The program prints two lines through OSReport (an integer, a string and a
// double; then the sum of 1 to 10 from a counted loop) and returns 7. With
// "missing" it calls a function no library provides instead, which must stop
// the runtime by name.
//
// Its code is assembled by hand here. An imported function is reached the way
// a linker's trampoline reaches it: the import's address into CTR, then bctr.
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string_view>
#include <vector>

#include "rpx_builder.hpp"

using namespace qilin;
using namespace qilin::rpxb;

namespace {

constexpr uint32_t kText = 0x02000000, kData = 0x10000000, kImports = 0xC0000010, kImport = kImports + 0x18;

uint32_t bl(uint32_t pc, uint32_t to) { return 0x48000001u | ((to - pc) & 0x03FFFFFCu); }

void put_string(std::vector<uint8_t>& d, size_t at, std::string_view s) {
    std::memcpy(d.data() + at, s.data(), s.size());
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const bool missing = argc > 2 && std::string_view(argv[2]) == "missing";
    const char* const import_name = missing ? "OSNotThereYet" : "OSReport";

    const uint32_t sum = kText + 0x60, thunk = kText + 0x80;
    std::vector<uint8_t> text = be_words({
        0x9421FFF0,                    // 00 stwu r1,-16(r1)
        0x7C0802A6,                    // 04 mflr r0
        0x90010014,                    // 08 stw r0,20(r1)
        0x3C601000,                    // 0C lis r3,0x1000
        0x38630000,                    // 10 addi r3,r3,0x00: the first format
        0x3880002A,                    // 14 li r4,42
        0x3CA01000,                    // 18 lis r5,0x1000
        0x38A50040,                    // 1C addi r5,r5,0x40: "hello"
        0x3CE01000,                    // 20 lis r7,0x1000
        0xC8270060,                    // 24 lfd f1,0x60(r7): 2.5
        0x4CC63242,                    // 28 crset 6: floating-point arguments are passed
        bl(kText + 0x2C, thunk),       // 2C
        bl(kText + 0x30, sum),         // 30
        0x7C641B78,                    // 34 mr r4,r3
        0x3C601000,                    // 38 lis r3,0x1000
        0x38630020,                    // 3C addi r3,r3,0x20: the second format
        0x4CC63182,                    // 40 crclr 6
        bl(kText + 0x44, thunk),       // 44
        0x38600007,                    // 48 li r3,7
        0x80010014,                    // 4C lwz r0,20(r1)
        0x7C0803A6,                    // 50 mtlr r0
        0x38210010,                    // 54 addi r1,r1,16
        0x4E800020,                    // 58 blr
        0x00000000,                    // 5C padding
        0x38600000,                    // 60 sum: li r3,0
        0x3880000A,                    // 64 li r4,10
        0x7C8903A6,                    // 68 mtctr r4
        0x7C632214,                    // 6C add r3,r3,r4
        0x3884FFFF,                    // 70 subi r4,r4,1
        0x4200FFF8,                    // 74 bdnz 6C
        0x4E800020,                    // 78 blr
        0x00000000,                    // 7C padding
        0x3D80C000,                    // 80 thunk: lis r12,0xC000
        0x398C0000 | (kImport & 0xFFFF),  // 84 addi r12,r12,<the import>
        0x7D8903A6,                    // 88 mtctr r12
        0x4E800420,                    // 8C bctr
    });

    std::vector<uint8_t> data(0x68, 0);
    put_string(data, 0x00, "answer %d, %s, %.2f\n");
    put_string(data, 0x20, "sum %d\n");
    put_string(data, 0x40, "hello");
    put_be32(data, 0x60, 0x40040000);  // 2.5

    RpxBuilder b;
    b.entry = kText;
    b.secs.push_back({".text", kShtProgbits, kShfAlloc | kShfExec, kText, text});
    b.secs.back().zlib = true;
    b.secs.push_back({".rodata", kShtProgbits, kShfAlloc, kData, data});
    b.secs.push_back({".bss", kShtNobits, kShfAlloc | kShfWrite, kData + 0x100, {}, 0, 0, 0x100});
    // 4 .fimport_coreinit: the header and the library's name (24 bytes), then one slot of 8 per import.
    std::vector<uint8_t> imports = be_words({1, 0});
    for (const char ch : std::string_view("coreinit")) imports.push_back(static_cast<uint8_t>(ch));
    imports.resize(0x18 + 8, 0);
    b.secs.push_back({".fimport_coreinit", kShtRplImports, kShfAlloc | kShfExec, kImports, imports});
    // 5 .symtab, 6 .strtab
    std::vector<uint8_t> strings{0};
    const uint32_t name_at = static_cast<uint32_t>(strings.size());
    strings.insert(strings.end(), import_name, import_name + std::strlen(import_name) + 1);
    const uint32_t start_at = static_cast<uint32_t>(strings.size());
    for (const char ch : std::string_view("start")) strings.push_back(static_cast<uint8_t>(ch));
    strings.push_back(0);
    std::vector<uint8_t> symtab(3 * 16, 0);
    put_be32(symtab, 16, name_at), put_be32(symtab, 20, kImport), symtab[28] = 0x12, put_be16(symtab, 30, 4);
    put_be32(symtab, 32, start_at), put_be32(symtab, 36, kText), symtab[44] = 0x12, put_be16(symtab, 46, 1);
    b.secs.push_back({".symtab", kShtSymtab, kShfAlloc, 0xC0001000, symtab, 6});
    b.secs.push_back({".strtab", kShtStrtab, kShfAlloc, 0xC0002000, strings});
    b.secs.push_back({".rplcrcs", kShtRplCrcs, 0, 0, {}});
    std::vector<uint8_t> info(0x60, 0);
    put_be32(info, 0, 0xCAFE0402);
    put_be32(info, 0x2C, 0x10000);  // stack size
    b.secs.push_back({".rplfileinfo", kShtRplFileInfo, 0, 0, info});
    b.secs.push_back({".shstrtab", kShtStrtab, 0, 0xC0005000, {}});

    const std::vector<uint8_t> file = b.build();
    if (const auto check = Rpx::parse(file); !check) {
        std::fprintf(stderr, "make_test_rpx: what was built does not load: %s\n", check.error().c_str());
        return 1;
    }
    std::ofstream out(argv[1], std::ios::binary);
    out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
    out.close();
    if (!out) {
        std::fprintf(stderr, "make_test_rpx: cannot write %s\n", argv[1]);
        return 1;
    }
    return 0;
}
