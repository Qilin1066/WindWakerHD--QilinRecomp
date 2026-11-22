// The game's textures as Latte lays them out in memory, made linear for
// Vulkan (renderer.cpp uploads them). CPU work, done once a texture.
//
// Tiling as the public descriptions of the R600 family give it, for the
// Wii U's two pipes, four banks and 256-byte pipe interleave (the same
// figures GX2CalcSurfaceSizeAndAlignment uses, gx2.cpp): linear, 1D-tiled
// (8x8 micro tiles in rows) and 2D-tiled (micro tiles spread over pipes and
// banks in 32x16 macro tiles, rotated by slice and swizzled by the
// surface's pipe and bank swizzle). **Not yet checked against the console**:
// the game's own textures are the test.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <volk.h>

namespace windwaker::texture {

// What's needed of a GX2Surface (wut's layout) to read a level.
struct Surface {
    uint32_t dim = 1, width = 1, height = 1, depth = 1, levels = 1, format = 0;
    uint32_t image = 0, mipmaps = 0, tile = 4, swizzle = 0, pitch = 0;
    uint32_t mip_offsets[13] = {};
};

// How a format is stored and given to Vulkan.
struct Format {
    VkFormat vk = VK_FORMAT_UNDEFINED;
    uint32_t bytes = 0;      // an element's: a texel, or a 4x4 block
    uint32_t block = 1;      // 1, or 4 for the compressed formats
    bool convert = false;    // 16-bit packed colour: made RGBA8 on the CPU
    bool compressed = false; // BC1-5: Vulkan needs textureCompressionBC
    bool decode = false;     // BC1-5 decoded on the CPU (a GPU without BC): `vk` is the decoded format
};
// The format for a GX2SurfaceFormat; nothing if it isn't handled yet.
// Without `bc` (the GPU's textureCompressionBC), BC1-3 become RGBA8, BC4 R8
// and BC5 RG8, decoded on the CPU.
std::optional<Format> format_of(uint32_t gx2_format, bool bc = true);

// The BC1-5 decoders (one 4x4 block to texels), for the tests too.
void decode_bc1(const uint8_t* block, uint8_t out[16][4], bool four_colour = false);
void decode_bc4(const uint8_t* block, uint8_t out[16], bool is_signed);

// One level (all its slices) made linear, tightly packed, as Vulkan's copy
// from a buffer takes it (converted where the format says so). `memory`
// reads guest memory (nothing if a range isn't mapped). An error names
// what isn't handled.
struct Level {
    uint32_t width, height, slices;  // texels
    std::vector<uint8_t> bytes;
    uint32_t span;                   // the guest memory it was read from, in bytes
};
std::optional<Level> read_level(const Surface& s, uint32_t level, const Format& f,
                                const uint8_t* (*memory)(uint32_t address, uint32_t size), std::string& error);

// GX2CopySurface between two surfaces in memory (the game retiles small
// textures this way): one slice of one level, element by element, each
// surface's tiling followed. Both must have formats of the same element size
// (`f`). `memory` gives writable guest memory.
bool copy_level(const Surface& src, uint32_t src_level, uint32_t src_slice, const Surface& dst, uint32_t dst_level,
                uint32_t dst_slice, const Format& f, uint8_t* (*memory)(uint32_t address, uint32_t size), std::string& error);

}  // namespace windwaker::texture
