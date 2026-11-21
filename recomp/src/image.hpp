// The program as the analysis sees it: its sections at their addresses, which
// of them are code, and the entry point. Built from an RPX; the tests build
// small ones by hand.
#pragma once

#include <cstdint>
#include <stdexcept>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "rpx.hpp"

namespace qilin {

// Thrown only for programming errors: reading outside the image.
struct ImageError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct ImageSection {
    std::string label;
    bool text = false;  // code (as opposed to data)
    uint32_t address = 0;
    uint32_t size = 0;
    std::vector<uint8_t> data;  // empty for a section the file gives no bytes (.bss): reads as zero

    uint32_t end() const { return address + size; }
    bool contains(uint32_t a) const { return a >= address && a - address < size; }
    const std::string& name() const { return label; }
};

// A function or object the program takes from a Cafe OS library. Its address
// is the import's own slot in the executable: what a pointer to it holds.
struct ImageImport {
    uint32_t address = 0;
    std::string library, name;
    bool data = false;
};

// An instruction's immediate that is half of an imported variable's address
// (lis/addi, or a load or store's displacement): its relocation, kept so the
// lifted code can take the address the runtime gives the variable.
struct DataRef {
    uint32_t import = 0;  // the import's address, as linked
    int32_t addend = 0;
    bool high = false;    // ADDR16_HA (else ADDR16_LO)
};

class Image {
public:
    Image() = default;
    // The sections an RPX loads into memory (not the loader's own tables, and
    // not the import sections: an import's address is a name, not code).
    explicit Image(const Rpx& rpx);

    // Adds a section; they must not overlap. Returns false if it does.
    bool add(ImageSection section);

    std::vector<ImageSection> sections;  // sorted by address
    uint32_t entry = 0;

    // What an RPX's own tables say, which a scan can only guess at:
    //  - the addresses its symbol table marks as functions;
    //  - the words of data its relocations mark as holding an address. With
    //    relocations, only those words can be pointers; without (the tests'
    //    hand-built images), any word might be.
    std::vector<uint32_t> function_symbols;  // sorted, unique
    bool has_relocations = false;
    std::vector<uint32_t> pointer_sites;     // sorted, unique
    // Relocated words whose stored value was not the address the relocation
    // gives at the linked base (they are set to it): expected to be 0.
    uint64_t relocations_applied = 0;
    bool may_hold_pointer(uint32_t a) const;

    std::vector<ImageImport> imports;  // sorted by address
    const ImageImport* import_at(uint32_t a) const;
    // Branches whose relocation gives a target other than the one encoded in
    // the instruction. Those that go to other code of the program (a linker's
    // trampoline) are counted; the rest are listed (site, target): the CFG
    // pass and the lifter read targets from the instructions, so until they
    // take relocations into account, a program with any is refused by
    // `qilin lift`.
    uint64_t branches_through_code = 0;
    uint64_t branches_to_undefined = 0;  // to weak functions nothing defines: never taken
    std::set<uint32_t> branches_to_undefined_at;
    std::map<uint32_t, DataRef> data_refs;  // by the instruction's address
    std::vector<std::pair<uint32_t, uint32_t>> branch_mismatches;
    std::string sha256;  // of the RPX

    bool mapped(uint32_t a, uint32_t n = 1) const;
    uint8_t u8(uint32_t a) const;
    uint32_t u32(uint32_t a) const;  // big-endian

    const ImageSection* section_at(uint32_t a) const;
    const ImageSection* text_section_at(uint32_t a) const;
};

}  // namespace qilin
