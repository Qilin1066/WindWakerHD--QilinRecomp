#include "patches.hpp"

#include <format>
#include <stdexcept>
#include <string_view>

#include "image.hpp"

namespace qilin {

namespace {

struct BuildPatches {
    std::string_view sha256;
    const Patch* patches;
    size_t count;
};

// The Wind Waker HD, Europe/Australia, v0 (WUP-P-BCZP).
constexpr Patch kBczpV0[] = {
    // Dynamic resolution off (the owner's choice, 2026-11-22: the recomp
    // renders at full size always). A 3D layer's set-up (fn_02729D64) turns
    // it on with `li r0,1; stb r0,5744(r31)`; with the flag clear, the
    // per-frame check (fn_0272AA80) always takes the full 1920x1080, never
    // the 1280x720 it falls to when it measures a frame's GPU time as slow.
    {0x02729E64u, 0x38000001u, 0x38000000u, "dynamic resolution off: li r0,1 -> li r0,0 (the layer's flag at +0x1670)"},
    // MEM1 of 64 MB, not the console's 32 (the runtime's MEM1 is that size:
    // windwaker/src/memory.hpp). The game takes MEM1 whole for its render
    // targets' pool, by a size it builds in (`lis r6,0x200; addi r6,r6,-128`),
    // and at widths above 1920 (widescreen.cpp) the third full-size target
    // found no room. (The `lis r7,0x200` after it is a second 32 MB, from the
    // game's main heap in MEM2: made larger, the particles' heap no longer fits.)
    {0x0203EC08u, 0x3CC00200u, 0x3CC00400u, "MEM1's size for the game's render targets: lis r6,0x200 -> lis r6,0x400"},
};

constexpr BuildPatches kBuilds[] = {
    {"f9f461738949a09481dc1a31c01ad27db813c4c6058fdd7d015624a4146bbf0b", kBczpV0, std::size(kBczpV0)},
};

}  // namespace

int apply_patches(Image& image) {
    for (const BuildPatches& b : kBuilds) {
        if (image.sha256 != b.sha256) continue;
        for (size_t i = 0; i < b.count; ++i) {
            const Patch& p = b.patches[i];
            ImageSection* s = nullptr;
            for (ImageSection& sec : image.sections)
                if (sec.text && sec.contains(p.address) && p.address - sec.address + 4 <= sec.data.size()) s = &sec;
            if (!s) throw std::runtime_error(std::format("patch at {:08X} ({}): not in the program's code", p.address, p.why));
            uint8_t* w = s->data.data() + (p.address - s->address);
            const uint32_t was = uint32_t(w[0]) << 24 | uint32_t(w[1]) << 16 | uint32_t(w[2]) << 8 | w[3];
            if (was != p.expect)
                throw std::runtime_error(std::format("patch at {:08X} ({}): the word is {:08X}, not the {:08X} expected", p.address, p.why, was, p.expect));
            w[0] = uint8_t(p.value >> 24), w[1] = uint8_t(p.value >> 16), w[2] = uint8_t(p.value >> 8), w[3] = uint8_t(p.value);
        }
        return static_cast<int>(b.count);
    }
    return 0;
}

}  // namespace qilin
