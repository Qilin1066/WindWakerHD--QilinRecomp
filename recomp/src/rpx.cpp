#include "rpx.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>

#include "bytes.hpp"
#include "inflate.hpp"
#include "sha256.hpp"

namespace qilin {

namespace {

constexpr size_t kEhdrSize = 52, kShdrSize = 40, kSymSize = 16, kRelaSize = 12;
constexpr uint32_t kLoaderBase = 0xC0000000u;  // sections only the loader reads
constexpr uint32_t kFileInfoVersion = 0xCAFE0402u;
constexpr size_t kFileInfoSize = 0x60;

std::unexpected<std::string> bad(std::string why) { return std::unexpected("rpx: " + std::move(why)); }

// A NUL-terminated string inside `data`, or nothing if it runs off the end.
bool c_string(std::span<const uint8_t> data, size_t at, std::string& out) {
    if (at >= data.size()) return false;
    const auto begin = data.begin() + static_cast<std::ptrdiff_t>(at);
    const auto end = std::find(begin, data.end(), uint8_t{0});
    if (end == data.end()) return false;
    out.assign(begin, end);
    return true;
}

const std::array<uint32_t, 256>& crc_table() {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    return table;
}

}  // namespace

uint32_t crc32(std::span<const uint8_t> data) {
    const auto& t = crc_table();
    uint32_t c = 0xFFFFFFFFu;
    for (const uint8_t b : data) c = t[(c ^ b) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

std::string_view relocation_name(uint32_t type) {
    switch (type) {
    case 0: return "R_PPC_NONE";
    case 1: return "R_PPC_ADDR32";
    case 3: return "R_PPC_ADDR16";
    case 4: return "R_PPC_ADDR16_LO";
    case 5: return "R_PPC_ADDR16_HI";
    case 6: return "R_PPC_ADDR16_HA";
    case 10: return "R_PPC_REL24";
    case 11: return "R_PPC_REL14";
    case 26: return "R_PPC_REL32";
    case 68: return "R_PPC_DTPMOD32";
    case 78: return "R_PPC_DTPREL32";
    case 109: return "R_PPC_EMB_SDA21";
    case 116: return "R_PPC_EMB_RELSDA";
    case 251: return "R_PPC_GHS_REL16_HA";
    case 252: return "R_PPC_GHS_REL16_HI";
    case 253: return "R_PPC_GHS_REL16_LO";
    default: return "";
    }
}

namespace {
// Recorded from the first analysis (2026-11-21): the European release, as it
// shipped (title version 0, no update applied).
constexpr KnownBuild kKnownBuilds[] = {
    {"f9f461738949a09481dc1a31c01ad27db813c4c6058fdd7d015624a4146bbf0b", "0005000010143600", 0,
     "The Legend of Zelda: The Wind Waker HD (Europe, WUP-P-BCZP), v0"},
};
}  // namespace

const KnownBuild* known_build(std::string_view sha256_hex) {
    for (const KnownBuild& b : kKnownBuilds)
        if (b.sha256 == sha256_hex) return &b;
    return nullptr;
}

std::expected<Rpx, std::string> Rpx::load(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        const auto name = path.u8string();
        return bad("cannot open " + std::string(name.begin(), name.end()));
    }
    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) {
        const auto name = path.u8string();
        return bad("cannot read " + std::string(name.begin(), name.end()));
    }
    return parse(bytes);
}

namespace {

// Where the program's own code expects each import section. The file puts
// them at 0xC0000000 and up, but a linker may have resolved the program's
// references to them as if they sat elsewhere (Nintendo's puts them just past
// the code, where the console's loader makes its trampolines), leaving the
// relocations for the loader to apply. This runtime runs the program as it
// was linked, applying none, so an import must be where its references
// already point. Each section's place is read from them: a branch's encoded
// target, a high/low pair's address, or a word's value, set against the
// relocation's symbol. All references to one section that point where
// nothing of the program is must agree on one offset; a section with none
// stays where it is.
std::expected<void, std::string> place_imports(Rpx& r) {
    std::map<unsigned, int64_t> delta;  // by section: where the file has it, less where the code expects it
    std::map<unsigned, std::string> first;  // what gave each section's delta, for the error
    // Only a reference to where nothing of the program is counts: one to the
    // branch itself (bl 0, left for the loader to fill in), or into the
    // program's code (a trampoline a linker made there), says nothing of
    // where the section is meant to be.
    auto in_program = [&](uint32_t a) {
        for (const RpxSection& sec : r.sections)
            if ((sec.flags & kShfAlloc) && sec.size && sec.type != kShtRplImports && sec.address < kLoaderBase && sec.contains(a))
                return true;
        return false;
    };
    auto agree = [&](unsigned section, uint32_t file_address, uint32_t linked, const std::string& what)
        -> std::expected<void, std::string> {
        if (in_program(linked) || linked == file_address) return {};
        const int64_t d = int64_t(file_address) - int64_t(linked);
        const auto [it, inserted] = delta.emplace(section, d);
        if (inserted) {
            first[section] = what;
        } else if (it->second != d) {
            return std::unexpected("the program's references to " + r.sections[section].name +
                                   " don't agree on where it is (" + first[section] + "; " + what + ")");
        }
        return {};
    };
    auto hex = [](uint32_t v) {
        char b[12];
        std::snprintf(b, sizeof b, "%08X", v);
        return std::string(b);
    };
    // High/low pairs, by symbol and addend: the high halves and low halves seen.
    struct Halves {
        std::vector<uint16_t> ha, lo;
        unsigned section = 0;
        uint32_t target = 0;
    };
    std::map<std::pair<uint32_t, int32_t>, Halves> pairs;
    for (const RpxReloc& rel : r.relocs) {
        const RpxSymbol& sym = r.symbols[rel.symbol];
        if (sym.section == 0 || sym.section >= r.sections.size() || r.sections[sym.section].type != kShtRplImports) continue;
        const uint32_t target = sym.value + static_cast<uint32_t>(rel.addend);
        const RpxSection* at = r.section_at(rel.offset);
        if (!at || at->data.empty()) continue;
        const uint8_t* p = at->data.data() + (rel.offset - at->address);
        const auto room = at->end() - rel.offset;
        switch (rel.type) {
            case 10:  // R_PPC_REL24: the branch's target
            case 11: {  // R_PPC_REL14
                if (room < 4) return std::unexpected(std::string("a branch relocation runs off its section"));
                const uint32_t w = read_be32(p);
                const uint32_t disp = rel.type == 10 ? static_cast<uint32_t>(static_cast<int32_t>(w << 6) >> 6) & ~3u
                                                     : static_cast<uint32_t>(static_cast<int16_t>(w & 0xFFFC));
                const uint32_t encoded = (w & 2) ? disp : rel.offset + disp;
                if (auto ok = agree(sym.section, target, encoded, "a branch at " + hex(rel.offset)); !ok) return ok;
                break;
            }
            case 1:  // R_PPC_ADDR32: the word's value
                if (room < 4) return std::unexpected(std::string("a relocation runs off its section"));
                if (auto ok = agree(sym.section, target, read_be32(p), "a word at " + hex(rel.offset)); !ok) return ok;
                break;
            case 4:  // R_PPC_ADDR16_LO
            case 6: {  // R_PPC_ADDR16_HA
                if (room < 2) return std::unexpected(std::string("a relocation runs off its section"));
                Halves& h = pairs[{rel.symbol, rel.addend}];
                (rel.type == 6 ? h.ha : h.lo).push_back(read_be16(p));
                h.section = sym.section;
                h.target = target;
                break;
            }
            default:
                return std::unexpected("a relocation of type " + std::to_string(rel.type) + " to an import (" + sym.name +
                                       "), which isn't read yet");
        }
    }
    for (auto& [key, h] : pairs) {
        std::ranges::sort(h.ha);
        h.ha.erase(std::unique(h.ha.begin(), h.ha.end()), h.ha.end());
        std::ranges::sort(h.lo);
        h.lo.erase(std::unique(h.lo.begin(), h.lo.end()), h.lo.end());
        if (h.ha.size() != 1 || h.lo.size() != 1)
            return std::unexpected("the high and low halves of the address of " + r.symbols[key.first].name +
                                   " don't make one address");
        const uint32_t linked = (uint32_t(h.ha[0]) << 16) + static_cast<uint32_t>(static_cast<int16_t>(h.lo[0]));
        if (auto ok = agree(h.section, h.target, linked, "the address of " + r.symbols[key.first].name); !ok) return ok;
    }
    for (const auto& [section, d] : delta) {
        if (d == 0) continue;
        RpxSection& sec = r.sections[section];
        const uint32_t to = static_cast<uint32_t>(int64_t(sec.address) - d);
        for (const RpxSection& other : r.sections)
            if (other.index != section && (other.flags & kShfAlloc) && other.size && to < other.end() && other.address < to + sec.size)
                return std::unexpected("the program expects " + sec.name + " at " + hex(to) + ", where " + other.name + " is");
        sec.address = to;
        for (RpxSymbol& sym : r.symbols)
            if (sym.section == section) sym.value = static_cast<uint32_t>(int64_t(sym.value) - d);
        ++r.imports_placed;
    }
    return {};
}

}  // namespace

std::expected<Rpx, std::string> Rpx::parse(std::span<const uint8_t> file) {
    if (file.size() < kEhdrSize) return bad("too small to be an ELF file");
    if (file.size() > 0xFFFFFFFFu) return bad("larger than 4 GB");
    const uint8_t* h = file.data();
    if (h[0] != 0x7F || h[1] != 'E' || h[2] != 'L' || h[3] != 'F') return bad("not an ELF file");
    if (h[4] != 1 || h[5] != 2 || h[6] != 1) return bad("not a 32-bit big-endian ELF");
    if (h[7] != 0xCA || h[8] != 0xFE) return bad("not a Wii U executable (the ELF's OS/ABI is not Cafe OS's)");
    if (read_be16(h + 18) != 20) return bad("not PowerPC code");
    if (read_be32(h + 20) != 1) return bad("an ELF version this loader does not know");

    Rpx r;
    r.file_size = static_cast<uint32_t>(file.size());
    r.sha256 = sha256_hex(file);
    r.elf_type = read_be16(h + 16);
    r.entry = read_be32(h + 24);
    const uint32_t shoff = read_be32(h + 32);
    const unsigned shentsize = read_be16(h + 46), shnum = read_be16(h + 48), shstrndx = read_be16(h + 50);
    if (read_be32(h + 28) != 0 || read_be16(h + 44) != 0) return bad("program headers, which an RPX does not have");
    if (shentsize != kShdrSize) return bad("section headers of an unexpected size");
    if (shnum < 2) return bad("no sections");
    if (shoff > file.size() || uint64_t(shnum) * kShdrSize > file.size() - shoff)
        return bad("the section headers lie outside the file");
    if (shstrndx >= shnum) return bad("the section name table's index is outside the section headers");

    r.sections.resize(shnum);
    for (unsigned i = 0; i < shnum; ++i) {
        const uint8_t* s = h + shoff + size_t(i) * kShdrSize;
        RpxSection& sec = r.sections[i];
        sec.index = i;
        sec.name = std::to_string(read_be32(s));  // the name's offset for now
        sec.type = read_be32(s + 4);
        sec.flags = read_be32(s + 8);
        sec.address = read_be32(s + 12);
        sec.file_offset = read_be32(s + 16);
        sec.file_size = sec.size = read_be32(s + 20);
        sec.link = read_be32(s + 24);
        sec.info = read_be32(s + 28);
        sec.align = read_be32(s + 32);
        sec.entry_size = read_be32(s + 36);
        const std::string which = "section " + std::to_string(i);
        if (sec.type == kShtNull || sec.type == kShtNobits || sec.file_size == 0) {
            if (sec.compressed() && sec.type != kShtNobits && sec.type != kShtNull)
                return bad(which + " is marked compressed but has no bytes");
            continue;
        }
        if (sec.file_offset > file.size() || sec.file_size > file.size() - sec.file_offset)
            return bad(which + " lies outside the file");
        const auto stored = file.subspan(sec.file_offset, sec.file_size);
        if (sec.compressed()) {
            if (stored.size() < 4) return bad(which + " is too short to hold its inflated size");
            const uint32_t inflated = read_be32(stored.data());
            auto data = zlib_inflate(stored.subspan(4), inflated);
            if (!data) return bad(which + ": " + data.error());
            sec.data = std::move(*data);
            sec.size = inflated;
        } else {
            sec.data.assign(stored.begin(), stored.end());
        }
    }

    // Names.
    const RpxSection& shstr = r.sections[shstrndx];
    if (shstr.type != kShtStrtab) return bad("the section name table is not a string table");
    for (RpxSection& sec : r.sections) {
        const size_t at = std::stoul(sec.name);
        if (!c_string(shstr.data, at, sec.name)) return bad("a section's name lies outside the name table");
    }

    // Loaded sections must not overlap or wrap.
    {
        std::vector<const RpxSection*> loaded;
        for (const RpxSection& sec : r.sections)
            if ((sec.flags & kShfAlloc) && sec.address < kLoaderBase && sec.size) loaded.push_back(&sec);
        std::ranges::sort(loaded, {}, &RpxSection::address);
        for (size_t i = 0; i < loaded.size(); ++i) {
            if (uint64_t(loaded[i]->address) + loaded[i]->size > kLoaderBase)
                return bad(loaded[i]->name + " runs into the loader's address range");
            if (i && loaded[i - 1]->end() > loaded[i]->address)
                return bad(loaded[i - 1]->name + " and " + loaded[i]->name + " overlap");
        }
    }

    // CRC-32s: one per section, of its inflated bytes; the CRC section's own is zero.
    const RpxSection* crcs = nullptr;
    const RpxSection* fileinfo = nullptr;
    for (const RpxSection& sec : r.sections) {
        if (sec.type == kShtRplCrcs) {
            if (crcs) return bad("two CRC sections");
            crcs = &sec;
        } else if (sec.type == kShtRplFileInfo) {
            if (fileinfo) return bad("two file information sections");
            fileinfo = &sec;
        }
    }
    if (!crcs) return bad("no CRC section");
    if (!fileinfo) return bad("no file information section");
    if (crcs->data.size() != size_t(shnum) * 4) return bad("the CRC section does not have one entry per section");
    for (RpxSection& sec : r.sections) {
        sec.crc = read_be32(crcs->data.data() + size_t(sec.index) * 4);
        if (&sec == crcs) {
            if (sec.crc != 0) return bad("the CRC section's own entry is not zero");
            continue;
        }
        const uint32_t ours = sec.data.empty() ? 0 : crc32(sec.data);
        if (ours != sec.crc) return bad(sec.name + " fails its CRC-32: the file is damaged or was modified");
    }

    // File information.
    {
        const auto& d = fileinfo->data;
        if (d.size() < kFileInfoSize) return bad("the file information section is too short");
        RpxFileInfo& f = r.info;
        f.version = read_be32(d.data());
        if (f.version != kFileInfoVersion) return bad("a file information version this loader does not know");
        auto at = [&](size_t o) { return read_be32(d.data() + o); };
        f.text_size = at(0x04), f.text_align = at(0x08), f.data_size = at(0x0C), f.data_align = at(0x10);
        f.load_size = at(0x14), f.load_align = at(0x18), f.temp_size = at(0x1C), f.tramp_adjust = at(0x20);
        f.sda_base = at(0x24), f.sda2_base = at(0x28), f.stack_size = at(0x2C);
        f.flags = at(0x34), f.heap_size = at(0x38), f.min_version = at(0x40);
        f.compression_level = static_cast<int32_t>(at(0x44));
        f.cafe_sdk_version = at(0x50), f.cafe_sdk_revision = at(0x54);
        if (size_t tag = at(0x3C); tag != 0) {
            if (tag >= d.size()) return bad("the file information's tags lie outside the section");
            for (std::string s; tag < d.size() && c_string(d, tag, s) && !s.empty(); tag += s.size() + 1)
                f.tags.push_back(s);
        }
    }

    // Symbols.
    std::map<unsigned, std::vector<std::string>> by_section;
    for (const RpxSection& sec : r.sections) {
        if (sec.type != kShtSymtab) continue;
        if (!r.symbols.empty()) return bad("two symbol tables");
        if (sec.link >= shnum || r.sections[sec.link].type != kShtStrtab)
            return bad("the symbol table's string table is missing");
        if (sec.data.size() % kSymSize != 0) return bad("the symbol table is not a whole number of symbols");
        const auto& strings = r.sections[sec.link].data;
        r.symbols.reserve(sec.data.size() / kSymSize);
        for (size_t o = 0; o < sec.data.size(); o += kSymSize) {
            const uint8_t* s = sec.data.data() + o;
            RpxSymbol sym;
            if (const uint32_t name = read_be32(s); name != 0 && !c_string(strings, name, sym.name))
                return bad("a symbol's name lies outside the string table");
            sym.value = read_be32(s + 4);
            sym.size = read_be32(s + 8);
            sym.type = static_cast<uint8_t>(s[12] & 15);
            sym.binding = static_cast<uint8_t>(s[12] >> 4);
            sym.section = read_be16(s + 14);
            if (sym.section < shnum && r.sections[sym.section].type == kShtRplImports && sym.type != 3 &&
                !sym.name.empty())
                by_section[sym.section].push_back(sym.name);
            r.symbols.push_back(std::move(sym));
        }
    }

    // Imports: a count, a signature and the library's name.
    for (const RpxSection& sec : r.sections) {
        if (sec.type != kShtRplImports) continue;
        if (sec.data.size() < 9) return bad(sec.name + " is too short to name its library");
        RpxImport imp;
        imp.section = sec.index;
        imp.count = read_be32(sec.data.data());
        imp.signature = read_be32(sec.data.data() + 4);
        if (!c_string(sec.data, 8, imp.library) || imp.library.empty())
            return bad(sec.name + " does not name its library");
        // "nn_olv.rpl" and "nn_olv" are one library: the name without it.
        if (imp.library.size() > 4 && imp.library.ends_with(".rpl")) imp.library.resize(imp.library.size() - 4);
        imp.data = sec.name.starts_with(".dimport");
        if (auto it = by_section.find(sec.index); it != by_section.end()) imp.names = std::move(it->second);
        std::ranges::sort(imp.names);
        r.imports.push_back(std::move(imp));
    }

    // Exports: a count and a signature, then (value, name offset) pairs.
    for (const RpxSection& sec : r.sections) {
        if (sec.type != kShtRplExports) continue;
        if (sec.data.size() < 8) return bad(sec.name + " is too short");
        const uint32_t count = read_be32(sec.data.data());
        if (count > (sec.data.size() - 8) / 8) return bad(sec.name + " lists more exports than it holds");
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* e = sec.data.data() + 8 + size_t(i) * 8;
            RpxExport ex;
            ex.value = read_be32(e);
            const uint32_t name = read_be32(e + 4);
            ex.tls = (name & 0x80000000u) != 0;
            ex.data = sec.name.starts_with(".dexport");
            if (!c_string(sec.data, name & 0x7FFFFFFFu, ex.name)) return bad("an export's name lies outside " + sec.name);
            r.exports.push_back(std::move(ex));
        }
    }

