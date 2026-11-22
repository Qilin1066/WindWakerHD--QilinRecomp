// AX's per-voice filters, as arithmetic the mixer and the tests share.
//
// The structures' layouts are read from the game's own calls (it builds
// them on its stack before AXSetVoiceLpf and AXSetVoiceBiquad), and they
// are those of the Wii's AX: the low-pass {on, yn1, a0, b0} with `on` 1, and
// the biquad {on, xn1, xn2, yn1, yn2, b0, b1, b2, a1, a2} with `on` 2, all
// 16-bit. The low-pass is one pole in 1.15: y = a0 x + b0 y1, with
// AXComputeLpfCoefs giving b0 = 1 - a0. The biquad's coefficients are taken
// as 2.14 with the feedback terms added as stored, y = b0 x + b1 x1 + b2 x2
// + a1 y1 + a2 y2: **unconfirmed** (by ear, or a filter the game sets with
// known coefficients). The output saturates to 16 bits, as the console's DSP
// does, so a wrong guess can't run away.
#pragma once

#include <algorithm>
#include <cstdint>

namespace windwaker::ax {

constexpr uint16_t kLpfOn = 1, kBiquadOn = 2;

struct Lpf {
    bool on = false;
    int32_t a0 = 0x7FFF, b0 = 0;  // 1.15
    int32_t y1 = 0;
    int32_t run(int32_t x) {
        if (!on) return x;
        const int64_t y = (int64_t(a0) * x + int64_t(b0) * y1) >> 15;
        y1 = static_cast<int32_t>(std::clamp<int64_t>(y, -32768, 32767));
        return y1;
    }
};

struct Biquad {
    bool on = false;
    int32_t b0 = 1 << 14, b1 = 0, b2 = 0, a1 = 0, a2 = 0;  // 2.14
    int32_t x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    int32_t run(int32_t x) {
        if (!on) return x;
        const int64_t acc = int64_t(b0) * x + int64_t(b1) * x1 + int64_t(b2) * x2 + int64_t(a1) * y1 + int64_t(a2) * y2;
        const int32_t y = static_cast<int32_t>(std::clamp<int64_t>(acc >> 14, -32768, 32767));
        x2 = x1, x1 = x;
        y2 = y1, y1 = y;
        return y;
    }
};

}  // namespace windwaker::ax
