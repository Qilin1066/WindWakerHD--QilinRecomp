#include "wua.hpp"

#include <algorithm>
#include <cstring>

#include <zstd.h>

#include "bytes.hpp"

namespace qilin {

namespace {

constexpr size_t kFooterSize = 16 * 6 + 32 + 8 + 4 + 4;
constexpr uint32_t kMagic = 0x169F52D6, kVersion1 = 0x61BF3A01;
constexpr size_t kRecordSize = 8 + 2 * 16, kBlocksPerRecord = 16, kNodeSize = 16;
constexpr uint32_t kNoName = 0x7FFFFFFF;
// The tables are read whole. A full 25 GB disc has about 400,000 blocks (1 MB
// of records); these bounds only stop a corrupt footer from asking for
// gigabytes.
constexpr uint64_t kMaxTable = 256u << 20;

std::unexpected<std::string> bad(std::string why) { return std::unexpected("wua: " + std::move(why)); }

bool read_at(std::ifstream& in, uint64_t offset, std::span<uint8_t> out) {
    in.clear();
    in.seekg(static_cast<std::streamoff>(offset));
    in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
    return in.good() && static_cast<size_t>(in.gcount()) == out.size();
}

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; }

bool same_name(std::string_view a, std::string_view b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return lower(x) == lower(y); });
}

}  // namespace

std::expected<Wua, std::string> Wua::open(const std::filesystem::path& path) {
    Wua w;
    w.in_.open(path, std::ios::binary);
    if (!w.in_) {
        const auto name = path.u8string();
        return bad("cannot open " + std::string(name.begin(), name.end()));
    }
    w.in_.seekg(0, std::ios::end);
    w.file_size_ = static_cast<uint64_t>(w.in_.tellg());
    if (w.file_size_ < kFooterSize) return bad("too small to be a ZArchive");

    uint8_t footer[kFooterSize];
    if (!read_at(w.in_, w.file_size_ - kFooterSize, footer)) return bad("cannot read the footer");
    if (read_be32(footer + 140) != kMagic) return bad("not a ZArchive (no magic number at the end)");
    if (read_be32(footer + 136) != kVersion1) return bad("a ZArchive version this reader does not know");
    if (read_be64(footer + 128) != w.file_size_)
        return bad("the file's size is not the one its footer records: truncated or damaged");

    struct Section {
        uint64_t offset, size;
    };
    auto section = [&](int i) { return Section{read_be64(footer + i * 16), read_be64(footer + i * 16 + 8)}; };
    const Section data = section(0), records = section(1), names = section(2), tree = section(3);
    for (const Section s : {data, records, names, tree, section(4), section(5)})
        if (s.offset > w.file_size_ || s.size > w.file_size_ - s.offset) return bad("a section lies outside the file");
    if (records.size % kRecordSize != 0) return bad("the offset records are not a whole number of records");
    if (tree.size % kNodeSize != 0 || tree.size == 0) return bad("the file tree is not a whole number of nodes");
    if (records.size > kMaxTable || names.size > kMaxTable || tree.size > kMaxTable)
        return bad("a table is implausibly large");

    w.data_offset_ = data.offset;
    w.data_bytes_ = data.size;
    w.blocks_ = records.size / kRecordSize * kBlocksPerRecord;
    w.records_.resize(records.size);
    std::vector<uint8_t> name_table(names.size), nodes(tree.size);
    if (!read_at(w.in_, records.offset, w.records_) || !read_at(w.in_, names.offset, name_table) ||
        !read_at(w.in_, tree.offset, nodes))
        return bad("cannot read the tables");

    const size_t count = nodes.size() / kNodeSize;
    auto node = [&](size_t i) { return nodes.data() + i * kNodeSize; };
    if (read_be32(node(0)) != kNoName) return bad("the root of the file tree is not an unnamed directory");

    // Breadth first, as stored: a directory's children are consecutive, and
    // every node but the root must be claimed by exactly one directory.
    std::vector<bool> claimed(count, false);
    claimed[0] = true;
    struct Dir {
        size_t index;
        std::string path;
    };
    std::vector<Dir> queue{{0, ""}};
    for (size_t q = 0; q < queue.size(); ++q) {
        const Dir dir = queue[q];
        const uint64_t first = read_be32(node(dir.index) + 4), n = read_be32(node(dir.index) + 8);
        if (first + n > count) return bad("a directory's entries lie outside the file tree");
        for (size_t i = first; i < first + n; ++i) {
            if (claimed[i]) return bad("a node belongs to two directories");
            claimed[i] = true;
            const uint32_t word = read_be32(node(i));
            const uint32_t at = word & 0x7FFFFFFF;
            if (at >= name_table.size()) return bad("a name lies outside the name table");
            // Names of 128 bytes or more have a second length byte, flagged by
            // the first's top bit: low seven bits first, as the reference
            // writer stores them (its reader combines them differently).
            size_t header = 1, length = name_table[at] & 0x7F;
            if (name_table[at] & 0x80) {
                if (at + 1 >= name_table.size()) return bad("a name lies outside the name table");
                length |= size_t(name_table[at + 1]) << 7;
                header = 2;
            }
            if (length == 0 || at + header + length > name_table.size()) return bad("a bad name");
            const std::string_view name(reinterpret_cast<const char*>(name_table.data()) + at + header, length);
            if (name.find_first_of("/\\") != name.npos || name == "." || name == "..")
                return bad("a name that is not a plain file name");
            Entry e;
            e.path = dir.path.empty() ? std::string(name) : dir.path + "/" + std::string(name);
            e.file = (word & 0x80000000u) != 0;
            if (e.file) {
                const uint32_t high = read_be32(node(i) + 12);
                e.offset = read_be32(node(i) + 4) | uint64_t(high & 0xFFFF) << 32;
                e.size = read_be32(node(i) + 8) | uint64_t(high >> 16) << 32;
                if (e.offset > w.data_size() || e.size > w.data_size() - e.offset)
                    return bad(e.path + " lies outside the archive's data");
            } else {
                queue.push_back({i, e.path});
            }
            w.entries_.push_back(std::move(e));
        }
    }
    if (std::ranges::find(claimed, false) != claimed.end()) return bad("a node belongs to no directory");

    w.block_.resize(kWuaBlock);
    w.packed_.resize(kWuaBlock);
    return w;
}