    // Relocations, by type.
    std::map<uint32_t, uint64_t> counts;
    for (const RpxSection& sec : r.sections) {
        if (sec.type != kShtRela) continue;
        if (sec.data.size() % kRelaSize != 0) return bad(sec.name + " is not a whole number of relocations");
        if (sec.info >= shnum) return bad(sec.name + " applies to a section that does not exist");
        const RpxSection& target = r.sections[sec.info];
        for (size_t o = 0; o < sec.data.size(); o += kRelaSize) {
            const uint32_t offset = read_be32(sec.data.data() + o), info = read_be32(sec.data.data() + o + 4);
            if ((info >> 8) >= r.symbols.size()) return bad(sec.name + " names a symbol that does not exist");
            if ((info & 0xFF) != 0 && !target.contains(offset))
                return bad(sec.name + " has a relocation outside " + target.name);
            ++counts[info & 0xFF];
            ++r.relocations;
            r.relocs.push_back({offset, info >> 8, static_cast<int32_t>(read_be32(sec.data.data() + o + 8)),
                                static_cast<uint8_t>(info)});
        }
    }
    for (const auto& [type, count] : counts) r.relocation_counts.push_back({type, count});
    if (auto ok = place_imports(r); !ok) return std::unexpected(ok.error());

    if (const RpxSection* at = r.section_at(r.entry); !at || !at->code())
        return bad("the entry point is not in code");
    return r;
}

const RpxSection* Rpx::section_at(uint32_t address) const {
    for (const RpxSection& sec : sections)
        if ((sec.flags & kShfAlloc) && sec.address < kLoaderBase && sec.contains(address)) return &sec;
    return nullptr;
}

const RpxSection* Rpx::find(std::string_view name) const {
    for (const RpxSection& sec : sections)
        if (sec.name == name) return &sec;
    return nullptr;
}

bool Rpx::mapped(uint32_t a, uint32_t n) const {
    const RpxSection* sec = section_at(a);
    return sec && n <= sec->end() - a;
}

uint32_t Rpx::u32(uint32_t a) const {
    const RpxSection* sec = section_at(a);
    if (!sec || sec->end() - a < 4) throw RpxError("read outside the image");
    if (sec->data.empty()) return 0;  // .bss
    return read_be32(sec->data.data() + (a - sec->address));
}

}  // namespace qilin
