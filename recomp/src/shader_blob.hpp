// The translated shaders, as the build stores them (qilin shaders) and the
// game reads them: one file beside the executable, made from the player's
// game at build time and never committed.
//
// Little-endian: "QSPV", the version (1), the number of modules and of
// chunks; then each module's entry (sorted by key): its key
// (shader_abi::key), its chunk, its offset and size in bytes within the
// chunk unpacked; then each chunk's: where it starts in the file, its size
// packed and unpacked; then the chunks, each a Zstandard frame. Modules
// are in the order the game's files hold them, so a scene's shaders share
// few chunks. Chunks of 1 MB at most (version 2; 16 MB in version 1): a
// shader the renderer hasn't read yet costs unpacking its chunk, 0.65 ms at
// 1 MB against about 8 at 16, in the middle of a frame.
//
// Runtime code: no std::format.
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

struct ZSTD_DCtx_s;

namespace qilin::shader_blob {

constexpr uint32_t kMagic = 0x56505351;  // "QSPV"
constexpr uint32_t kVersion = 2;
constexpr uint32_t kChunkBytes = 1u << 20;  // a chunk's size unpacked, at most (the largest module is 649 KB)

struct Entry {
    uint64_t key;
    uint32_t chunk, offset, bytes;
};
struct Chunk {
    uint64_t at;
    uint32_t packed, unpacked;
};

class Reader {
public:
    // The whole file; an error says what's wrong with it.
    static std::optional<Reader> open(const std::filesystem::path& file, std::string& error);
    // The same, from bytes built into the program (the player kit's builds:
    // qilin shaders --cpp), read where they are; `name` for the messages.
    static std::optional<Reader> open(std::span<const uint8_t> bytes, const std::string& name, std::string& error);
    size_t size() const { return entries_.size(); }
    // A module's words, or nothing if the build made none with that key.
    // Unpacks its chunk the first time (the last few are kept).
    std::optional<std::vector<uint32_t>> find(uint64_t key, std::string& error);

private:
    bool parse(const std::string& name, std::string& error);
    std::vector<uint8_t> file_;     // the file's bytes, when read from one
    std::span<const uint8_t> data_;  // the blob: file_, or the bytes built in
    std::vector<Entry> entries_;
    std::vector<Chunk> chunks_;
    std::map<uint32_t, std::vector<uint8_t>> unpacked_;  // the chunks kept
    std::vector<uint32_t> recent_;                       // in the order used, oldest first
    struct Free {
        void operator()(ZSTD_DCtx_s* c) const;
    };
    std::unique_ptr<ZSTD_DCtx_s, Free> context_;  // Zstandard's, made once
};

}  // namespace qilin::shader_blob
