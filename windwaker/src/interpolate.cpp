// Frame interpolation's matching and blending (interpolate.hpp).
#include "interpolate.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace windwaker::interp {

int32_t Frame::add(const void* data, uint32_t size, uint8_t* dst) {
    const auto at = static_cast<uint32_t>(bytes.size());
    const auto* p = static_cast<const uint8_t*>(data);
    bytes.insert(bytes.end(), p, p + size);
    regions.push_back({at, size, dst});
    return static_cast<int32_t>(regions.size() - 1);
}

namespace {

// ---------------------------------------------------------------- values one at a time

// A float as floats are: not NaN, an infinity, a denormal (integers and
// bit patterns stored in a constant mostly look like one) or huge.
bool plain(float x) {
    const float a = std::fabs(x);
    return std::isfinite(x) && (a == 0.0f || a >= FLT_MIN) && a < 1e30f;
}
bool whole(float x) { return std::fabs(x) <= 65536.0f && x == std::floor(x); }
bool coarse(float x) { return std::fabs(x) <= 8.0f && x * 64.0f == std::floor(x * 64.0f); }  // a multiple of 1/64

// Whether a value going from p to n (b the frame before p, if known) is
// left at n rather than blended.
bool held(float p, float n, const float* b) {
    if (!plain(p) || !plain(n)) return true;
    if (whole(p) && whole(n)) return true;  // counters, indices, flags, a frame of a sprite sheet
    if (b && plain(*b)) {
        const float d0 = p - *b, d1 = n - p;
        if (d0 == 0.0f && coarse(p) && coarse(n)) return true;  // a step after standing still (a sprite sheet's cell)
        if (d0 != 0.0f && (d0 > 0.0f) != (d1 > 0.0f) && std::fabs(d1) > 3.0f * std::fabs(d0)) return true;  // a wrap
    }
    return false;
}

// ---------------------------------------------------------------- transforms

using M3 = double[9];  // row-major: m[r * 3 + c]

double det(const M3 m) {
    return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
}
// The cofactor matrix: the inverse's transpose times the determinant.
void cofactors(const M3 m, M3 c) {
    c[0] = m[4] * m[8] - m[5] * m[7], c[1] = m[5] * m[6] - m[3] * m[8], c[2] = m[3] * m[7] - m[4] * m[6];
    c[3] = m[2] * m[7] - m[1] * m[8], c[4] = m[0] * m[8] - m[2] * m[6], c[5] = m[1] * m[6] - m[0] * m[7];
    c[6] = m[1] * m[5] - m[2] * m[4], c[7] = m[2] * m[3] - m[0] * m[5], c[8] = m[0] * m[4] - m[1] * m[3];
}
void multiply(const M3 a, const M3 b, M3 out) {
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) out[r * 3 + c] = a[r * 3] * b[c] + a[r * 3 + 1] * b[3 + c] + a[r * 3 + 2] * b[6 + c];
}
void transpose(const M3 a, M3 out) {
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) out[c * 3 + r] = a[r * 3 + c];
}
// The rotation nearest m (its polar decomposition's orthogonal part), by
// averaging it with its inverse's transpose until it settles. False if m
// is singular or mirrors (no rotation is near it).
bool rotation_of(const M3 m, M3 u) {
    std::memcpy(u, m, sizeof(M3));
    for (int i = 0; i < 30; ++i) {
        const double d = det(u);
        if (!(std::fabs(d) > 1e-12)) return false;
        M3 c;
        cofactors(u, c);
        double change = 0;
        for (int k = 0; k < 9; ++k) {
            const double next = 0.5 * (u[k] + c[k] / d);
            change = std::max(change, std::fabs(next - u[k]));
            u[k] = next;
        }
        if (change < 1e-10) break;
    }
    return det(u) > 0.5;
}
// Whether the rows (or the columns) are at right angles to each other:
// a rotation with a scale along its own axes, the shape of a transform.
bool square(const M3 m, bool columns) {
    double v[3][3];
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k) v[i][k] = columns ? m[k * 3 + i] : m[i * 3 + k];
    double len[3];
    for (int i = 0; i < 3; ++i) {
        len[i] = std::sqrt(v[i][0] * v[i][0] + v[i][1] * v[i][1] + v[i][2] * v[i][2]);
        if (!(len[i] > 1e-12)) return false;
    }
    for (int i = 0; i < 3; ++i)
        for (int j = i + 1; j < 3; ++j)
            if (std::fabs(v[i][0] * v[j][0] + v[i][1] * v[j][1] + v[i][2] * v[j][2]) > 0.03 * len[i] * len[j]) return false;
    return true;
}
void quaternion(const M3 r, double q[4]) {  // (w, x, y, z)
    const double tr = r[0] + r[4] + r[8];
    if (tr > 0) {
        const double s = std::sqrt(tr + 1.0) * 2;
        q[0] = s / 4, q[1] = (r[7] - r[5]) / s, q[2] = (r[2] - r[6]) / s, q[3] = (r[3] - r[1]) / s;
    } else if (r[0] > r[4] && r[0] > r[8]) {
        const double s = std::sqrt(1.0 + r[0] - r[4] - r[8]) * 2;
        q[0] = (r[7] - r[5]) / s, q[1] = s / 4, q[2] = (r[1] + r[3]) / s, q[3] = (r[2] + r[6]) / s;
    } else if (r[4] > r[8]) {
        const double s = std::sqrt(1.0 + r[4] - r[0] - r[8]) * 2;
        q[0] = (r[2] - r[6]) / s, q[1] = (r[1] + r[3]) / s, q[2] = s / 4, q[3] = (r[5] + r[7]) / s;
    } else {
        const double s = std::sqrt(1.0 + r[8] - r[0] - r[4]) * 2;
        q[0] = (r[3] - r[1]) / s, q[1] = (r[2] + r[6]) / s, q[2] = (r[5] + r[7]) / s, q[3] = s / 4;
    }
}
void rotation(const double q[4], M3 r) {
    const double w = q[0], x = q[1], y = q[2], z = q[3];
    r[0] = 1 - 2 * (y * y + z * z), r[1] = 2 * (x * y - z * w), r[2] = 2 * (x * z + y * w);
    r[3] = 2 * (x * y + z * w), r[4] = 1 - 2 * (x * x + z * z), r[5] = 2 * (y * z - x * w);
    r[6] = 2 * (x * z - y * w), r[7] = 2 * (y * z + x * w), r[8] = 1 - 2 * (x * x + y * y);
}
void slerp(const double a[4], const double b_in[4], double t, double out[4]) {
    double b[4] = {b_in[0], b_in[1], b_in[2], b_in[3]};
    double dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    if (dot < 0) dot = -dot, b[0] = -b[0], b[1] = -b[1], b[2] = -b[2], b[3] = -b[3];
    double ka = 1 - t, kb = t;
    if (dot < 0.9995) {
        const double theta = std::acos(std::min(dot, 1.0)), s = std::sin(theta);
        ka = std::sin((1 - t) * theta) / s, kb = std::sin(t * theta) / s;
    }
    double len = 0;
    for (int i = 0; i < 4; ++i) out[i] = ka * a[i] + kb * b[i], len += out[i] * out[i];
    len = std::sqrt(len);
    for (int i = 0; i < 4; ++i) out[i] /= len;
}
// The angle a rotation from u0 to u1 turns through.
double angle_between(const M3 u0, const M3 u1) {
    M3 t, r;
    transpose(u0, t);
    multiply(t, u1, r);
    return std::acos(std::clamp((r[0] + r[4] + r[8] - 1.0) / 2.0, -1.0, 1.0));
}

