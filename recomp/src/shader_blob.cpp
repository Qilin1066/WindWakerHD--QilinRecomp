#include "shader_blob.hpp"

#include <zstd.h>

#include <algorithm>
#include <cstring>
#include <fstream>

namespace qilin::shader_blob {

namespace {
uint32_t u32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint64_t u64(const uint8_t* p) { return uint64_t(u32(p)) | uint64_t(u32(p + 4)) << 32; }
constexpr size_t kKept = 48;  // chunks kept unpacked (48 MB)
}  // namespace

void Reader::Free::operator()(ZSTD_DCtx_s* c) const { ZSTD_freeDCtx(c); }

std::optional<Reader> Reader::open(const std::filesystem::path& file, std::string& error) {
    std::ifstream in(file, std::ios::binary);
    const auto u8 = file.u8string();  // (for the messages: string() throws for a name outside the code page)
    const std::string path(u8.begin(), u8.end());
    if (!in) {
        error = "can't open " + path;
        return std::nullopt;
    }
    Reader r;
    r.file_.assign(std::istreambuf_iterator<char>(in), {});
    r.data_ = r.file_;  // (a vector's move keeps its bytes where they are: the span stays good)
    if (!r.parse(path, error)) return std::nullopt;
    return r;
}

std::optional<Reader> Reader::open(std::span<const uint8_t> bytes, const std::string& name, std::string& error) {
    Reader r;
    r.data_ = bytes;
    if (!r.parse(name, error)) return std::nullopt;
    return r;
}

bool Reader::parse(const std::string& path, std::string& error) {
    const auto& f = data_;
    if (f.size() < 16 || u32(f.data()) != kMagic || u32(f.data() + 4) != kVersion) {
        error = path + " isn't a shader file of this version (rebuild the game)";
        return false;
    }
    const uint32_t n = u32(f.data() + 8), c = u32(f.data() + 12);
    const size_t table = 16 + size_t(n) * 20, end = table + size_t(c) * 16;
    if (end > f.size()) {
        error = path + " is cut short";
        return false;
    }
    entries_.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t* p = f.data() + 16 + size_t(i) * 20;
        entries_[i] = {u64(p), u32(p + 8), u32(p + 12), u32(p + 16)};
    }
    chunks_.resize(c);
    for (uint32_t i = 0; i < c; ++i) {
        const uint8_t* p = f.data() + table + size_t(i) * 16;
        chunks_[i] = {u64(p), u32(p + 8), u32(p + 12)};
        if (chunks_[i].at + chunks_[i].packed > f.size() || chunks_[i].unpacked > kChunkBytes) {
            error = path + ": a chunk outside the file";
            return false;
        }
    }
    for (const Entry& e : entries_)
        if (e.chunk >= c || uint64_t(e.offset) + e.bytes > chunks_[e.chunk].unpacked || e.bytes % 4) {
            error = path + ": a module outside its chunk";
            return false;
        }
    return true;
}

std::optional<std::vector<uint32_t>> Reader::find(uint64_t key, std::string& error) {
    const auto it = std::lower_bound(entries_.begin(), entries_.end(), key, [](const Entry& e, uint64_t k) { return e.key < k; });
    if (it == entries_.end() || it->key != key) return std::nullopt;
    auto kept = unpacked_.find(it->chunk);
    if (kept == unpacked_.end()) {
        const Chunk& c = chunks_[it->chunk];
        std::vector<uint8_t> out(c.unpacked);
        if (!context_) context_.reset(ZSTD_createDCtx());
        const size_t got = ZSTD_decompressDCtx(context_.get(), out.data(), out.size(), data_.data() + c.at, c.packed);
        if (ZSTD_isError(got) || got != c.unpacked) {
            error = std::string("a shader chunk doesn't unpack: ") + (ZSTD_isError(got) ? ZSTD_getErrorName(got) : "wrong size");
            return std::nullopt;
        }
        if (unpacked_.size() >= kKept) {
            unpacked_.erase(recent_.front());
            recent_.erase(recent_.begin());
        }
        kept = unpacked_.emplace(it->chunk, std::move(out)).first;
    }
    recent_.erase(std::remove(recent_.begin(), recent_.end(), it->chunk), recent_.end());
    recent_.push_back(it->chunk);
    std::vector<uint32_t> words(it->bytes / 4);
    std::memcpy(words.data(), kept->second.data() + it->offset, it->bytes);
    return words;
}

}  // namespace qilin::shader_blob
