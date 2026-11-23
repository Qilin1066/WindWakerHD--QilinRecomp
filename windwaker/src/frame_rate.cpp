// The true unlocked frame rate (docs/frame-loop.md, roadmap step 8): the
// game's functions overridden to step its continuous state by the frame's
// share of a 30 Hz step. Written for one build of the executable (its
// SHA-256 below): the overrides go in only for it.
//
// QILIN_FRAME_PROFILE=1: each of the frame's subsystem calls (the HD frame
// fn_0203593C's, the game step's and fpcM_Management's) timed, with the
// drawing calls it recorded, logged every ten seconds: which render, which
// are logic.
#include "frame_rate.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "gx2.hpp"
#include "qilin/rt/system.hpp"

namespace windwaker {

namespace rt = qilin::rt;

namespace {

constexpr const char* kBczpV0 = "f9f461738949a09481dc1a31c01ad27db813c4c6058fdd7d015624a4146bbf0b";

// ---------------------------------------------------------------- the frame profile

struct Measured {
    uint32_t address;
    const char* what;
    std::atomic<uint64_t> calls{0}, ns{0}, commands{0};
};
// The HD frame's calls (fn_0203593C), the game step's (fn_025F16EC) and
// fpcM_Management's (fn_025DF908), in the order they're made.
Measured g_measured[] = {
    {0x02032FE8, "frame: 02032FE8"}, {0x020357CC, "frame: 020357CC"}, {0x025EE008, "frame: 025EE008"},
    {0x02756A2C, "frame: 02756A2C"}, {0x026181F8, "frame: 026181F8"}, {0x02615678, "frame: 02615678"},
    {0x02738CD8, "frame: 02738CD8"}, {0x025F16EC, "frame: the game step"}, {0x02708FC8, "frame: 02708FC8"},
    {0x0255E858, "frame: 0255E858"}, {0x02738CF4, "frame: 02738CF4"}, {0x0279077C, "frame: 0279077C"},
    {0x0271A27C, "frame: 0271A27C"}, {0x02619044, "frame: 02619044"}, {0x02729330, "frame: 02729330"},
    {0x02039834, "frame: 02039834"},
    {0x025F1614, "step: 025F1614 (every n-th)"}, {0x025F2D34, "step: 025F2D34"}, {0x025E15A0, "step: 025E15A0"},
    {0x025D42AC, "step: fapGm_Execute"},
    {0x025DDFE4, "fpcM: delete"}, {0x025E0EA4, "fpcM: pending"}, {0x025DDCAC, "fpcM: create"},
    {0x025DE748, "fpcM: execute (logic)"}, {0x025DE33C, "fpcM: draw"}, {0x025D4284, "fpcM: after (scene, overlap, camera)"},
    {0x0200E6EC, "step: cCt_Counter"},
    {0x0274CB20, "manager: frame begin"}, {0x0274D180, "manager: frame end (render, swap)"},
    {0x02035B88, "task vtable: 02035B88"},
    {0x02035678, "task vtable: 02035678"},
    {0x02748FE0, "task vtable: 02748FE0"},
    {0x02035A78, "task vtable: 02035A78"},
    {0x02035C70, "task vtable: 02035C70"},
    {0x027496CC, "task vtable: 027496CC"},
    {0x02745C18, "task vtable: 02745C18"},
    {0x027460E8, "task vtable: 027460E8"},
    {0x02745CD0, "task vtable: 02745CD0"},
    {0x027460EC, "task vtable: 027460EC"},
    {0x02745D84, "task vtable: 02745D84"},
    {0x0203593C, "task vtable: 0203593C"},
    {0x020355D0, "task vtable: 020355D0"},
    {0x0274C8C8, "task vtable: 0274C8C8"},
    {0x0274CF38, "task vtable: 0274CF38"},
    {0x0274D130, "task vtable: 0274D130"},
    {0x0274D264, "task vtable: 0274D264"},
    {0x02034FFC, "task vtable: 02034FFC"},
    {0x020352AC, "task vtable: 020352AC"},
    {0x0274CE10, "manager: render a"}, {0x0274CEA4, "manager: render b"}, {0x020350C4, "task: end (ProcUI, manager end)"},
};

template <size_t I>
bool measured(rt::Cpu& c) {
    Measured& m = g_measured[I];
    const uint64_t before = gx2::commands_recorded();
    const auto start = std::chrono::steady_clock::now();
    rt::call_original(c, m.address);
    m.ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    m.commands += gx2::commands_recorded() - before;
    if (++m.calls % 300 == 0 && I == 0) {
        std::string line = "frame profile (per call; inclusive):";
        for (const Measured& x : g_measured) {
            const uint64_t n = x.calls.load();
            if (!n) continue;
            char item[160];
            std::snprintf(item, sizeof item, "\n  %-40s %7llu calls %8.3f ms %8.1f drawing calls", x.what, static_cast<unsigned long long>(n),
                          double(x.ns.load()) / double(n) / 1e6, double(x.commands.load()) / double(n));
            line += item;
        }
        rt::log("%s", line.c_str());
    }
    return true;
}

template <size_t... I>
void measure_all(std::index_sequence<I...>) {
    (rt::override_function(g_measured[I].address, &measured<I>), ...);
}

// ---------------------------------------------------------------- particles (JParticle)

// Between whole steps each live particle is shown at its state a fraction P
// of the way into the next step: computed from its state after the last
// step with the game's own equations, the step scaled by P (age + P,
// velocity + acceleration P then drag to the power P, position + velocity
// P, rotation + speed P), the fields' force taken as the last step's. The
// whole step puts the state after the last step back first and runs the
// game's own code, so the game's logic is exactly as on the console. Start
// delays, children, deaths and the per-particle callbacks and processes
// stay on whole steps. docs/frame-loop.md has the layouts.
constexpr uint32_t kEmitterManagerCalc = 0x02821F3C;  // (manager, group): every emitter in a group
constexpr uint32_t kParticlesCalc = 0x02820498, kChildrenCalc = 0x028205D4;  // an emitter's particles, its children
constexpr uint32_t kEmitterWork = 0x104B5748;  // the emitter being calculated: +236 its scale

float peekf(uint32_t a) { return std::bit_cast<float>(rt::peek32(a)); }
void pokef(uint32_t a, float v) { rt::poke32(a, std::bit_cast<uint32_t>(v)); }

struct Stepped {
    uint32_t emitter;
    bool children;
    float scale[3];
};
struct Particle {
    uint32_t at;
    bool child;
    float scale[3];
    uint32_t words[12];   // +28: local position, global position, velocity, base velocity
    uint32_t age, ratio;  // +120, +128
    uint16_t rotation;    // +192
};
std::mutex g_particles_mutex;
std::vector<std::pair<uint32_t, uint32_t>> g_groups;  // calculated in the last whole step
std::vector<Stepped> g_stepped;
std::vector<Particle> g_particles;  // as after the last whole step
bool g_particles_taken = false;
std::atomic<uint64_t> g_particles_shown{0};

bool g_in_step = false;  // the game's step is running (not a frame between steps)

// The play scene's draw method (fn_025AF860), which runs much of the
// game's logic besides (collision, events, the environment's timers, the
// particles): a whole step's work, so on the frames between steps it
// isn't run.
constexpr uint32_t kSceneDraw = 0x025AF860;
std::atomic<uint64_t> g_scene_draws{0}, g_scene_skipped{0};
uint32_t game_info(rt::Cpu& c) {  // fn_025200D8: the game's global state
    rt::call(c, 0x025200D8);
    return c.r[3];
}
bool scene_draw(rt::Cpu& c) {
    if (!g_in_step) {
        // Only its drawing half (from 025B01DC): the lights, the layers'
        // processes drawn, and the draw lists set.
        ++g_scene_skipped;
        c.r[3] = 0x1047C89C;
        rt::call(c, 0x025AF6F8);
        c.r[3] = game_info(c) + 20940;
        rt::call(c, 0x025C4324);
        rt::call(c, 0x025DA76C);
        for (uint32_t layer = c.r[3]; layer;) {
            c.r[3] = rt::peek32(layer + 12);
            rt::call(c, 0x025DF8C4);
            c.r[3] = layer;
            rt::call(c, 0x025DA790);
            layer = c.r[3];
        }
        rt::call(c, 0x025986A4);
        if (c.r[3] == 0) {
            c.r[3] = rt::peek32(rt::peek32(game_info(c) + 23216) + 304);
            rt::call(c, 0x025A4944);
            for (uint32_t f : {0x02524CB4u, 0x02524DB4u, 0x02524EB4u, 0x02524FB4u, 0x025250B4u}) {
                c.r[3] = game_info(c) + 4768;
                rt::call(c, f);
            }
            c.r[3] = game_info(c) + 9892;
            rt::call(c, 0x025187A0);
            rt::call(c, 0x025BED4C);
            c.r[3] = game_info(c) + 22532;
            rt::call(c, 0x024EDDFC);
        }
        c.r[3] = 1;
        return true;
    }
    ++g_scene_draws;
    rt::call_original(c, kSceneDraw);
    return true;
}

bool emitter_manager_calc(rt::Cpu& c) {
    // Called from the play scene's draw (fn_025A8138 and its neighbours):
    // only ever in a whole step.
    if (!g_in_step) return true;
    const uint32_t manager = c.r[3], group = c.r[4];
    rt::call_original(c, kEmitterManagerCalc);
    const std::lock_guard g(g_particles_mutex);
    if (std::find(g_groups.begin(), g_groups.end(), std::pair{manager, group}) == g_groups.end()) g_groups.emplace_back(manager, group);
    return true;
}
template <bool Children>
bool particles_calc(rt::Cpu& c) {
    const Stepped st{c.r[3], Children, {peekf(kEmitterWork + 236), peekf(kEmitterWork + 240), peekf(kEmitterWork + 244)}};
    rt::call_original(c, Children ? kChildrenCalc : kParticlesCalc);
    const std::lock_guard g(g_particles_mutex);
    g_stepped.push_back(st);
    return true;
}

// Each node of the game's lists: +0 the object, +12 the next node.
template <class F>
void each_in_list(uint32_t node, F&& f) {
    for (unsigned n = 0; node && n < (1u << 20); ++n, node = rt::peek32(node + 12)) f(rt::peek32(node));
}

// The particles as the last whole step left them, the first frame after it.
void take_particles() {
    g_particles.clear();
    std::unordered_set<uint32_t> live;
    for (auto [manager, group] : g_groups) each_in_list(rt::peek32(manager + 80 + group * 12), [&](uint32_t e) { live.insert(e); });
    for (const Stepped& st : g_stepped) {
        if (!live.contains(st.emitter)) continue;  // deleted later in the step
        each_in_list(rt::peek32(st.emitter + (st.children ? 440 : 428)), [&](uint32_t p) {
            if (rt::peek8(p + 268) != 0 || (rt::peek32(p + 204) & 0x82) != 0) return;  // waiting to start, or ending
            Particle x{};
            x.at = p;
            x.child = st.children;
            for (unsigned k = 0; k < 3; ++k) x.scale[k] = st.scale[k];
            for (unsigned i = 0; i < 12; ++i) x.words[i] = rt::peek32(p + 28 + 4 * i);
            x.age = rt::peek32(p + 120);
            x.ratio = rt::peek32(p + 128);
            x.rotation = rt::peek16(p + 192);
            g_particles.push_back(x);
        });
    }
}

void restore_particles() {
    for (const Particle& x : g_particles) {
        for (unsigned i = 0; i < 12; ++i) rt::poke32(x.at + 28 + 4 * i, x.words[i]);
        rt::poke32(x.at + 120, x.age);
        rt::poke32(x.at + 128, x.ratio);
        rt::poke16(x.at + 192, x.rotation);
    }
}

void show_particles(double progress) {
    const float t = static_cast<float>(progress);
    for (const Particle& x : g_particles) {
        const uint32_t p = x.at;
        auto word = [&](unsigned offset) { return std::bit_cast<float>(x.words[(offset - 28) / 4]); };
        const float age_was = std::bit_cast<float>(x.age);
        const float age = std::max(0.0f, age_was + t), life = peekf(p + 124);
        pokef(p + 120, age);
        pokef(p + 128, age >= life ? 1.0f : age / life);
        // A child's velocity is stepped once it's a whole step old (fn_028205D4).
        const bool moves = !x.child || static_cast<int>(age_was + 1.0f) != 0;
        const float drag = peekf(p + 112), moment = peekf(p + 116) * peekf(p + 136);
        const float dragged = drag > 0.0f ? std::pow(drag, t) : 1.0f + (drag - 1.0f) * t;
        for (unsigned k = 0; k < 3; ++k) {
            float velocity = word(52 + 4 * k);
            if (moves) {
                const float base = (word(64 + 4 * k) + peekf(p + 76 + 4 * k) * t) * dragged;
                pokef(p + 64 + 4 * k, base);
                velocity = (base + peekf(p + 88 + 4 * k)) * moment;
                pokef(p + 52 + 4 * k, velocity);
            }
            // Moved from where the step left it (its base can be rewritten after
            // the step, as a particle ends: rebuilt from that, it would jump).
            const float moved = velocity * t;
            pokef(p + 28 + 4 * k, word(28 + 4 * k) + moved);
            pokef(p + 40 + 4 * k, std::fma(moved, x.scale[k], word(40 + 4 * k)));
        }
        const int speed = static_cast<int16_t>(rt::peek16(p + 194));
        rt::poke16(p + 192, static_cast<uint16_t>(x.rotation + std::lround(speed * progress)));
    }
    g_particles_shown += g_particles.size();
}

// ---------------------------------------------------------------- finding what draws step

// QILIN_FIND_BETWEEN=n: the guest's memory kept before the n-th frame
// between steps (after the particles are shown) and compared after it: what
// changed was changed by the draw half or the rest of the HD frame, which
// run every rendered frame, so anything there that is the game's state
// moving on runs too fast. Logged: the changed words by 64 KiB block, and
// floats that moved by a neighbour's value and words that went up by one.
struct Kept {
    uint32_t start;
    std::vector<uint32_t> words;
};
std::vector<Kept> g_kept;
uint64_t find_between_at() {
    static const uint64_t at = [] {
        const char* e = std::getenv("QILIN_FIND_BETWEEN");
        return e && *e ? std::strtoull(e, nullptr, 10) : 0ull;
    }();
    return at;
}
void keep_memory() {
    constexpr uint32_t kPage = 0x10000;
    g_kept.clear();
    for (uint64_t a = 0x10000000; a < 0x60000000; a += kPage) {
        const uint32_t p = uint32_t(a);
        if (!rt::mapped(p, kPage)) continue;
        if (g_kept.empty() || g_kept.back().start + g_kept.back().words.size() * 4 != p) g_kept.push_back({p, {}});
        for (uint32_t i = 0; i < kPage; i += 4) g_kept.back().words.push_back(rt::peek32(p + i));
    }
}
void compare_memory(const char* what) {
    std::map<uint32_t, unsigned> blocks;
    std::string sample;
    unsigned changed = 0, stepped = 0, counted = 0;
    for (const Kept& k : g_kept)
        for (size_t i = 2; i + 2 < k.words.size(); ++i) {
            const uint32_t addr = k.start + uint32_t(i * 4), now = rt::peek32(addr), was = k.words[i];
            if (now == was) continue;
            ++changed;
            ++blocks[addr & ~0xFFFFu];
            const float fw = std::bit_cast<float>(was), fn = std::bit_cast<float>(now);
            const char* kind = nullptr;
            char rate_text[48] = "";
            if (now == was + 1 && was < 0x01000000) {
                kind = "+1", ++counted;
            } else if (std::isfinite(fw) && std::isfinite(fn) && std::abs(fw) < 1e6f) {
                for (int off : {-12, -8, -4, 4, 8, 12}) {
                    const float rate = std::bit_cast<float>(rt::peek32(uint32_t(int64_t(addr) + off)));
                    if (!(std::abs(rate) >= 1e-4f && std::abs(rate) <= 1e3f) || std::abs(fn - (fw + rate)) > 1e-5f * std::max(1.0f, std::abs(fn))) continue;
                    kind = "+rate", ++stepped;
                    std::snprintf(rate_text, sizeof rate_text, " (rate %g at %+d)", double(rate), off);
                    break;
                }
            }
            if (kind && sample.size() < 40000) {
                char line[200];
                std::snprintf(line, sizeof line, "  %08X %s: %08X -> %08X (%g -> %g)%s\n", addr, kind, was, now, double(fw), double(fn), rate_text);
                sample += line;
            }
        }
    std::string hist;
    for (const auto& [b, n] : blocks) {
        char item[32];
        std::snprintf(item, sizeof item, " %08X:%u", b, n);
        hist += item;
    }
    rt::log("between: %s: %u words changed (%u floats stepped by a neighbour, %u words up by one); by 64 KiB block:%s", what, changed, stepped,
            counted, hist.c_str());
    rt::log("%s", sample.c_str());
}

// ---------------------------------------------------------------- models

// Every model is calculated (fn_027F561C: its joints placed and animated
// from its placement, a 3x4 matrix at +200, and its animations' frames) on
// every rendered frame, in the draw half, from state the step sets. Between
// steps each model's placement is moved on by P of the last step's change
// (rotation and translation), the game's own code calculates the model from
// that, and the step's own placement is put back.
constexpr uint32_t kModelCalc = 0x027F561C;
constexpr uint32_t kPlacement = 200;  // a model's placement: 3x4, rows
struct Placement {
    uint64_t step = 0;  // the whole step that recorded cur
    bool has_prev = false, steady = false;  // steady: the last step's change in line with the one before
    float cur[12], prev[12];
};

// A change in line with the one before: no sudden jump (a cut, a placement
// set afresh), where the last step says nothing of the next.
bool in_line(const float* before, const float* last, const float* now, int stride) {
    float a2 = 0, b2 = 0;
    for (int k = 0; k < 3; ++k) {
        const float a = last[k * stride] - before[k * stride], b = now[k * stride] - last[k * stride];
        a2 += a * a, b2 += b * b;
    }
    return std::sqrt(b2) <= 4.0f * std::sqrt(a2) + 20.0f;
}
std::unordered_map<uint32_t, Placement> g_placements;
std::mutex g_placements_mutex;
std::atomic<uint64_t> g_models_moved{0}, g_models_still{0};
double g_progress = 0;  // P on a frame between steps
std::atomic<uint64_t> g_camera_moved{0};
bool g_between_frame = false;
uint64_t g_step_number = 0;
struct PlacementCheck {
    double moved = 0, missed = 0;
    uint64_t n = 0;
} g_placement_check;

// The placement P of the way on from cur along cur - prev: the translation
// straight on, the rotation and scale columns on and then made orthogonal
// again with their lengths kept. Teleports (more than 3000 units or a
// quarter turn in a step) aren't moved.
bool moved_on(const Placement& x, double progress, float out[12]) {
    const float t = static_cast<float>(progress);
    float d2 = 0;
    for (int r = 0; r < 3; ++r) d2 += (x.cur[r * 4 + 3] - x.prev[r * 4 + 3]) * (x.cur[r * 4 + 3] - x.prev[r * 4 + 3]);
    if (d2 > 3000.0f * 3000.0f) return false;
    float col[3][3], length[3];
    for (int j = 0; j < 3; ++j) {
        float a2 = 0, b2 = 0, ab = 0;
        for (int r = 0; r < 3; ++r) {
            const float a = x.prev[r * 4 + j], b = x.cur[r * 4 + j];
            a2 += a * a, b2 += b * b, ab += a * b;
            col[j][r] = b + (b - a) * t;
        }
        if (a2 <= 0 || b2 <= 0 || ab < 0.7f * std::sqrt(a2 * b2)) return false;
        length[j] = std::sqrt(b2);
    }
    // Gram-Schmidt on the columns, then each back to its length.
    auto dot = [](const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    auto unit = [&](float* v) {
        const float l = std::sqrt(dot(v, v));
        if (l > 0) v[0] /= l, v[1] /= l, v[2] /= l;
        return l > 0;
    };
    if (!unit(col[0])) return false;
    for (int k = 0; k < 3; ++k) col[1][k] -= dot(col[0], col[1]) * col[0][k];
    if (!unit(col[1])) return false;
    const float d0 = dot(col[0], col[2]), d1 = dot(col[1], col[2]);
    for (int k = 0; k < 3; ++k) col[2][k] -= d0 * col[0][k] + d1 * col[1][k];
    if (!unit(col[2])) return false;
    for (int j = 0; j < 3; ++j)
        for (int r = 0; r < 3; ++r) out[r * 4 + j] = col[j][r] * length[j];
    for (int r = 0; r < 3; ++r) out[r * 4 + 3] = x.cur[r * 4 + 3] + (x.cur[r * 4 + 3] - x.prev[r * 4 + 3]) * t;
    return true;
}

// A model's animations (each joint's animation object, from the model's data
// +172: a count at +4, 28-byte entries from +8, the object at +20). The
// ones calculated by fn_027F4490, fn_025E49D0 or fn_025E5BF8 keep a frame
// control: +8 the frame, +12 the start, +16 the end, +20 the rate, +24 how
// it wraps (fn_027DB2A8 loops, fn_027DB360 holds at the end), +44 a copy of
// the frame. Between steps each is given its frame P of a step on, wrapped
// by its own function, for the calculation, and has the step's put back.
constexpr uint32_t kAnimCalcs[] = {0x027F4490, 0x025E49D0, 0x025E5BF8};
constexpr uint32_t kWrapLoop = 0x027DB2A8, kWrapHold = 0x027DB360;
struct Frame {
    uint32_t anim, frame, copy;
};
std::atomic<uint64_t> g_anims_moved{0};

void move_animations(rt::Cpu& c, uint32_t model, double progress, std::vector<Frame>& kept) {
    const uint32_t data = rt::peek32(model + 172);
    if (!data || !rt::mapped(data, 12)) return;
    const uint32_t count = rt::peek32(data + 4), table = rt::peek32(data + 8);
    if (count == 0 || count > 1024 || !rt::mapped(table, count * 28)) return;
    // The registers the call to the model's calculation needs, kept across
    // the wrap functions' calls.
    uint32_t r[13];
    double f[14];
    std::memcpy(r, c.r, sizeof r);
    std::memcpy(f, c.ps0, sizeof f);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t anim = rt::peek32(table + i * 28 + 20);
        if (!anim || !rt::mapped(anim, 48)) continue;
        if (std::any_of(kept.begin(), kept.end(), [&](const Frame& k) { return k.anim == anim; })) continue;
        const uint32_t calc = rt::peek32(rt::peek32(anim) + 36);
        if (std::find(std::begin(kAnimCalcs), std::end(kAnimCalcs), calc) == std::end(kAnimCalcs)) continue;
        const uint32_t wrap = rt::peek32(anim + 24);
        const float rate = peekf(anim + 20);
        if ((wrap != kWrapLoop && wrap != kWrapHold) || rate == 0.0f || !std::isfinite(rate)) continue;
        kept.push_back({anim, rt::peek32(anim + 8), rt::peek32(anim + 44)});
        c.ps0[1] = double(peekf(anim + 8) + rate * static_cast<float>(progress));
        c.ps0[2] = double(peekf(anim + 12));
        c.ps0[3] = double(peekf(anim + 16));
        rt::call(c, wrap);
        const float frame = static_cast<float>(c.ps0[1]);
        pokef(anim + 8, frame);
        pokef(anim + 44, frame);
        ++g_anims_moved;
    }
    std::memcpy(c.r, r, sizeof r);
    std::memcpy(c.ps0, f, sizeof f);
}

bool model_calc(rt::Cpu& c) {
    const uint32_t model = c.r[3], at = model + kPlacement;
    float now[12];
    for (int i = 0; i < 12; ++i) now[i] = peekf(at + 4 * i);
    if (!g_between_frame) {
        const std::lock_guard g(g_placements_mutex);
        Placement& x = g_placements[model];
        if (x.step != g_step_number) {  // the first calculation this step: the step's placement
            const bool follows = x.step + 1 == g_step_number && x.step != 0;
            if (follows && x.has_prev) {  // how far one whole step on lands from the step's own
                double d2 = 0, e2 = 0;
                for (int r = 0; r < 3; ++r) {
                    const double was = x.cur[r * 4 + 3], guess = 2.0 * x.cur[r * 4 + 3] - x.prev[r * 4 + 3], real = now[r * 4 + 3];
                    d2 += (real - was) * (real - was), e2 += (real - guess) * (real - guess);
                }
                if (d2 > 1e-6) g_placement_check.moved += std::sqrt(d2), g_placement_check.missed += std::sqrt(e2), ++g_placement_check.n;
            }
            x.steady = follows && x.has_prev && in_line(x.prev + 3, x.cur + 3, now + 3, 4);
            if (follows) std::memcpy(x.prev, x.cur, sizeof x.cur);
            x.has_prev = follows;
            std::memcpy(x.cur, now, sizeof now);
            x.step = g_step_number;
        }
        rt::call_original(c, kModelCalc);
        return true;
    }
    float shown[12];
    bool move = false;
    {
        const std::lock_guard g(g_placements_mutex);
        const auto it = g_placements.find(model);
        // Moved only while it stands where the step left it (a placement
        // set afresh on this frame by the caller is that too).
        move = it != g_placements.end() && it->second.step == g_step_number && it->second.has_prev && it->second.steady &&
               std::memcmp(now, it->second.cur, sizeof now) == 0 && moved_on(it->second, g_progress, shown);
    }
    thread_local std::vector<Frame> frames;
    frames.clear();
    move_animations(c, model, g_progress, frames);
    if (move) {
        ++g_models_moved;
        for (int i = 0; i < 12; ++i) pokef(at + 4 * i, shown[i]);
    } else {
        ++g_models_still;
    }
    rt::call_original(c, kModelCalc);
    if (move)
        for (int i = 0; i < 12; ++i) pokef(at + 4 * i, now[i]);
    for (const Frame& k : frames) rt::poke32(k.anim + 8, k.frame), rt::poke32(k.anim + 44, k.copy);
    return true;
}

// ---------------------------------------------------------------- the camera

// The camera (the game's state +0x5AF8) looks from its eye at its centre
// with its up (+0xDC: nine floats), from which its draw makes the view on
// every rendered frame. Between steps they're moved on by P of the last
// step's change and put back after the draw half.
constexpr uint32_t kCameraInInfo = 0x5AF8, kLookAt = 0xDC;
struct LookAt {
    uint32_t camera = 0;
    uint64_t step = 0;
    bool has_prev = false, steady = false;
    float cur[9], prev[9];
} g_look;
struct LookCheck {
    double moved = 0, missed = 0;
    uint64_t n = 0;
} g_look_check;

uint32_t camera_now(rt::Cpu& c) {
    const uint32_t camera = rt::peek32(game_info(c) + kCameraInInfo);
    return camera >= 0x10000000 && camera < 0x60000000 && rt::mapped(camera, 0x200) ? camera : 0;
}
// After a whole step: the step's eye, centre and up.
void record_look(rt::Cpu& c) {
    const uint32_t camera = camera_now(c);
    float now[9];
    if (camera)
        for (int i = 0; i < 9; ++i) now[i] = peekf(camera + kLookAt + 4 * i);
    const bool follows = camera && camera == g_look.camera && g_look.step + 1 == g_step_number;
    if (follows && g_look.has_prev) {
        double d2 = 0, e2 = 0;
        for (int i = 0; i < 3; ++i) {
            const double was = g_look.cur[i], guess = 2.0 * g_look.cur[i] - g_look.prev[i], real = now[i];
            d2 += (real - was) * (real - was), e2 += (real - guess) * (real - guess);
        }
        if (d2 > 1e-6) g_look_check.moved += std::sqrt(d2), g_look_check.missed += std::sqrt(e2), ++g_look_check.n;
    }
    g_look.steady = follows && g_look.has_prev && in_line(g_look.prev, g_look.cur, now, 1) && in_line(g_look.prev + 3, g_look.cur + 3, now + 3, 1);
    if (follows) std::memcpy(g_look.prev, g_look.cur, sizeof g_look.cur);
    g_look.has_prev = follows;
    if (camera) std::memcpy(g_look.cur, now, sizeof now);
    g_look.camera = camera;
    g_look.step = g_step_number;
}
// A frame between steps: the eye, centre and up moved on (true: put back after).
bool move_look(rt::Cpu& c, double progress) {
    const uint32_t camera = camera_now(c);
    if (!camera || camera != g_look.camera || !g_look.has_prev || !g_look.steady || g_look.step != g_step_number) return false;
    float now[9];
    for (int i = 0; i < 9; ++i) now[i] = peekf(camera + kLookAt + 4 * i);
    if (std::memcmp(now, g_look.cur, sizeof now) != 0) return false;  // changed since the step: leave it
    float d2 = 0;
    for (int i = 0; i < 3; ++i) d2 += (g_look.cur[i] - g_look.prev[i]) * (g_look.cur[i] - g_look.prev[i]);
    if (d2 > 3000.0f * 3000.0f) return false;  // a cut
    const float t = static_cast<float>(progress);
    float shown[9];
    for (int i = 0; i < 9; ++i) shown[i] = g_look.cur[i] + (g_look.cur[i] - g_look.prev[i]) * t;
    const float up = std::sqrt(shown[6] * shown[6] + shown[7] * shown[7] + shown[8] * shown[8]),
                was = std::sqrt(g_look.cur[6] * g_look.cur[6] + g_look.cur[7] * g_look.cur[7] + g_look.cur[8] * g_look.cur[8]);
    if (!(up > 0)) return false;
    for (int i = 6; i < 9; ++i) shown[i] *= was / up;
    for (int i = 0; i < 9; ++i) pokef(camera + kLookAt + 4 * i, shown[i]);
    return true;
}
void restore_look() {
    for (int i = 0; i < 9; ++i) pokef(g_look.camera + kLookAt + 4 * i, g_look.cur[i]);
}

// ---------------------------------------------------------------- the step

// Game time, in 30 Hz steps: each rendered frame adds s, the real time since
// the frame before in 30 Hz steps (at most one: below 30 frames a second
// the game slows, as on the console), so the game keeps its speed whatever
// the frame rate the display and the machine allow. The
// game's step (fn_025F16EC: its frame counter, the scene's processes'
// logic, their draw) runs whole on the frames where game time crosses a
// step; on the others only the draw half (the matrices reset, then
// fpcDw_Handler: every process puts its current state in the draw lists),
// which the HD renderer then renders as usual.
constexpr uint32_t kGameStep = 0x025F16EC, kMtxInit = 0x0200FAC4, kDrawHandler = 0x025DE33C;
constexpr uint32_t kDrawIterator = 0x025DF8C8, kDrawIteratorArg = 0x025DF8C4;
double g_step = 1.0;          // s: this rendered frame's share of a 30 Hz step
double g_game_time = 0.0;     // since the last whole step, in steps
std::chrono::steady_clock::time_point g_last_frame{};
std::atomic<uint64_t> g_whole{0}, g_between{0};

bool game_step(rt::Cpu& c) {
    const auto now = std::chrono::steady_clock::now();
    g_step = g_last_frame == std::chrono::steady_clock::time_point{}
                 ? 1.0
                 : std::min(1.0, std::chrono::duration<double>(now - g_last_frame).count() * 30.0);
    g_last_frame = now;
    static auto report = now;
    static uint64_t whole_was = 0, between_was = 0;
    if (now - report >= std::chrono::seconds(5)) {
        const double secs = std::chrono::duration<double>(now - report).count();
        const uint64_t between = g_between - between_was;
        rt::log("frame rate: %.1f game steps a second (30 is the game's speed), %.1f frames a second; %.0f particles stepped a frame between",
                double(g_whole - whole_was) / secs, double(g_whole + g_between - whole_was - between_was) / secs,
                between ? double(g_particles_shown.exchange(0)) / double(between) : 0.0);
        {
            const std::lock_guard g(g_placements_mutex);
            rt::log("frame rate: models moved on between steps %llu, left %llu; a step moves them %.3f on average, one step on misses the step's own by %.3f (%llu)",
                    static_cast<unsigned long long>(g_models_moved.exchange(0)), static_cast<unsigned long long>(g_models_still.exchange(0)),
                    g_placement_check.n ? g_placement_check.moved / double(g_placement_check.n) : 0.0,
                    g_placement_check.n ? g_placement_check.missed / double(g_placement_check.n) : 0.0,
                    static_cast<unsigned long long>(g_placement_check.n));
            g_placement_check = {};
        }
        rt::log("frame rate: animations moved on between steps %llu", static_cast<unsigned long long>(g_anims_moved.exchange(0)));
        rt::log("frame rate: the camera moved on %llu frames between steps; a step moves its eye %.3f on average, one step on misses the step's own by %.3f (%llu)",
                static_cast<unsigned long long>(g_camera_moved.exchange(0)), g_look_check.n ? g_look_check.moved / double(g_look_check.n) : 0.0,
                g_look_check.n ? g_look_check.missed / double(g_look_check.n) : 0.0, static_cast<unsigned long long>(g_look_check.n));
        g_look_check = {};
        rt::log("frame rate: the play scene's logic run %llu times, its drawing alone %llu", static_cast<unsigned long long>(g_scene_draws.exchange(0)),
                static_cast<unsigned long long>(g_scene_skipped.exchange(0)));
        report = now, whole_was = g_whole, between_was = g_between;
    }
    g_game_time += g_step;
    if (g_game_time >= 1.0 - 1e-9) {
        g_game_time -= 1.0;
        ++g_whole;
        {
            const std::lock_guard g(g_particles_mutex);
            if (g_particles_taken) restore_particles();
            g_particles_taken = false;
            g_particles.clear();
            g_groups.clear();
            g_stepped.clear();
        }
        g_between_frame = false;
        ++g_step_number;
        if (g_step_number % 300 == 0) {  // models gone for a while are forgotten
            const std::lock_guard g(g_placements_mutex);
            std::erase_if(g_placements, [](const auto& kv) { return kv.second.step + 2 < g_step_number; });
        }
        g_in_step = true;
        rt::call_original(c, kGameStep);
        g_in_step = false;
        const uint32_t result = c.r[3];  // the step's, for its caller
        record_look(c);
        c.r[3] = result;
        return true;
    }
    ++g_between;
    g_between_frame = true;
    g_progress = g_game_time;
    {
        const std::lock_guard g(g_particles_mutex);
        if (!g_particles_taken) take_particles();
        g_particles_taken = true;
        show_particles(g_game_time);
    }
    const bool finding = find_between_at() && g_between == find_between_at();
    if (finding) keep_memory();
    // The draw half alone. Registers the step's caller relies on are the
    // ones the guest's calling convention keeps (r1, r13-r31, f14-f31): the
    // functions called keep them themselves.
    rt::call(c, kMtxInit);
    // (Before the handler's arguments: it calls the game.)
    const bool looked = move_look(c, g_game_time);
    c.r[3] = kDrawIterator;
    c.r[4] = kDrawIteratorArg;
    rt::call(c, kDrawHandler);
    if (looked) {
        ++g_camera_moved;
        // How far the view the camera made puts the eye from the one given.
        restore_look();
    }
    if (finding) compare_memory("the draw half (fpcDw_Handler)");
    return true;
}

}  // namespace

void install_frame_rate(const char* program_sha256) {
    if (std::strcmp(program_sha256, kBczpV0) != 0) return;
    // The profile first: the frame rate's override of the game step replaces its measuring there.
    if (const char* e = std::getenv("QILIN_FRAME_PROFILE"); e && *e && *e != '0') {
        measure_all(std::make_index_sequence<std::size(g_measured)>{});
        rt::log("frame rate: the frame's calls are measured (QILIN_FRAME_PROFILE)");
    }
    if (const char* e = std::getenv("QILIN_FRAME_RATE"); e && *e) {
        const unsigned rate = static_cast<unsigned>(std::strtoul(e, nullptr, 10));
        if (rate > 30 && rate <= 480) {
            rt::override_function(kGameStep, &game_step);
            rt::override_function(kEmitterManagerCalc, &emitter_manager_calc);
            rt::override_function(kSceneDraw, &scene_draw);
            rt::override_function(kModelCalc, &model_calc);
            rt::override_function(kParticlesCalc, &particles_calc<false>);
            rt::override_function(kChildrenCalc, &particles_calc<true>);
            rt::log("frame rate: %u frames a second; the game's steps by the clock", rate);
        }
    }
}

}  // namespace windwaker
