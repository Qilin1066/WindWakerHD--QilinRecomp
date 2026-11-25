// Widescreen beyond 16:9: Hor+, the game drawing more to each side.
//
// The game's 3D layers take their full size, 1920x1080, from two floats a
// static initialiser (at 02739F74) copies into the layers' sizes at start
// (with 1280x720 for dynamic resolution, which is off, and 854x480 for the
// GamePad); the layers' render targets, viewports and full-screen passes all
// follow it. Its projections take their aspect ratio from three floats of
// 16/9: the camera's (read at 024FFA98 and 025020DC), the 2D layout's (near
// "layer2D", read in 0272E4B0's functions) and a perspective default's
// (beside its near and far planes and field of view, read at 0278DA70).
// Those three were found by Cemu's CC0 graphic pack for the game
// (docs/prior-art.md); the size by tracing them here. The wider targets
// need more than the console's 32 MB of MEM1 (patches.cpp, memory.hpp).
#include "widescreen.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>

#include "gx2.hpp"
#include "qilin/rt/cpu.hpp"
#include "qilin/rt/system.hpp"

namespace windwaker {

namespace rt = qilin::rt;

namespace {

constexpr const char* kBczpV0 = "f9f461738949a09481dc1a31c01ad27db813c4c6058fdd7d015624a4146bbf0b";
constexpr float kSixteenNine = 16.0f / 9.0f;

constexpr uint32_t kFullWidth = 0x10142E54u;  // 1920.0, then the height 1080.0
constexpr uint32_t kLowWidth = 0x10142E5Cu;   // 1280.0, then 720.0
constexpr uint32_t kAspects[] = {0x1004AAF0u, 0x101417E0u, 0x101658A8u};

void poke_float(uint32_t address, float expect, float value, const char* what) {
    const uint32_t was = rt::peek32(address);
    uint32_t e, v;
    std::memcpy(&e, &expect, 4);
    std::memcpy(&v, &value, 4);
    if (was != e) rt::fatal(nullptr, "widescreen: %s at %08X is %08X, not the %08X expected", what, address, was, e);
    rt::poke32(address, v);
}

}  // namespace

uint32_t mem1_size(const char* program_sha256) { return std::strcmp(program_sha256, kBczpV0) == 0 ? 64u << 20 : 0; }

float install_widescreen(const char* program_sha256, float aspect) {
    if (!(aspect > kSixteenNine + 0.01f) || std::strcmp(program_sha256, kBczpV0) != 0) return kSixteenNine;
    aspect = std::fmin(aspect, 32.0f / 9.0f);  // MEM1's 64 MB holds the targets up to 32:9
    // Whole even widths, and the aspect they make exactly.
    const float full = 2.0f * std::round(1080.0f * aspect / 2.0f), low = 2.0f * std::round(720.0f * aspect / 2.0f);
    aspect = full / 1080.0f;
    poke_float(kFullWidth, 1920.0f, full, "the full render width");
    poke_float(kLowWidth, 1280.0f, low, "the reduced render width");
    for (const uint32_t a : kAspects) poke_float(a, kSixteenNine, aspect, "an aspect ratio");
    gx2::set_tv_aspect(aspect);
    rt::log("widescreen: the game renders %.0fx1080 (%.3f:1)", double(full), double(aspect));
    return aspect;
}

}  // namespace windwaker
