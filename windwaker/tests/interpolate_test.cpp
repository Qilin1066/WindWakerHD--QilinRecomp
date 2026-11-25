// Frame interpolation's matching and blending (interpolate.hpp), on values
// made up here: transforms turned and moved, values that mustn't blend, a
// draw that comes, and a cut.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "interpolate.hpp"

using namespace windwaker::interp;

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "interpolate_test: %s\n", what);
    ++failures;
}
bool near(float a, float b, float within = 1e-4f) { return std::fabs(a - b) <= within; }

// A frame of draws with one region each (the vertex shader's block 0),
// whose uploads (where the blend goes) start as the frame's own values.
struct Made {
    Frame f;
    std::vector<std::vector<float>> uploads;
    void draw(uint64_t key, const std::vector<float>& values, float x = 0) {
        uploads.push_back(values);
        Draw d;
        d.key = key;
        d.print[0] = x;
        d.region[role_block(false, 0)] = f.add(values.data(), uint32_t(values.size() * 4), reinterpret_cast<uint8_t*>(uploads.back().data()));
        f.draws.push_back(d);
    }
    void reserve() { uploads.reserve(64); }  // the regions point into them
};
// A 3x4 (rows with their translation): a turn of `a` about z, moved to x.
std::vector<float> turned(float a, float x, float scale = 1.0f) {
    const float c = std::cos(a) * scale, s = std::sin(a) * scale;
    return {c, -s, 0, x, s, c, 0, 0, 0, 0, scale, 0};
}

}  // namespace

