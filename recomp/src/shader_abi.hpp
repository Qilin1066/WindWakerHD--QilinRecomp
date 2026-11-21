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
//   51     pixel: the alpha test's reference (a float's bits)
//   52-    vertex: one attribute for each input register (R1 up, in the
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

#include <cstdint>

namespace qilin::shader_abi {

constexpr uint32_t kConstFile = 0, kBanks = 2, kBankSizes = 34, kFlags = 50, kAlphaRef = 51, kAttribs = 52;
constexpr uint32_t kAttribWords = 10;
constexpr uint32_t kBufferPadding = 32;
constexpr uint32_t kFlagHalfZ = 1, kFlagAlphaTest = 8;
constexpr uint32_t kBindingTexture = 32, kBindingDepthTexture = 96;

// The record's size in words for a vertex shader with n input registers.
constexpr uint32_t record_words(uint32_t inputs) { return kAttribs + kAttribWords * inputs; }

}  // namespace qilin::shader_abi