const Wua::Entry* Wua::find(std::string_view path) const {
    while (!path.empty() && path.front() == '/') path.remove_prefix(1);
    while (!path.empty() && path.back() == '/') path.remove_suffix(1);
    for (const Entry& e : entries_)
        if (same_name(e.path, path)) return &e;
    return nullptr;
}

std::expected<void, std::string> Wua::load_block(uint64_t index) {
    if (index == loaded_) return {};
    loaded_ = ~uint64_t{0};
    if (index >= blocks_) return bad("a block outside the archive");
    const uint8_t* record = records_.data() + index / kBlocksPerRecord * kRecordSize;
    const size_t sub = index % kBlocksPerRecord;
    uint64_t offset = read_be64(record);
    for (size_t i = 0; i < sub; ++i) offset += uint64_t(read_be16(record + 8 + i * 2)) + 1;
    const size_t size = size_t(read_be16(record + 8 + sub * 2)) + 1;
    if (offset > data_bytes_ || size > data_bytes_ - offset) return bad("a block lies outside the compressed data");
    if (size == kWuaBlock) {  // stored as it is
        if (!read_at(in_, data_offset_ + offset, block_)) return bad("cannot read a block");
    } else {
        if (!read_at(in_, data_offset_ + offset, std::span(packed_).first(size))) return bad("cannot read a block");
        const size_t got = ZSTD_decompress(block_.data(), kWuaBlock, packed_.data(), size);
        if (ZSTD_isError(got)) return bad(std::string("a block does not decompress: ") + ZSTD_getErrorName(got));
        if (got != kWuaBlock) return bad("a block decompresses to the wrong size");
    }
    loaded_ = index;
    return {};
}

std::expected<void, std::string> Wua::read(const Entry& file, uint64_t offset, std::span<uint8_t> out) {
    if (!file.file) return bad(file.path + " is a directory");
    if (offset > file.size || out.size() > file.size - offset) return bad("a read past the end of " + file.path);
    uint64_t at = file.offset + offset;
    size_t done = 0;
    while (done < out.size()) {
        if (auto ok = load_block(at / kWuaBlock); !ok) return ok;
        const size_t in_block = static_cast<size_t>(at % kWuaBlock);
        const size_t n = std::min(out.size() - done, kWuaBlock - in_block);
        std::memcpy(out.data() + done, block_.data() + in_block, n);
        done += n;
        at += n;
    }
    return {};
}

std::expected<std::vector<uint8_t>, std::string> Wua::read(const Entry& file) {
    if (file.size > SIZE_MAX / 2) return bad(file.path + " is too large to hold in memory");
    std::vector<uint8_t> bytes(static_cast<size_t>(file.size));
    if (auto ok = read(file, 0, bytes); !ok) return std::unexpected(ok.error());
    return bytes;
}

}  // namespace qilin
