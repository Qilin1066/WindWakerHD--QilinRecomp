// RPX / RPL (Wii U executable and library) loader.
//
// An RPX is a big-endian 32-bit PowerPC ELF with Nintendo's changes:
//
//   - no program headers: the loader works from the section headers alone;
//   - sections may be stored as zlib streams (flag 0x08000000), each led by
//     its inflated size;
//   - code is linked at 0x02000000, data at 0x10000000, and what only the
//     loader reads (symbols, strings, relocations, the import and export
//     tables) at 0xC0000000;
//   - four section types of its own: exports (0x80000001), imports
//     (0x80000002, one section per library: a game reaches Cafe OS through
//     these and nothing else), the sections' CRC-32s (0x80000003) and the
//     file information (0x80000004: sizes, stack and heap, the SDK version);
//   - it keeps its relocations, because the loader may place it anywhere.
//
// The loader inflates every section, checks each against its CRC-32, and
// builds the picture the analysis works from: the sections at their link
// addresses, the libraries imported and what is taken from each, the
// relocations by type. Runtime code: no std::format.
#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace qilin {

inline constexpr uint32_t kShtNull = 0, kShtProgbits = 1, kShtSymtab = 2, kShtStrtab = 3, kShtRela = 4,
                          kShtNobits = 8, kShtRplExports = 0x80000001, kShtRplImports = 0x80000002,
                          kShtRplCrcs = 0x80000003, kShtRplFileInfo = 0x80000004;
inline constexpr uint32_t kShfWrite = 1, kShfAlloc = 2, kShfExec = 4, kShfRplTls = 0x04000000,
                          kShfRplZlib = 0x08000000;

struct RpxSection {
    unsigned index = 0;
    std::string name;
    uint32_t type = 0, flags = 0;
    uint32_t address = 0;
    uint32_t size = 0;         // in memory (after inflating)
    uint32_t file_offset = 0;
    uint32_t file_size = 0;    // as stored
    uint32_t link = 0, info = 0, align = 0, entry_size = 0;
    uint32_t crc = 0;          // from the CRC section
    std::vector<uint8_t> data; // inflated; empty for a section with no bytes in the file

    bool compressed() const { return flags & kShfRplZlib; }
    bool code() const { return type == kShtProgbits && (flags & kShfExec); }
    uint32_t end() const { return address + size; }
    bool contains(uint32_t a) const { return a >= address && a - address < size; }
};

struct RpxSymbol {
    std::string name;
    uint32_t value = 0, size = 0;
    uint8_t type = 0;     // 0 none, 1 object, 2 function, 3 section, 4 file, 6 TLS
    uint8_t binding = 0;  // 0 local, 1 global, 2 weak
    uint16_t section = 0;
};

struct RpxReloc {
    uint32_t offset = 0;  // the address relocated
    uint32_t symbol = 0;  // index into the symbol table
    int32_t addend = 0;
    uint8_t type = 0;     // the ELF's R_PPC number
};

struct RpxImport {
    std::string library;           // "coreinit", "gx2", ...
    unsigned section = 0;
    bool data = false;             // a .dimport section (objects) rather than .fimport (functions)
    uint32_t count = 0;            // as the section's header states
    uint32_t signature = 0;
    std::vector<std::string> names;  // the symbols placed in this section
};

struct RpxExport {
    std::string name;
    uint32_t value = 0;
    bool data = false, tls = false;
};

// The file information section, version 0xCAFE0402.
struct RpxFileInfo {
    uint32_t version = 0;
    uint32_t text_size = 0, text_align = 0, data_size = 0, data_align = 0, load_size = 0, load_align = 0;
    uint32_t temp_size = 0, tramp_adjust = 0, sda_base = 0, sda2_base = 0, stack_size = 0;
    uint32_t flags = 0, heap_size = 0, min_version = 0;
    int32_t compression_level = 0;
    uint32_t cafe_sdk_version = 0, cafe_sdk_revision = 0;
    std::vector<std::string> tags;  // strings the linker left at the tag offset
};

// Executables this port supports, recognised by the SHA-256 of the RPX.
struct KnownBuild {
    std::string_view sha256;
    std::string_view title_id;
    unsigned version;
    std::string_view title;
};
const KnownBuild* known_build(std::string_view sha256_hex);

class Rpx {
public:
    // Errors (unreadable file, not an RPX, a section that does not inflate or
    // fails its CRC, tables that point outside themselves, ...) come back as a
    // message, never a crash.
    static std::expected<Rpx, std::string> load(const std::filesystem::path& path);
    static std::expected<Rpx, std::string> parse(std::span<const uint8_t> file);

    std::vector<RpxSection> sections;  // every header, in file order (index 0 is the null section)
    uint32_t entry = 0;
    uint16_t elf_type = 0;
    uint32_t file_size = 0;
    std::string sha256;  // of the whole file, lower-case hex
    // Import sections moved to where the program's code expects them (from
    // the 0xC0000000 the file gives): see place_imports in rpx.cpp.
    unsigned imports_placed = 0;
    RpxFileInfo info;
    std::vector<RpxSymbol> symbols;
    std::vector<RpxImport> imports;
    std::vector<RpxExport> exports;
    // Relocations of every section, counted by type (the ELF's R_PPC numbers).
    struct RelocCount {
        uint32_t type = 0;
        uint64_t count = 0;
    };
    std::vector<RelocCount> relocation_counts;
    uint64_t relocations = 0;
    std::vector<RpxReloc> relocs;  // every one, in file order

    const RpxSection* section_at(uint32_t address) const;  // among those loaded into memory
    const RpxSection* find(std::string_view name) const;
    bool mapped(uint32_t a, uint32_t n = 1) const;
    uint32_t u32(uint32_t a) const;  // big-endian; throws RpxError if not mapped
};

// Thrown only for programming errors: reading outside the image.
struct RpxError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

uint32_t crc32(std::span<const uint8_t> data);

// `qilin info` output (in qilin_core: developer tools only).
std::string to_json(const Rpx& rpx);

// The name of an R_PPC relocation type an RPX uses, or "" if we have no name for it.
std::string_view relocation_name(uint32_t type);

}  // namespace qilin
