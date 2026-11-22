// Latte shader programs to SPIR-V (docs/graphics.md, "The translation"):
// the build turns each of the game's programs into a Vulkan module.
// Tool code: build time only.
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <string>
#include <vector>

#include "latte.hpp"
#include "shader_abi.hpp"

namespace qilin::latte {

enum class Stage : uint8_t { Vertex, Pixel };

// What the translation needs from a program's GX2 structure.
struct ShaderInfo {
    Stage stage = Stage::Vertex;
    // Vertex: the semantic each input GPR (R1 up) gets from the fetch shader
    // (sq_vtx_semantic; 0xFF unused).
    std::vector<uint8_t> vertex_semantics;
    // Vertex: the semantic of each exported parameter (spi_vs_out_id).
    std::array<uint8_t, 32> param_semantics{};
    // Pixel: how many interpolated inputs (R0 up), and each one's semantic
    // (spi_ps_input_cntl's low byte).
    std::vector<uint8_t> pixel_semantics;
    // Pixel: the register that gets the pixel's position (0xFF: none).
    uint8_t position = 0xFF;
};

// From the structure's bytes as the file holds them (BAHS: little-endian;
// Gfx2 and guest memory: big-endian).
ShaderInfo shader_info(Stage stage, const uint8_t* header, size_t size, bool little_endian);
ShaderInfo shader_info(const shader_abi::Interface& f);

// The module's words; an instruction or form not translated yet is an error
// naming it, never a guess.
std::expected<std::vector<uint32_t>, std::string> to_spirv(const Program& p, const ShaderInfo& info);

}  // namespace qilin::latte
