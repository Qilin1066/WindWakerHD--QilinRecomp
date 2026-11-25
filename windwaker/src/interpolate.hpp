// Frame interpolation (docs/graphics.md, "Frame interpolation"): pictures
// between two of the game's frames, made by blending the values its draws
// were given (the uniform registers and uniform blocks), each draw of the
// newer frame with the same draw of the frame before.
//
// The renderer tells this what each draw read, as it uploads it (Frame);
// once the frame is recorded, Plan::build matches its draws with the frame
// before's and decides, value by value, how each goes between them; then
// Plan::apply writes the values at any point between, over the frame's own
// uploads, and the renderer submits the frame's commands again.
//
// What blends and how:
// - Linearly, by default. A blend of two transforms is then the same blend
//   of every point they put somewhere, so what lines up in both frames
//   (a decal on the ground, a shadow under its caster) lines up between.
// - A transform turning by more than kSlerpFrom in a frame (a spin, a
//   fast-turning wheel) is split into its rotation and its stretch, the
//   rotation blended along the sphere (slerp), so it doesn't shrink as it
//   turns. Over kSnapFrom it's left at the newer frame (a flip, or too fast
//   to follow).
// - Left at the newer frame's value: anything not a plain float (NaN,
//   infinities, denormals: integers or bits stored in a constant), whole
//   numbers that change (counters, indices, a sprite sheet's frame), and,
//   from the motion the frame before had, values that wrap (a texture's
//   scroll going back to 0) or that jump after standing still in steps
//   (a sprite sheet's cell).
// - The whole frame left alone (a cut: the camera somewhere else, or a new
//   scene) when few of its draws have a match, or when most of its
//   transforms turn or move a long way at once.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace windwaker::interp {

// A draw's values by role: the vertex shader's constant file, its sixteen
// uniform blocks, then the pixel shader's.
constexpr int kRoles = 34;
constexpr int role_consts(bool pixel) { return pixel ? 17 : 0; }
constexpr int role_block(bool pixel, int b) { return (pixel ? 17 : 0) + 1 + b; }

constexpr double kSlerpFrom = 0.35;  // radians a frame (20 degrees)
constexpr double kSnapFrom = 2.6;    // radians a frame (150 degrees)

// Values a frame's draws read, as uploaded: each region a copy of what was
// written (here, at `at` in `bytes`) and where it was written (`dst`, in
// the GPU's upload memory, where Plan::apply writes the blend).
struct Region {
    uint32_t at = 0, size = 0;
    uint8_t* dst = nullptr;
};
struct Draw {
    uint64_t key = 0;          // what makes it the same draw in two frames (shaders, mode, count, targets)
    float print[3] = {};       // where it is, roughly: for telling apart draws with the same key
    std::array<int32_t, kRoles> region;  // by role: the region it read, or -1
    Draw() { region.fill(-1); }
};
struct Frame {
    std::vector<uint8_t> bytes;
    std::vector<Region> regions;
    std::vector<Draw> draws;
    std::vector<int32_t> match;  // by region: the region of the frame before it pairs with, or -1 (Plan::build)
    void clear() {
        bytes.clear(), regions.clear(), draws.clear(), match.clear();
    }
    // A region: `size` bytes copied from `data`, written to `dst`.
    int32_t add(const void* data, uint32_t size, uint8_t* dst);
    const float* floats(int32_t region) const { return reinterpret_cast<const float*>(bytes.data() + regions[size_t(region)].at); }
};

struct Stats {
    size_t draws = 0, matched = 0;  // the newer frame's draws, and how many have a match
    size_t vectors = 0;             // vec4s blended linearly
    size_t turned = 0;              // transforms blended as rotations
    size_t held = 0;                // values left at the newer frame's (not floats, steps, wraps, flips)
    float angle = 0, moved = 0;     // the median transform's turn (radians) and move (relative to its distance)
    bool cut = false;               // not interpolated: the frames don't follow each other
};

class Plan {
public:
    // Matches `cur`'s draws with `prev`'s (filling cur.match) and decides
    // how each value goes between. `before`: the frame before `prev` (its
    // regions are what prev.match points to), for the motion values had.
    Stats build(Frame& cur, const Frame& prev, const Frame* before);
    // The values `alpha` of the way from `prev` to `cur`, written over cur's
    // uploads; values not blended keep cur's. Past 1 the motion goes on as
    // it was (extrapolated, to show a frame sooner): a value in 0-1 in both
    // frames (a colour, a fade) stays in 0-1, one not negative in both stays so.
    void apply(const Frame& cur, const Frame& prev, float alpha) const;
    // cur's own values back where apply wrote.
    void restore(const Frame& cur) const;
    bool empty() const { return lerps_.empty() && turns_.empty(); }

private:
    struct Lerp {
        uint32_t region, cur_at, prev_at;  // the region (cur's), and the vec4's byte offset in each frame's bytes
        uint32_t dst_at;                   // its byte offset in the region
        uint8_t mask;                      // the components blended (the rest are cur's)
        uint8_t steady;                    // the components that didn't jump (over half their size): carried on past cur too
    };
    struct Turn {
        uint32_t region, dst_at, cur_at;
        bool columns;  // a 4x4's columns (x, y, z, translation), else a 3x4's rows (each with its translation)
        bool left;     // stretch then rotation (rows orthogonal: M = P U), else rotation then stretch (M = U P)
        double q0[4], q1[4], p0[9], p1[9], t0[3], t1[3];
    };
    std::vector<Lerp> lerps_;
    std::vector<Turn> turns_;
};

}  // namespace windwaker::interp
