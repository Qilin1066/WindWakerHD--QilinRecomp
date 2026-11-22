// The texture decoders (texture.cpp) on blocks whose texels are known.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "texture.hpp"

using namespace windwaker::texture;

namespace {
int failures = 0;
void expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}
}  // namespace

int main() {
    // BC1: red (0xF800) and blue (0x001F), four-colour mode (c0 > c1);
    // indices 0, 1, 2, 3 across the first row, then all 0.
    {
        const uint8_t block[8] = {0x00, 0xF8, 0x1F, 0x00, 0xE4, 0x00, 0x00, 0x00};
        uint8_t t[16][4];
        decode_bc1(block, t);
        expect(t[0][0] == 255 && t[0][1] == 0 && t[0][2] == 0 && t[0][3] == 255, "BC1 texel 0 is red");
        expect(t[1][0] == 0 && t[1][2] == 255, "BC1 texel 1 is blue");
        expect(t[2][0] == 170 && t[2][2] == 85, "BC1 texel 2 is two thirds red");
        expect(t[3][0] == 85 && t[3][2] == 170, "BC1 texel 3 is one third red");
        expect(t[15][0] == 255, "BC1 texel 15 is red");
    }
    // BC1, three-colour mode (c0 <= c1): index 3 is transparent black.
    {
        const uint8_t block[8] = {0x1F, 0x00, 0x00, 0xF8, 0x03, 0x00, 0x00, 0x00};
        uint8_t t[16][4];
        decode_bc1(block, t);
        expect(t[0][3] == 0 && t[0][0] == 0, "BC1 three-colour index 3 is transparent");
        expect(t[1][0] == 0 && t[1][2] == 255 && t[1][3] == 255, "BC1 three-colour index 0 is blue");
    }
    // BC4: 255 and 0, eight-value mode: texel 0 index 0 (255), texel 1
    // index 1 (0), texel 2 index 2 (6/7 of 255: 218), texel 3 index 4 (4/7: 145).
    {
        const uint32_t bits = 0 | 1u << 3 | 2u << 6 | 4u << 9;
        const uint8_t block[8] = {255, 0, uint8_t(bits & 0xFF), uint8_t((bits >> 8) & 0xFF), 0, 0, 0, 0};
        uint8_t r[16];
        decode_bc4(block, r, false);
        expect(r[0] == 255 && r[1] == 0 && r[2] == 218 && r[3] == 145, "BC4 eight-value mode");
    }
    // BC4, six-value mode (a0 <= a1): indices 6 and 7 are 0 and 255.
    {
        const uint8_t block[8] = {0, 100, 0x3E, 0, 0, 0, 0, 0};  // texel 0: 6, texel 1: 7
        uint8_t r[16];
        decode_bc4(block, r, false);
        expect(r[0] == 0 && r[1] == 255, "BC4 six-value mode's ends");
    }
    // The decoded formats a GPU without BC gets.
    expect(format_of(0x031, false)->vk == VK_FORMAT_R8G8B8A8_UNORM && format_of(0x031, false)->decode, "BC1 decodes to RGBA8");
    expect(format_of(0x431, false)->vk == VK_FORMAT_R8G8B8A8_SRGB, "sRGB BC1 decodes to sRGB RGBA8");
    expect(format_of(0x235, false)->vk == VK_FORMAT_R8G8_SNORM, "signed BC5 decodes to RG8 SNORM");
    expect(format_of(0x031, true)->vk == VK_FORMAT_BC1_RGBA_UNORM_BLOCK && !format_of(0x031, true)->decode, "BC1 stays BC");
    // GX2CopySurface in memory: linear to 2D-tiled and back gives the texels
    // back, and the tiled copy reads (read_level) as the linear one does.
    {
        static std::vector<uint8_t> memory(1 << 20);
        const auto at = [](uint32_t address, uint32_t size) -> uint8_t* {
            return uint64_t(address) + size <= memory.size() ? memory.data() + address : nullptr;
        };
        const auto at_const = [](uint32_t address, uint32_t size) -> const uint8_t* {
            return uint64_t(address) + size <= memory.size() ? memory.data() + address : nullptr;
        };
        Surface linear, tiled, back;
        linear.width = tiled.width = back.width = 64, linear.height = tiled.height = back.height = 32;
        linear.format = tiled.format = back.format = 0x01A;  // R8G8B8A8
        linear.tile = back.tile = 16, tiled.tile = 4;
        linear.image = 0x00000, tiled.image = 0x40000, back.image = 0x80000;
        const Format f = *format_of(0x01A);
        for (uint32_t y = 0; y < 32; ++y)
            for (uint32_t x = 0; x < 64; ++x)
                for (uint32_t c = 0; c < 4; ++c) memory[(y * 64 + x) * 4 + c] = static_cast<uint8_t>(x * 7 + y * 13 + c * 61);
        std::string error;
        expect(copy_level(linear, 0, 0, tiled, 0, 0, f, at, error), "copy to tiled");
        expect(copy_level(tiled, 0, 0, back, 0, 0, f, at, error), "copy back to linear");
        expect(std::memcmp(memory.data(), memory.data() + 0x80000, 64 * 32 * 4) == 0, "linear, tiled and back is the same");
        const auto a = read_level(linear, 0, f, at_const, error), b = read_level(tiled, 0, f, at_const, error);
        expect(a && b && a->bytes == b->bytes, "the tiled copy reads as the original");
    }
    if (failures) return 1;
    std::printf("texture_test: all passed\n");
    return 0;
}