int main() {
    // A quarter turn in a frame (more than kSlerpFrom): blended as a
    // rotation, half way a turn of 45 degrees and no smaller.
    {
        Made a, b;
        a.reserve(), b.reserve();
        a.draw(1, turned(0, 10));
        b.draw(1, turned(1.5707963f, 20));
        Plan plan;
        const Stats s = plan.build(b.f, a.f, nullptr);
        check(s.matched == 1 && s.turned == 1 && !s.cut, "a quarter turn: one transform turned");
        plan.apply(b.f, a.f, 0.5f);
        const std::vector<float>& m = b.uploads[0];
        check(near(m[0], 0.70710678f) && near(m[1], -0.70710678f) && near(m[4], 0.70710678f) && near(m[5], 0.70710678f),
              "half a quarter turn is 45 degrees");
        check(near(m[3], 15) && near(m[10], 1), "its translation half way, its scale kept");
        const float len = std::sqrt(m[0] * m[0] + m[1] * m[1]);
        check(near(len, 1), "not shrunk as it turns");
    }
    // A small turn (below kSlerpFrom): linear, so two transforms that put two
    // points in the same place in both frames still do half way.
    {
        Made a, b;
        a.reserve(), b.reserve();
        // The same point (1, 0, 0) of one object and (0, 0, 0) of another one
        // unit to its side: in both frames, a 10-degree turn apart.
        a.draw(1, turned(0, 0)), a.draw(2, turned(0, 1));
        b.draw(1, turned(0.17453f, 5)), b.draw(2, {1, 0, 0, 5 + std::cos(0.17453f), 0, 1, 0, std::sin(0.17453f), 0, 0, 1, 0});
        Plan plan;
        const Stats s = plan.build(b.f, a.f, nullptr);
        check(s.matched == 2 && s.turned == 0, "small turns blend linearly");
        plan.apply(b.f, a.f, 0.5f);
        const std::vector<float>& m = b.uploads[0];
        const std::vector<float>& n = b.uploads[1];
        const float x1 = m[0] * 1 + m[3], y1 = m[4] * 1 + m[7];  // the first's (1, 0, 0)
        const float x2 = n[3], y2 = n[7];                       // the second's (0, 0, 0)
        check(near(x1, x2) && near(y1, y2), "points together in both frames stay together half way");
    }
    // Values left at the newer frame's: whole numbers that change, NaN; a
    // plain value blends.
    {
        Made a, b;
        a.reserve(), b.reserve();
        a.draw(1, {3.0f, 0.5f, NAN, 7.0f});
        b.draw(1, {4.0f, 0.75f, 1.0f, 7.0f});
        Plan plan;
        plan.build(b.f, a.f, nullptr);
        plan.apply(b.f, a.f, 0.5f);
        const std::vector<float>& v = b.uploads[0];
        check(v[0] == 4.0f, "a counter isn't blended");
        check(near(v[1], 0.625f), "a plain value is");
        check(v[2] == 1.0f, "nor a value that was NaN");
    }
    // A wrap (a scroll going back to its start), from the motion before; and
    // a value moving on as it was, which blends.
    {
        Made z, a, b;
        z.reserve(), a.reserve(), b.reserve();
        z.draw(1, {0.80f, 0.10f, 0, 0}), a.draw(1, {0.90f, 0.20f, 0, 0}), b.draw(1, {0.05f, 0.30f, 0, 0});
        Plan first, plan;
        first.build(a.f, z.f, nullptr);
        plan.build(b.f, a.f, &z.f);
        plan.apply(b.f, a.f, 0.5f);
        const std::vector<float>& v = b.uploads[0];
        check(v[0] == 0.05f, "a wrap isn't blended");
        check(near(v[1], 0.25f), "steady motion is");
    }
    // Past the newer frame (extrapolated): motion goes on as it was; a fade
    // stays within 0-1; a value that jumped (over half its size) stays where
    // it is. restore() puts the frame's own values back.
    {
        Made a, b;
        a.reserve(), b.reserve();
        a.draw(1, {10.5f, 0.6f, 0.2f, -2.5f});
        b.draw(1, {12.5f, 0.9f, 0.1f, -1.5f});
        a.draw(2, {0.25f, 3.5f, 0.75f, 0.5f});
        b.draw(2, {0.75f, 3.25f, 0.75f, 0.5f});
        Plan plan;
        plan.build(b.f, a.f, nullptr);
        plan.apply(b.f, a.f, 1.5f);
        const std::vector<float>& v = b.uploads[0];
        check(near(v[0], 13.5f) && near(v[3], -1.0f) && near(v[2], 0.05f), "extrapolated half a frame on");
        check(v[1] == 1.0f, "a fade kept within 0-1");
        check(b.uploads[1][0] == 0.75f && near(b.uploads[1][1], 3.125f), "a jump stays put, what moved steadily goes on");
        plan.restore(b.f);
        check(v[0] == 12.5f && v[1] == 0.9f && v[2] == 0.1f && v[3] == -1.5f, "restored");
    }
    // Drawn in another order (sorted by distance each frame): each still
    // with itself, by where it is.
    {
        Made a, b;
        a.reserve(), b.reserve();
        a.draw(9, {1.5f, 0, 0, 0}, 0.0f), a.draw(9, {2.5f, 0, 0, 0}, 10.0f);
        b.draw(9, {2.75f, 0, 0, 0}, 10.2f), b.draw(9, {1.75f, 0, 0, 0}, 0.2f);
        Plan plan;
        plan.build(b.f, a.f, nullptr);
        plan.apply(b.f, a.f, 0.5f);
        check(near(b.uploads[0][0], 2.625f) && near(b.uploads[1][0], 1.625f), "matched by place, not order");
    }
    // A draw that comes: the two that were there pair with the nearest, the
    // new one (between them) has no match and keeps its values.
    {
        Made a, b;
        a.reserve(), b.reserve();
        a.draw(7, {1, 0, 0, 0}, 0.0f), a.draw(7, {2, 0, 0, 0}, 10.0f);
        b.draw(7, {1.5f, 0, 0, 0}, 0.1f), b.draw(7, {9.5f, 0, 0, 0}, 5.0f), b.draw(7, {2.5f, 0, 0, 0}, 10.1f);
        Plan plan;
        const Stats s = plan.build(b.f, a.f, nullptr);
        check(s.matched == 2, "two of three matched");
        plan.apply(b.f, a.f, 0.5f);
        check(near(b.uploads[0][0], 1.25f) && near(b.uploads[2][0], 2.25f), "each with its own");
        check(b.uploads[1][0] == 9.5f, "the new one as it is");
    }
    // A cut: nothing in the newer frame is in the one before.
    {
        Made a, b;
        a.reserve(), b.reserve();
        for (int i = 0; i < 20; ++i) a.draw(uint64_t(i), {float(i) + 0.5f, 0, 0, 0}), b.draw(uint64_t(100 + i), {float(i), 0, 0, 0});
        Plan plan;
        const Stats s = plan.build(b.f, a.f, nullptr);
        check(s.cut && plan.empty(), "no matches: a cut, nothing blended");
    }
    // A cut by turning: every transform a half turn round at once.
    {
        Made a, b;
        a.reserve(), b.reserve();
        for (int i = 0; i < 12; ++i) a.draw(uint64_t(i), turned(0, float(i))), b.draw(uint64_t(i), turned(1.2f, float(i)));
        Plan plan;
        const Stats s = plan.build(b.f, a.f, nullptr);
        check(s.cut, "everything turned a long way: a cut");
    }
    if (failures) return 1;
    std::puts("interpolate_test: all passed");
    return 0;
}
