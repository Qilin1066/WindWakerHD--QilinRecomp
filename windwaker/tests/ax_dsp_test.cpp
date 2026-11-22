// AX's voice filters (ax_dsp.hpp): their arithmetic, without the game.
#include <cmath>
#include <cstdio>

#include "ax_dsp.hpp"

namespace {

int failures = 0;
void expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("ax_dsp_test: FAILED: %s\n", what);
        ++failures;
    }
}

}  // namespace

int main() {
    using namespace windwaker::ax;
    {  // Off: samples pass unchanged.
        Lpf l;
        Biquad b;
        expect(l.run(1234) == 1234 && b.run(-4321) == -4321, "filters that are off change nothing");
    }
    {  // A one-pole low-pass at a quarter of the way (a0 = 0.25, b0 = 0.75):
       // a step rises towards the input without overshooting, and settles there.
        Lpf l;
        l.on = true, l.a0 = 8192, l.b0 = 32767 - 8192;
        int32_t y = 0, last = 0;
        bool monotonic = true;
        for (int i = 0; i < 200; ++i) {
            y = l.run(10000);
            if (y < last) monotonic = false;
            last = y;
        }
        expect(monotonic, "the low-pass's step response rises steadily");
        expect(std::abs(y - 10000) < 40, "the low-pass settles at the input");
        expect(l.run(10000) <= 10000, "the low-pass doesn't overshoot");
    }
    {  // A biquad of b0 = 1 (2.14) and nothing else is the identity.
        Biquad b;
        b.on = true;
        expect(b.run(5000) == 5000 && b.run(-7000) == -7000, "a unit biquad is the identity");
    }
    {  // A two-tap average (b0 = b1 = 0.5) halves a step's first sample, then follows it.
        Biquad b;
        b.on = true, b.b0 = 8192, b.b1 = 8192;
        expect(b.run(1000) == 500 && b.run(1000) == 1000, "a two-tap average");
    }
    {  // Feedback that would run away saturates at 16 bits.
        Biquad b;
        b.on = true, b.a1 = 2 * 16384;  // y = x + 2 y1: unstable
        int32_t y = 0;
        for (int i = 0; i < 64; ++i) y = b.run(100);
        expect(y == 32767, "an unstable biquad saturates");
    }
    {  // A stable resonant low-pass (poles at radius 0.9): its DC gain,
       // (b0 + b1 + b2) / (1 - a1 - a2), is reached.
        Biquad b;
        b.on = true;
        const double r = 0.9, w = 0.3;
        const double a1 = 2 * r * std::cos(w), a2 = -r * r;
        const double g = (1 - a1 - a2) / 4;  // b0 = 2 b1... normalised for a DC gain of 1
        b.b0 = static_cast<int32_t>(std::lround(g * 16384)), b.b1 = 2 * b.b0, b.b2 = b.b0;
        b.a1 = static_cast<int32_t>(std::lround(a1 * 16384)), b.a2 = static_cast<int32_t>(std::lround(a2 * 16384));
        int32_t y = 0;
        for (int i = 0; i < 400; ++i) y = b.run(8000);
        expect(std::abs(y - 8000) < 80, "a resonant biquad settles at its DC gain");
    }
    if (failures) return 1;
    std::printf("ax_dsp_test: all passed\n");
    return 0;
}
