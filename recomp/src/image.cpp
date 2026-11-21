#include "image.hpp"

#include <algorithm>
#include <string>

#include "bytes.hpp"

namespace qilin {

Image::Image(const Rpx& rpx) : entry(rpx.entry) {
    for (const RpxSection& s : rpx.sections) {
        if (!(s.flags & kShfAlloc) || s.address >= 0xC0000000u || s.size == 0) continue;
        if (s.type != kShtProgbits && s.type != kShtNobits) continue;
        if (!add({s.name, s.code(), s.address, s.size, s.data})) throw ImageError("sections overlap: " + s.name);
    }
    for (const RpxSymbol& sym : rpx.symbols)
        if (sym.type == 2 && text_section_at(sym.value)) function_symbols.push_back(sym.value);
    std::ranges::sort(function_symbols);
    function_symbols.erase(std::unique(function_symbols.begin(), function_symbols.end()), function_symbols.end());

    // 32-bit address relocations in data: the program is analysed at its linked
    // addresses, so each such word is the symbol's value plus the addend.
    has_relocations = !rpx.relocs.empty();
    for (const RpxReloc& r : rpx.relocs) {
        if (r.type != 1) continue;  // R_PPC_ADDR32
        ImageSection* s = nullptr;
        for (ImageSection& candidate : sections)
            if (candidate.contains(r.offset)) s = &candidate;
        if (!s || s->text) continue;
        if (s->data.empty() || s->end() - r.offset < 4) throw ImageError("a relocation in a section without bytes: " + s->label);
        const uint32_t value = rpx.symbols[r.symbol].value + static_cast<uint32_t>(r.addend);
        uint8_t* at = s->data.data() + (r.offset - s->address);
        if (read_be32(at) != value) {
            at[0] = static_cast<uint8_t>(value >> 24), at[1] = static_cast<uint8_t>(value >> 16);
            at[2] = static_cast<uint8_t>(value >> 8), at[3] = static_cast<uint8_t>(value);
            ++relocations_applied;
        }
        pointer_sites.push_back(r.offset);
    }
    std::ranges::sort(pointer_sites);
    pointer_sites.erase(std::unique(pointer_sites.begin(), pointer_sites.end()), pointer_sites.end());

    sha256 = rpx.sha256;
    for (const RpxImport& m : rpx.imports) {
        const RpxSection& sec = rpx.sections[m.section];
        for (const RpxSymbol& sym : rpx.symbols) {
            if (sym.section != m.section || sym.type == 3 || sym.name.empty()) continue;
            if (!sec.contains(sym.value)) throw ImageError("an import outside its section: " + sym.name);
            imports.push_back({sym.value, m.library, sym.name, m.data});
        }
    }
    std::ranges::sort(imports, {}, &ImageImport::address);
    for (size_t i = 1; i < imports.size(); ++i)
        if (imports[i - 1].address == imports[i].address)
            throw ImageError("two imports at one address: " + imports[i - 1].name + ", " + imports[i].name);

    // References to imported variables in the code. A word in data holding
    // one's address couldn't follow the variable to where the runtime puts
    // it: refused until a game has one.
    for (const RpxReloc& r : rpx.relocs) {
        const RpxSymbol& sym = rpx.symbols[r.symbol];
        if (sym.section == 0 || sym.section >= rpx.sections.size() || rpx.sections[sym.section].type != kShtRplImports ||
            !rpx.sections[sym.section].name.starts_with(".dimport") || sym.type == 3)
            continue;
        if (r.type == 4 || r.type == 6) {  // R_PPC_ADDR16_LO, _HA
            if (!text_section_at(r.offset & ~3u)) throw ImageError("a reference to " + sym.name + " outside the code");
            data_refs[r.offset & ~3u] = {sym.value, r.addend, r.type == 6};
        } else {
            throw ImageError("a relocation of type " + std::to_string(r.type) + " to the imported variable " + sym.name +
                             ", which isn't followed yet");
        }
    }

    // Branch relocations: the target encoded in the instruction should be the
    // one the relocation gives.
    for (const RpxReloc& r : rpx.relocs) {
        if (r.type != 10 && r.type != 11) continue;  // R_PPC_REL24, R_PPC_REL14
        if (!text_section_at(r.offset) || r.offset % 4) throw ImageError("a branch relocation outside the code");
        // A call to a weak function nothing defines (its symbol undefined,
        // its address 0): the program tests for it before calling, so the
        // branch is never taken; it's lifted as the instruction has it.
        if (rpx.symbols[r.symbol].section == 0) {
            ++branches_to_undefined;
            branches_to_undefined_at.insert(r.offset);
            continue;
        }
        const uint32_t target = rpx.symbols[r.symbol].value + static_cast<uint32_t>(r.addend);
        const uint32_t word = u32(r.offset);
        const uint32_t encoded = r.type == 10 ? r.offset + (static_cast<uint32_t>(static_cast<int32_t>(word << 6) >> 6) & ~3u)
                                              : r.offset + (static_cast<uint32_t>(static_cast<int16_t>(word & 0xFFFC)));
        if (encoded == target) continue;
        // A branch the linker routed through code of its own (a trampoline in
        // the program's code that goes on to the target) is as good as direct:
        // the code it goes through is analysed and lifted like any other.
        if (encoded != r.offset && encoded != r.offset + 4 && text_section_at(encoded)) ++branches_through_code;
        else branch_mismatches.emplace_back(r.offset, target);
    }
}

const ImageImport* Image::import_at(uint32_t a) const {
    const auto it = std::ranges::lower_bound(imports, a, {}, &ImageImport::address);
    return it != imports.end() && it->address == a ? &*it : nullptr;
}

bool Image::may_hold_pointer(uint32_t a) const {
    return !has_relocations || std::ranges::binary_search(pointer_sites, a);
}

bool Image::add(ImageSection section) {
    if (section.size == 0 || uint64_t(section.address) + section.size > 0x100000000ull) return false;
    if (!section.data.empty() && section.data.size() != section.size) return false;
    for (const ImageSection& s : sections)
        if (section.address < s.end() && s.address < section.end()) return false;
    sections.push_back(std::move(section));
    std::ranges::sort(sections, {}, &ImageSection::address);
    return true;
}

const ImageSection* Image::section_at(uint32_t a) const {
    auto it = std::ranges::upper_bound(sections, a, {}, &ImageSection::address);
    if (it == sections.begin()) return nullptr;
    --it;
    return it->contains(a) ? &*it : nullptr;
}

const ImageSection* Image::text_section_at(uint32_t a) const {
    const ImageSection* s = section_at(a);
    return s && s->text ? s : nullptr;
}

bool Image::mapped(uint32_t a, uint32_t n) const {
    const ImageSection* s = section_at(a);
    return s && n <= s->end() - a;
}

uint8_t Image::u8(uint32_t a) const {
    const ImageSection* s = section_at(a);
    if (!s) throw ImageError("read outside the image");
    return s->data.empty() ? uint8_t{0} : s->data[a - s->address];
}

uint32_t Image::u32(uint32_t a) const {
    const ImageSection* s = section_at(a);
    if (!s || s->end() - a < 4) throw ImageError("read outside the image");
    return s->data.empty() ? 0 : read_be32(s->data.data() + (a - s->address));
}

}  // namespace qilin