// A transform at vec4 v of a region of n vec4s: a 4x4's columns (x, y and
// z with w 0, then the translation with w 1) or a 3x4's rows (each with
// its translation in w).
bool fetch(const float* f, uint32_t n, uint32_t v, bool columns, M3 m, double t[3]) {
    if (v + (columns ? 4u : 3u) > n) return false;
    if (columns) {
        for (int c = 0; c < 3; ++c)
            if (f[(v + c) * 4 + 3] != 0.0f) return false;
        if (f[(v + 3) * 4 + 3] != 1.0f) return false;
    }
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            const float x = columns ? f[(v + c) * 4 + r] : f[(v + r) * 4 + c];
            if (!plain(x)) return false;
            m[r * 3 + c] = x;
        }
        const float x = columns ? f[(v + 3) * 4 + r] : f[(v + r) * 4 + 3];
        if (!plain(x)) return false;
        t[r] = x;
    }
    return true;
}

}  // namespace

Stats Plan::build(Frame& cur, const Frame& prev, const Frame* before) {
    Stats s;
    lerps_.clear(), turns_.clear();
    s.draws = cur.draws.size();
    cur.match.assign(cur.regions.size(), -1);

    // The draws, matched: by key, in order; where the two frames have a
    // different number with one key (something came or went), each to the
    // nearest of the others by where it is.
    std::unordered_map<uint64_t, std::vector<uint32_t>> earlier, now;
    for (uint32_t i = 0; i < prev.draws.size(); ++i) earlier[prev.draws[i].key].push_back(i);
    for (uint32_t i = 0; i < cur.draws.size(); ++i) now[cur.draws[i].key].push_back(i);
    std::vector<int32_t> pair(cur.draws.size(), -1);
    for (const auto& [key, cs] : now) {
        const auto it = earlier.find(key);
        if (it == earlier.end()) continue;
        const std::vector<uint32_t>& ps = it->second;
        if (ps.size() * cs.size() > 4096) {
            for (size_t i = 0; i < std::min(ps.size(), cs.size()); ++i) pair[cs[i]] = int32_t(ps[i]);
            continue;
        }
        // The closest pairs first, over the whole group, even with as many in
        // both (things drawn in an order that changes, as what's see-through
        // is sorted by its distance each frame); where they're as close
        // (where they are isn't known), in order.
        struct Candidate {
            float d;
            uint32_t c, p;
        };
        std::vector<Candidate> all;
        all.reserve(ps.size() * cs.size());
        for (const uint32_t c : cs)
            for (const uint32_t j : ps) {
                const float* x = cur.draws[c].print;
                const float* y = prev.draws[j].print;
                all.push_back({(x[0] - y[0]) * (x[0] - y[0]) + (x[1] - y[1]) * (x[1] - y[1]) + (x[2] - y[2]) * (x[2] - y[2]), c, j});
            }
        std::stable_sort(all.begin(), all.end(), [](const Candidate& x, const Candidate& y) { return x.d < y.d; });
        std::unordered_map<uint32_t, bool> taken;
        for (const Candidate& k : all)
            if (pair[k.c] < 0 && !taken[k.p]) pair[k.c] = int32_t(k.p), taken[k.p] = true;
    }
    // Each region of the newer frame with the one the matched draw read in
    // the same role (a region several draws read: the first's match).
    for (size_t c = 0; c < cur.draws.size(); ++c) {
        if (pair[c] < 0) continue;
        ++s.matched;
        const Draw& d = cur.draws[c];
        const Draw& e = prev.draws[size_t(pair[c])];
        for (int r = 0; r < kRoles; ++r) {
            const int32_t a = d.region[size_t(r)], b = e.region[size_t(r)];
            if (a < 0 || b < 0 || cur.match[size_t(a)] >= 0) continue;
            if (cur.regions[size_t(a)].size == prev.regions[size_t(b)].size) cur.match[size_t(a)] = b;
        }
    }

    // Each region's values.
    std::vector<float> angles, moves;
    for (size_t a = 0; a < cur.regions.size(); ++a) {
        const int32_t b = cur.match[a];
        if (b < 0) continue;
        const Region& ra = cur.regions[a];
        const Region& rb = prev.regions[size_t(b)];
        const float* n = cur.floats(int32_t(a));
        const float* p = prev.floats(b);
        if (std::memcmp(n, p, ra.size) == 0) continue;
        const float* h = nullptr;  // the frame before's
        if (before && size_t(b) < prev.match.size() && prev.match[size_t(b)] >= 0) {
            const int32_t c = prev.match[size_t(b)];
            if (before->regions[size_t(c)].size == rb.size) h = before->floats(c);
        }
        const uint32_t vecs = ra.size / 16;
        auto lerp = [&](uint32_t v, uint8_t mask, uint8_t steady) {
            lerps_.push_back({uint32_t(a), ra.at + v * 16, rb.at + v * 16, v * 16, mask, steady});
            ++s.vectors;
        };
        // The components of vec4 v that changed by no more than half their size.
        auto steady = [&](uint32_t v) {
            uint8_t m = 0;
            for (uint32_t c = 0; c < 4; ++c) {
                const uint32_t i = v * 4 + c;
                if (std::fabs(n[i] - p[i]) <= 0.5f * std::max({std::fabs(n[i]), std::fabs(p[i]), 1e-6f})) m |= uint8_t(1 << c);
            }
            return m;
        };
        for (uint32_t v = 0; v < vecs;) {
            if (std::memcmp(n + v * 4, p + v * 4, 16) == 0) {
                ++v;
                continue;
            }
            // A transform here, in both frames?
            uint32_t took = 0;
            for (const bool columns : {true, false}) {
                M3 m0, m1;
                double t0[3], t1[3];
                if (!fetch(p, vecs, v, columns, m0, t0) || !fetch(n, vecs, v, columns, m1, t1)) continue;
                const bool cols = square(m0, true) && square(m1, true), rows = square(m0, false) && square(m1, false);
                if (!cols && !rows) continue;
                const uint32_t k = columns ? 4 : 3;
                took = k;
                // A projection's rows (the fourth row along the third, as a
                // perspective's is): blended linearly with the row after,
                // keeping depth and w together.
                bool projective = false;
                if (!columns && v + 3 < vecs) {
                    const float* r3 = n + (v + 3) * 4;
                    const bool unit = r3[0] == 0.0f && r3[1] == 0.0f && r3[2] == 0.0f && r3[3] == 1.0f;
                    const double dot = r3[0] * m1[6] + r3[1] * m1[7] + r3[2] * m1[8];
                    const double l3 = std::sqrt(double(r3[0]) * r3[0] + double(r3[1]) * r3[1] + double(r3[2]) * r3[2]);
                    const double l2 = std::sqrt(m1[6] * m1[6] + m1[7] * m1[7] + m1[8] * m1[8]);
                    projective = !unit && l3 > 0 && l2 > 0 && std::fabs(dot) > 0.99 * l3 * l2;
                }
                M3 u0, u1;
                const bool turns = det(m0) > 0 && det(m1) > 0 && rotation_of(m0, u0) && rotation_of(m1, u1);
                const double angle = turns ? angle_between(u0, u1) : 0.0;
                double moved;
                {
                    const double l0 = std::sqrt(t0[0] * t0[0] + t0[1] * t0[1] + t0[2] * t0[2]);
                    const double l1 = std::sqrt(t1[0] * t1[0] + t1[1] * t1[1] + t1[2] * t1[2]);
                    const double d = std::sqrt((t1[0] - t0[0]) * (t1[0] - t0[0]) + (t1[1] - t0[1]) * (t1[1] - t0[1]) + (t1[2] - t0[2]) * (t1[2] - t0[2]));
                    moved = d / std::max({l0, l1, 1e-3});
                    if (turns) angles.push_back(float(angle));
                    moves.push_back(float(moved));
                }
                // Moved more than half its distance in a frame: somewhere else
                // (put there, or not the same thing: a draw matched wrongly),
                // not moving there; shown where it is.
                if (moved > 0.5) {
                    ++s.held;
                } else if (!turns || projective || angle < kSlerpFrom) {
                    // All of it, whole numbers too, and carried on past cur all or
                    // none of it: a transform's parts go together.
                    bool calm = true;
                    for (uint32_t i = 0; i < k; ++i) calm = calm && steady(v + i) == 0xF;
                    for (uint32_t i = 0; i < k; ++i) lerp(v + i, 0xF, calm ? 0xF : 0);
                } else if (angle >= kSnapFrom) {
                    ++s.held;
                } else {
                    Turn t{};
                    t.region = uint32_t(a), t.dst_at = v * 16, t.cur_at = ra.at + v * 16, t.columns = columns;
                    t.left = rows && !cols;
                    quaternion(u0, t.q0), quaternion(u1, t.q1);
                    M3 ut;
                    for (const auto& [m, u, out] : {std::tuple{&m0, &u0, t.p0}, std::tuple{&m1, &u1, t.p1}}) {
                        transpose(*u, ut);
                        if (t.left) multiply(*m, ut, out);  // M = P U: P = M U^T
                        else multiply(ut, *m, out);         // M = U P: P = U^T M
                    }
                    std::memcpy(t.t0, t0, sizeof t0), std::memcpy(t.t1, t1, sizeof t1);
                    turns_.push_back(t);
                    ++s.turned;
                }
                break;
            }
            if (took) {
                v += took;
                continue;
            }
            uint8_t mask = 0;
            for (int c = 0; c < 4; ++c) {
                const float x = p[v * 4 + c], y = n[v * 4 + c];
                if (std::memcmp(&x, &y, 4) == 0) continue;
                if (held(x, y, h ? h + v * 4 + c : nullptr)) ++s.held;
                else mask |= uint8_t(1 << c);
            }
            if (mask) lerp(v, mask, steady(v));
            ++v;
        }
    }
    auto median = [](std::vector<float>& v) {
        if (v.empty()) return 0.0f;
        std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(v.size() / 2), v.end());
        return v[v.size() / 2];
    };
    s.angle = median(angles), s.moved = median(moves);
    s.cut = (s.draws >= 16 && s.matched * 2 < s.draws) || (angles.size() >= 8 && s.angle > 0.5f) || (moves.size() >= 8 && s.moved > 0.5f);
    if (s.cut) lerps_.clear(), turns_.clear();
    return s;
}

