// What a translated shader (latte_spirv.cpp, at build time) and the renderer
// (windwaker/src/renderer.cpp, at run time) agree on. Shared by both, so
// they can't drift apart.
//
// Each draw gives each stage a record in GPU memory, its address (a buffer
// device address, as a uvec2: low word first) in the push constants: the
// vertex shader's at bytes 0-7, the pixel shader's at 8-15. A record is
// 32-bit words:
//
//   0-1    the constant file's address (GX2Set*UniformReg's 256 vec4s, as
//          values, not bytes)
//   2-33   the uniform blocks' addresses, banks 0-15 (byte-swapped to values
//          when uploaded)
//   34-49  each bank's size in vec4s (at least 1: a read is clamped to it)
//   50     flags: vertex: bit 0 clip-space z is already 0 to w (GX2's
//          half-z; otherwise -w to w, made 0 to w); pixel: bits 0-2 the
//          alpha test's function (GX2CompareFunction), bit 3 on
//   51     pixel: the alpha test's reference (a float's bits); vertex: the
//          point size in pixels (a float's bits: GX2SetPointSize), written
//          to PointSize by every vertex shader
//   52     the texture units (bit n: resource n) that hold cube maps: their
//          coordinates come in Latte's [1, 2] (after CUBE) and are moved to
//          [0, 1]; every texture is a 2D array (the slice, or the cube's
//          face, from the coordinate's z), so 2D, array, cube and shadow
//          cascade textures are one type
//   53     the texture units that hold volume (3D) textures: their slices
//          are the array's layers, and the coordinate's z (0 to 1 across the
//          depth) is made the nearest slice (no blending between slices)
//   54     the internal resolution's scale (a float's bits: render targets are
//          drawn at their size times it)
//   55     the texture units that are render targets (so drawn at the
//          scale): LD's texel coordinates are multiplied by the scale and
//          RESINFO's sizes divided by it there, so a shader sees the game's
//          own sizes; a pixel shader's position (POSITION_ENA) is divided by it
//   56     pixel: a scale for its colour outputs' red, green and blue (a
//          float's bits; 1 but where the renderer changes an effect's
//          strength: the bloom's composite)
//   57-    vertex: one attribute for each input register (R1 up, in the
//          order of the shader's sq_vtx_semantic), kAttribWords each:
//            0-1  its buffer's address        2  the buffer's size in bytes
//            3    stride   4  offset   5  format (GX2AttribFormat)
//            6    destination select (GX2's mask: x in bits 24-31 ... w in 0-7;
//                 0-3 a component, 4 zero, 5 one)
//            7    endian swap (GX2EndianSwapMode: 0 none, 1 8-in-16,
//                 2 8-in-32, 3 by the format)
//            8    0: by the vertex's index; n: by the instance's index / n
//            9    unused
//          The data is the game's, unconverted; the shader decodes it. A
//          buffer has 32 bytes of padding after its size (reads are clamped
//          to the size, and read 20 bytes from there).
//
// Descriptor sets: the vertex shader's textures in set 0, the pixel
// shader's in set 1; binding 32 + resource (64 more for a depth
// comparison's view).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace qilin::shader_abi {

constexpr uint32_t kConstFile = 0, kBanks = 2, kBankSizes = 34, kFlags = 50, kAlphaRef = 51, kCubes = 52, kVolumes = 53, kScale = 54, kScaledUnits = 55, kColourScale = 56, kAttribs = 57;
constexpr uint32_t kPointSize = 51;  // the vertex record's use of the word
constexpr uint32_t kAttribWords = 10;
constexpr uint32_t kBufferPadding = 32;
constexpr uint32_t kFlagHalfZ = 1, kFlagAlphaTest = 8;
constexpr uint32_t kBindingTexture = 32, kBindingDepthTexture = 96;

// The record's size in words for a vertex shader with n input registers.
constexpr uint32_t record_words(uint32_t inputs) { return kAttribs + kAttribWords * inputs; }

// What in a program's GX2 structure changes its translation: a vertex
// shader's parameter semantics (spi_vs_out_id, at 0x10) and input
// semantics (num_sq_vtx_semantic at 0x40, sq_vtx_semantic at 0x44), a pixel
// shader's input semantics (num_spi_ps_input_cntl at 0x10,
// spi_ps_input_cntls at 0x14; their low bytes) and whether it takes its
// pixel's position, in which register (spi_ps_in_control_0 at 0x08:
// POSITION_ENA bit 8, POSITION_ADDR bits 10-14). `word(offset)` reads the
// structure's word at a byte offset (from a file, either byte order, or
// guest memory).
struct Interface {
    bool pixel = false;
    std::array<uint8_t, 32> params{};  // vertex: each exported parameter's semantic
    uint32_t inputs = 0;               // how many of `semantics` there are
    std::array<uint8_t, 32> semantics{};  // vertex: each input register's (R1 up); pixel: each input's (R0 up)
    uint8_t position = 0xFF;              // pixel: the register its position goes to (0xFF: none)
};
template <class Word>
Interface interface_of(bool pixel, Word word) {
    Interface f;
    f.pixel = pixel;
    if (!pixel) {
        for (uint32_t i = 0; i < 32; ++i) f.params[i] = static_cast<uint8_t>(word(0x10 + 4 * (i / 4)) >> (8 * (i % 4)));
        f.inputs = word(0x40) < 32 ? word(0x40) : 32;
        for (uint32_t i = 0; i < f.inputs; ++i) f.semantics[i] = static_cast<uint8_t>(word(0x44 + 4 * i));
    } else {
        f.inputs = word(0x10) < 32 ? word(0x10) : 32;
        for (uint32_t i = 0; i < f.inputs; ++i) f.semantics[i] = static_cast<uint8_t>(word(0x14 + 4 * i));
        const uint32_t control = word(0x08);
        if (control & 0x100) f.position = static_cast<uint8_t>((control >> 10) & 31);
    }
    return f;
}

// The key a module is found by: FNV-1a over the microcode, then the
// interface.
inline uint64_t key(const uint8_t* program, size_t size, const Interface& f) {
    uint64_t h = 0xCBF29CE484222325ull;
    auto mix = [&](uint8_t b) { h = (h ^ b) * 0x100000001B3ull; };
    for (size_t i = 0; i < size; ++i) mix(program[i]);
    mix(f.pixel ? 1 : 0);
    if (!f.pixel)
        for (uint8_t b : f.params) mix(b);
    mix(static_cast<uint8_t>(f.inputs));
    for (uint32_t i = 0; i < f.inputs; ++i) mix(f.semantics[i]);
    if (f.position != 0xFF) mix(static_cast<uint8_t>(0x80 | f.position));  // (keys without it unchanged)
    return h;
}

}  // namespace qilin::shader_abi
