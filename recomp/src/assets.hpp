// The game's packed files: what the build-time tools read to find its shaders
// (and later its textures).
//
// Yaz0   "Yaz0", the unpacked size, 8 bytes reserved; then groups of eight,
//        each led by a byte whose bits, highest first, say "a literal byte"
//        (1) or "a copy of earlier output" (0). A copy is two bytes NR RR:
//        distance RRR + 1 back, length N + 2, or, when N is 0, a third byte
//        plus 0x12.
// SARC   "SARC", the header's size, a byte-order mark (FE FF: big-endian),
//        the file's size, where the data starts, a version. Then "SFAT":
//        its size, the number of files and the names' hash key, then a
//        16-byte node a file (the name's hash, flags with the name's offset
//        in four-byte units, start and end within the data). Then "SFNT" and
//        the names, each NUL-ended and padded to four bytes.
// Gfx2   GX2's own shader and texture file: "Gfx2" and a 32-byte header,
//        then blocks, each "BLK{", a 32-byte header naming its type and
//        size, then its data, until the end block.
//
// BAHS   the shader archives the game's engine (agl) builds its materials
//        from (`.sharcfb`), little-endian. Worked out from the game's own
//        files (every one of its 945 parses so; no outside description is
//        used): "BAHS", a version (9), the file's size, 1, 0, the name's
//        length and the name; then the programs: their section's size
//        (from its own start) and count, and that many records, back to
//        back. A record: its size, its kind (0 vertex, 1 pixel, 2
//        geometry), flags, the size of what follows, then GX2's shader
//        structure as the console lays it out but little-endian, its
//        pointers offsets from the structure's start, with the microcode
//        where its program pointer says. The variations' names and macros
//        follow the programs (not read yet).
//
// Yaz0, SARC and Gfx2 are long documented in the open (the Yaz0 and SARC layouts by
// the Wii and Wii U modding communities' wikis); this code is our own.
// Tool code: build time only.
#pragma once

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

namespace qilin::assets {

// The four bytes a file begins with, as text where printable (else hex).
std::string magic(std::span<const uint8_t> data);

std::expected<std::vector<uint8_t>, std::string> yaz0_decode(std::span<const uint8_t> data);

struct SarcFile {
    std::string name;                 // empty when the archive keeps no names
    uint32_t hash = 0;
    std::span<const uint8_t> data;    // inside the archive's bytes
};
std::expected<std::vector<SarcFile>, std::string> sarc_files(std::span<const uint8_t> data);

struct Gfx2Block {
    uint32_t type = 0;
    uint32_t index = 0;
    std::span<const uint8_t> data;
};
std::expected<std::vector<Gfx2Block>, std::string> gfx2_blocks(std::span<const uint8_t> data);

// A shader program and the GX2 structure that describes it, as found in a
// file: the structure's bytes in the file's byte order (Gfx2: big-endian;
// BAHS: little-endian, its pointers offsets from its start).
enum class ShaderKind : uint8_t { Vertex, Pixel, Geometry };
struct Shader {
    ShaderKind kind;
    bool little_endian;
    std::span<const uint8_t> header;
    std::span<const uint8_t> program;
};
std::expected<std::vector<Shader>, std::string> bahs_shaders(std::span<const uint8_t> data);
std::expected<std::vector<Shader>, std::string> gfx2_shaders(std::span<const uint8_t> data);

// The block types of version 7 files (the Wii U's released SDKs).
enum : uint32_t {
    kGfx2End = 1,
    kGfx2Pad = 2,
    kGfx2VertexHeader = 3,
    kGfx2VertexProgram = 5,
    kGfx2PixelHeader = 6,
    kGfx2PixelProgram = 7,
    kGfx2GeometryHeader = 8,
    kGfx2GeometryProgram = 9,
    kGfx2TextureHeader = 11,
    kGfx2TextureImage = 12,
    kGfx2TextureMipmaps = 13,
};

}  // namespace qilin::assets
