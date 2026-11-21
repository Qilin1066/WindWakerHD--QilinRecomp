// .wua (Wii U Archive) reader.
//
// A .wua is a ZArchive: the files' bytes laid end to end, cut into 64 KiB
// blocks, each block a Zstandard frame (or stored raw when it doesn't
// shrink), then four tables and a footer, all big-endian:
//
//   offset records  one per 16 blocks: the first block's offset in the
//                   compressed data, then 16 sizes (each minus one)
//   names           a length byte, then the name
//   file tree       16-byte nodes, breadth first from an unnamed root; a
//                   directory gives its children's first index and count,
//                   a file its offset and size in the uncompressed data
//   footer          the sections' offsets and sizes, a SHA-256, the file's
//                   size, a version and a magic number: the last 144 bytes
//
// A Wii U title sits in a top-level folder named <title id>_v<version>, with
// the usual code/, content/ and meta/ inside. The layout is from the format's
// reference implementation (Exzap's ZArchive, MIT No Attribution); this
// reader is our own. Runtime code: no std::format.
#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qilin {

inline constexpr size_t kWuaBlock = 64 * 1024;

class Wua {
public:
    struct Entry {
        std::string path;  // from the root, '/' between parts, as stored
        bool file = false;
        uint64_t offset = 0;  // files: in the uncompressed data
        uint64_t size = 0;
    };

    // Opens the archive and reads its tables. Any inconsistency (a table
    // outside the file, a node outside the tree, a file outside the data) is
    // an error here, before any file is read.
    static std::expected<Wua, std::string> open(const std::filesystem::path& path);

    // Every directory and file, parents before children.
    const std::vector<Entry>& entries() const { return entries_; }
    // Case-insensitive, as the Wii U's file system is; nullptr if absent.
    const Entry* find(std::string_view path) const;

    // Bytes [offset, offset + out.size()) of a file.
    std::expected<void, std::string> read(const Entry& file, uint64_t offset, std::span<uint8_t> out);
    std::expected<std::vector<uint8_t>, std::string> read(const Entry& file);

    uint64_t data_size() const { return blocks_ * kWuaBlock; }  // uncompressed, whole blocks
    uint64_t file_size() const { return file_size_; }

private:
    std::expected<void, std::string> load_block(uint64_t index);

    std::ifstream in_;
    uint64_t file_size_ = 0;
    uint64_t data_offset_ = 0, data_bytes_ = 0;  // the compressed data section
    uint64_t blocks_ = 0;
    std::vector<uint8_t> records_;  // offset records, as stored
    std::vector<Entry> entries_;
    std::vector<uint8_t> block_, packed_;
    uint64_t loaded_ = ~uint64_t{0};  // which block block_ holds
};

}  // namespace qilin
