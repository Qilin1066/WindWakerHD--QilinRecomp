#include "assets.hpp"

#include <format>

#include "bytes.hpp"

namespace qilin::assets {

namespace {

uint16_t read16(const uint8_t* p, bool big) { return big ? read_be16(p) : static_cast<uint16_t>(p[0] | p[1] << 8); }
uint32_t read32(const uint8_t* p, bool big) {
    return big ? read_be32(p) : uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

}  // namespace

std::string magic(std::span<const uint8_t> data) {
    if (data.size() < 4) return "(short)";
    bool text = true;
    for (size_t i = 0; i < 4; ++i) text = text && data[i] >= 0x20 && data[i] < 0x7F;
    if (text) return std::string(reinterpret_cast<const char*>(data.data()), 4);
    return std::format("{:02X}{:02X}{:02X}{:02X}", data[0], data[1], data[2], data[3]);
}

std::expected<std::vector<uint8_t>, std::string> yaz0_decode(std::span<const uint8_t> data) {
    if (data.size() < 16 || magic(data) != "Yaz0") return std::unexpected("not Yaz0");
    const uint32_t size = read_be32(data.data() + 4);
    std::vector<uint8_t> out;
    out.reserve(size);
    size_t in = 16;
    while (out.size() < size) {
        if (in >= data.size()) return std::unexpected("Yaz0: the data ends early");
        const uint8_t code = data[in++];
        for (int bit = 7; bit >= 0 && out.size() < size; --bit) {
            if (code >> bit & 1) {
                if (in >= data.size()) return std::unexpected("Yaz0: the data ends early");
                out.push_back(data[in++]);
                continue;
            }
            if (in + 2 > data.size()) return std::unexpected("Yaz0: the data ends early");
            const uint8_t b1 = data[in], b2 = data[in + 1];
            in += 2;
            const size_t distance = (size_t(b1 & 0x0F) << 8 | b2) + 1;
            size_t length = b1 >> 4;
            if (length == 0) {
                if (in >= data.size()) return std::unexpected("Yaz0: the data ends early");
                length = size_t(data[in++]) + 0x12;
            } else {
                length += 2;
            }
            if (distance > out.size()) return std::unexpected("Yaz0: a copy from before the start");
            for (size_t i = 0; i < length && out.size() < size; ++i) out.push_back(out[out.size() - distance]);
        }
    }
    return out;
}

std::expected<std::vector<SarcFile>, std::string> sarc_files(std::span<const uint8_t> data) {
    if (data.size() < 0x14 || magic(data) != "SARC") return std::unexpected("not SARC");
    const uint8_t* p = data.data();
    if (!(p[6] == 0xFE && p[7] == 0xFF) && !(p[6] == 0xFF && p[7] == 0xFE))
        return std::unexpected("SARC: no byte-order mark");
    const bool big = p[6] == 0xFE;
    const uint16_t header = read16(p + 4, big);
    const uint32_t data_start = read32(p + 0x0C, big);
    if (size_t(header) + 0x0C > data.size() || data_start > data.size()) return std::unexpected("SARC: the header points past the end");
    const uint8_t* fat = p + header;
    if (magic(std::span(fat, 4)) != "SFAT") return std::unexpected("SARC: no SFAT");
    const uint16_t fat_header = read16(fat + 4, big);
    const uint16_t count = read16(fat + 6, big);
    const size_t nodes = header + size_t(fat_header);
    const size_t names_block = nodes + size_t(count) * 16;
    if (names_block + 8 > data.size() || magic(data.subspan(names_block, 4)) != "SFNT")
        return std::unexpected("SARC: no SFNT after the file table");
    const size_t names = names_block + read16(p + names_block + 4, big);
    std::vector<SarcFile> files;
    files.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* node = p + nodes + i * 16;
        SarcFile f;
        f.hash = read32(node, big);
        const uint32_t flags = read32(node + 4, big);
        const uint32_t start = read32(node + 8, big), end = read32(node + 12, big);
        if (end < start || size_t(data_start) + end > data.size())
            return std::unexpected(std::format("SARC: file {} lies outside the archive", i));
        if (flags & 0x01000000) {
            const size_t at = names + size_t(flags & 0xFFFF) * 4;
            if (at >= data_start) return std::unexpected(std::format("SARC: file {}'s name lies outside the names", i));
            size_t len = 0;
            while (at + len < data_start && p[at + len]) ++len;
            f.name.assign(reinterpret_cast<const char*>(p + at), len);
        }
        f.data = data.subspan(data_start + start, end - start);
        files.push_back(std::move(f));
    }
    return files;
}

std::expected<std::vector<Gfx2Block>, std::string> gfx2_blocks(std::span<const uint8_t> data) {
    if (data.size() < 0x20 || magic(data) != "Gfx2") return std::unexpected("not Gfx2");
    const uint32_t major = read_be32(data.data() + 8);
    if (major != 7) return std::unexpected(std::format("Gfx2: version {} (only 7 is known)", major));
    std::vector<Gfx2Block> blocks;
    size_t at = read_be32(data.data() + 4);
    while (at + 0x20 <= data.size()) {
        const uint8_t* b = data.data() + at;
        if (magic(std::span(b, 4)) != "BLK{") return std::unexpected(std::format("Gfx2: no block at {:#x}", at));
        const uint32_t header = read_be32(b + 4);
        Gfx2Block block;
        block.type = read_be32(b + 0x10);
        const uint32_t size = read_be32(b + 0x14);
        block.index = read_be32(b + 0x1C);
        if (header < 0x20 || at + header + size > data.size())
            return std::unexpected(std::format("Gfx2: the block at {:#x} runs past the end", at));
        block.data = data.subspan(at + header, size);
        blocks.push_back(block);
        if (block.type == kGfx2End) return blocks;
        at += header + size;
    }
    return std::unexpected("Gfx2: no end block");
}

namespace {

// Where GX2's shader structures keep their program's size (the pointer
// follows it), by kind.
uint32_t program_size_at(ShaderKind k) {
    switch (k) {
    case ShaderKind::Vertex: return 0xD0;
    case ShaderKind::Pixel: return 0xA4;
    case ShaderKind::Geometry: return 0x4C;
    }
    return 0;
}

}  // namespace

std::expected<std::vector<Shader>, std::string> bahs_shaders(std::span<const uint8_t> data) {
    if (data.size() < 0x18 || magic(data) != "BAHS") return std::unexpected("not BAHS");
    const uint8_t* p = data.data();
    if (read32(p + 8, false) != data.size()) return std::unexpected("BAHS: its size isn't the file's");
    const uint32_t name_len = read32(p + 0x14, false);
    const size_t section = size_t(0x18) + name_len;
    if (section + 8 > data.size()) return std::unexpected("BAHS: no program section");
    const uint32_t section_size = read32(p + section, false), count = read32(p + section + 4, false);
    if (section + section_size > data.size()) return std::unexpected("BAHS: the program section runs past the end");
    std::vector<Shader> shaders;
    shaders.reserve(count);
    size_t r = section + 8;
    for (uint32_t i = 0; i < count; ++i) {
        if (r + 16 > section + section_size) return std::unexpected(std::format("BAHS: record {} runs past its section", i));
        const uint32_t size = read32(p + r, false), kind = read32(p + r + 4, false), rest = read32(p + r + 12, false);
        if (size < 16 || rest != size - 16 || r + size > section + section_size)
            return std::unexpected(std::format("BAHS: record {} at {:#x} isn't one", i, r));
        if (kind > 2) return std::unexpected(std::format("BAHS: record {} is of kind {}", i, kind));
        const auto k = static_cast<ShaderKind>(kind);
        const size_t header = r + 16, at = program_size_at(k);
        if (at + 8 > rest) return std::unexpected(std::format("BAHS: record {}'s structure is short", i));
        const uint32_t program_size = read32(p + header + at, false), program = read32(p + header + at + 4, false);
        if (program < at + 8 || size_t(program) + program_size > rest)
            return std::unexpected(std::format("BAHS: record {}'s program lies outside it", i));
        shaders.push_back({k, true, data.subspan(header, at + 8), data.subspan(header + program, program_size)});
        r += size;
    }
    if (r != section + section_size) return std::unexpected("BAHS: the records don't fill their section");
    return shaders;
}

std::expected<std::vector<Shader>, std::string> gfx2_shaders(std::span<const uint8_t> data) {
    auto blocks = gfx2_blocks(data);
    if (!blocks) return std::unexpected(blocks.error());
    std::vector<Shader> shaders;
    for (size_t i = 0; i < blocks->size(); ++i) {
        const Gfx2Block& b = (*blocks)[i];
        ShaderKind k;
        uint32_t program_type;
        if (b.type == kGfx2VertexHeader) k = ShaderKind::Vertex, program_type = kGfx2VertexProgram;
        else if (b.type == kGfx2PixelHeader) k = ShaderKind::Pixel, program_type = kGfx2PixelProgram;
        else if (b.type == kGfx2GeometryHeader) k = ShaderKind::Geometry, program_type = kGfx2GeometryProgram;
        else continue;
        // The program is the next block of its type (a padding block may come between).
        size_t j = i + 1;
        while (j < blocks->size() && (*blocks)[j].type == kGfx2Pad) ++j;
        if (j == blocks->size() || (*blocks)[j].type != program_type)
            return std::unexpected(std::format("Gfx2: shader header {} has no program after it", i));
        if (b.data.size() < program_size_at(k) + 8) return std::unexpected(std::format("Gfx2: shader header {} is short", i));
        shaders.push_back({k, false, b.data.first(program_size_at(k) + 8), (*blocks)[j].data});
    }
    return shaders;
}

}  // namespace qilin::assets