void Plan::restore(const Frame& cur) const {
    for (const Lerp& l : lerps_) std::memcpy(cur.regions[l.region].dst + l.dst_at, cur.bytes.data() + l.cur_at, 16);
    for (const Turn& t : turns_) std::memcpy(cur.regions[t.region].dst + t.dst_at, cur.bytes.data() + t.cur_at, t.columns ? 64 : 48);
}

void Plan::apply(const Frame& cur, const Frame& prev, float alpha) const {
    for (const Lerp& l : lerps_) {
        float n[4], p[4], out[4];
        std::memcpy(n, cur.bytes.data() + l.cur_at, 16);
        std::memcpy(p, prev.bytes.data() + l.prev_at, 16);
        for (int c = 0; c < 4; ++c) {
            if (!((l.mask >> c) & 1)) {
                out[c] = n[c];
                continue;
            }
            // Past cur, only what moved steadily carries on; what jumped stays at cur.
            const float a = alpha > 1.0f && !((l.steady >> c) & 1) ? 1.0f : alpha;
            float v = p[c] + (n[c] - p[c]) * a;
            if (a > 1.0f) {
                if (p[c] >= 0.0f && n[c] >= 0.0f) v = std::max(v, 0.0f);
                if (p[c] >= 0.0f && n[c] >= 0.0f && p[c] <= 1.0f && n[c] <= 1.0f) v = std::min(v, 1.0f);
            }
            out[c] = v;
        }
        std::memcpy(cur.regions[l.region].dst + l.dst_at, out, 16);
    }
    for (const Turn& t : turns_) {
        double q[4];
        slerp(t.q0, t.q1, alpha, q);
        M3 u, p, m;
        rotation(q, u);
        for (int k = 0; k < 9; ++k) p[k] = t.p0[k] + (t.p1[k] - t.p0[k]) * alpha;
        if (t.left) multiply(p, u, m);
        else multiply(u, p, m);
        double tr[3];
        for (int k = 0; k < 3; ++k) tr[k] = t.t0[k] + (t.t1[k] - t.t0[k]) * alpha;
        float out[16];
        if (t.columns) {
            for (int c = 0; c < 3; ++c)
                for (int r = 0; r < 3; ++r) out[c * 4 + r] = float(m[r * 3 + c]);
            out[3] = out[7] = out[11] = 0.0f;
            for (int r = 0; r < 3; ++r) out[12 + r] = float(tr[r]);
            out[15] = 1.0f;
            std::memcpy(cur.regions[t.region].dst + t.dst_at, out, 64);
        } else {
            for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 3; ++c) out[r * 4 + c] = float(m[r * 3 + c]);
                out[r * 4 + 3] = float(tr[r]);
            }
            std::memcpy(cur.regions[t.region].dst + t.dst_at, out, 48);
        }
    }
}

}  // namespace windwaker::interp
