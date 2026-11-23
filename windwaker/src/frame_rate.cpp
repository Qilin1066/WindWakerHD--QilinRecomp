// The true unlocked frame rate (docs/frame-loop.md, roadmap step 8): the
// game's logic run on every rendered frame, its systems changed to move
// things on by the frame's share of a 30 Hz step. Written for one build of the executable (its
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

float peekf(uint32_t a) { return std::bit_cast<float>(rt::peek32(a)); }
void pokef(uint32_t a, float v) { rt::poke32(a, std::bit_cast<uint32_t>(v)); }

// ---------------------------------------------------------------- finding what a frame moves on

// QILIN_FIND_BETWEEN=n: the guest's memory kept before the n-th frame's
// logic and compared after it: what a frame moves on. Logged: the changed
// words by 64 KiB block, and floats that moved by a neighbour's value and
// words that went up by one (a system that steps by a fixed amount a frame
// is still to be scaled).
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

// ---------------------------------------------------------------- the time scale

// The game's logic runs whole on every rendered frame; s, the real time
// since the frame before in 30 Hz steps (at most one: below 30 frames a
// second the game slows, as on the console), is the share of the game's
// 30 Hz step that frame stands for. Each of the game's systems that moves
// something on by a fixed amount a step is changed to move it on by that
// amount times s (below), so the game keeps its speed whatever the frame
// rate. A system not changed yet runs as many times too fast as there are
// frames for each of the console's.
double g_step = 1.0;  // s
std::chrono::steady_clock::time_point g_last_frame{};
std::atomic<uint64_t> g_frames{0};
// Things the game counts in whole steps (delays, emissions, children)
// happen on ticks: the frames where game time passes a whole 30 Hz step, as
// often as on the console.
double g_tick_time = 0.0;
bool g_tick = true;

// ---------------------------------------------------------------- animation

// Every animation advances through its frame controller's update
// (fn_027F3884; J3DFrameCtrl::update's work in this build's own field
// order): +0 the rate, +4 the frame (frame += rate, then the play mode at
// +14: held, looped, back and forth...), +8 and +10 the start and the end,
// +15 its state. The update is given the rate times s. The scaled rate is
// left in the controller for the rest of the frame, as the game's checks
// for an animation passing a frame (to start a sound, an effect) go back by
// the rate; the controller's own rate is remembered so it isn't scaled
// twice, and taken afresh when the game sets another.
constexpr uint32_t kFrameCtrlUpdate = 0x027F3884;
struct Rate {
    uint32_t scaled_bits;  // what was left in the controller
    float own;             // the game's rate
};
std::unordered_map<uint32_t, Rate> g_rates;
std::mutex g_rates_mutex;
std::atomic<uint64_t> g_animations{0};

bool frame_ctrl_update(rt::Cpu& c) {
    const uint32_t ctrl = c.r[3];
    const uint32_t bits = rt::peek32(ctrl);
    float own = std::bit_cast<float>(bits);
    {
        const std::lock_guard g(g_rates_mutex);
        const auto it = g_rates.find(ctrl);
        if (it != g_rates.end() && it->second.scaled_bits == bits) own = it->second.own;  // ours: the game's own is remembered
        const float scaled = own * static_cast<float>(g_step);
        pokef(ctrl, scaled);
        g_rates[ctrl] = {std::bit_cast<uint32_t>(scaled), own};
    }
    ++g_animations;
    rt::call_original(c, kFrameCtrlUpdate);
    return true;
}

// ---------------------------------------------------------------- particles (JParticle)

// A particle (docs/frame-loop.md has the layout): +16 its base, +28 its
// local position, +40 its global one, +52 its velocity, +64 its base
// velocity, +76 its acceleration, +88 the fields' velocity this step, +100
// the fields' velocity kept, +112 drag, +116 and +136 its moment, +120 its
// age, +124 its life, +128 age over life, +192 its rotation and +194 the
// rotation's speed (16-bit), +204 flags, +268 its start delay. The game's
// age, velocity and position steps are replaced by the same arithmetic
// scaled by s. The emitter's step (delays, emission, children, callbacks
// and processes) runs on ticks; on the frames between, its particles move.
constexpr uint32_t kAgeStep = 0x02826F80, kVelocityStep = 0x02826FE0, kPositionStep = 0x0282711C;
constexpr uint32_t kFieldsCalc = 0x02824BA8, kEmitterCalc = 0x02820700, kEmitterSetUp = 0x0281FCEC;
constexpr uint32_t kProcesses = 0x0282E57C, kChildProcesses = 0x0282E610;
constexpr uint32_t kWork = 0x104B5748;  // the emitter being calculated: +4 it, +224 its position, +236 its scale
constexpr uint32_t kOne = 0x101712B8, kZero = 0x10171278;  // the game's 1.0 and 0.0
std::atomic<uint64_t> g_particles{0};

bool age_step(rt::Cpu& c) {
    const uint32_t p = c.r[3];
    float age = peekf(p + 120) + peekf(kOne) * static_cast<float>(g_step);
    if (age < peekf(kZero)) age = peekf(kZero);
    uint32_t flags = rt::peek32(p + 204) & ~1u;
    rt::poke32(p + 204, flags);
    pokef(p + 120, age);
    const float life = peekf(p + 124);
    if (!(age < life)) {
        pokef(p + 128, peekf(kOne));
        rt::poke32(p + 204, flags | 2);
    } else {
        pokef(p + 128, age / life);
    }
    ++g_particles;
    return true;
}

bool velocity_step(rt::Cpu& c) {
    const uint32_t p = c.r[3];
    const float t = static_cast<float>(g_step);
    for (int k = 0; k < 3; ++k) pokef(p + 88 + 4 * k, peekf(kZero));
    if (rt::peek32(p + 204) & 0x20)  // following its emitter
        for (int k = 0; k < 3; ++k) pokef(p + 16 + 4 * k, peekf(kWork + 224 + 4 * k));
    for (int k = 0; k < 3; ++k) pokef(p + 64 + 4 * k, peekf(p + 64 + 4 * k) + peekf(p + 76 + 4 * k) * t);
    if (!(rt::peek32(p + 204) & 0x40)) {
        // The fields: what they add to the kept velocity is scaled by s.
        float kept[3];
        for (int k = 0; k < 3; ++k) kept[k] = peekf(p + 100 + 4 * k);
        const uint32_t r31 = c.r[31];
        c.r[3] = rt::peek32(kWork + 4) + 412;
        c.r[4] = p;
        rt::call(c, kFieldsCalc);
        c.r[31] = r31;
        for (int k = 0; k < 3; ++k) {
            pokef(p + 100 + 4 * k, kept[k] + (peekf(p + 100 + 4 * k) - kept[k]) * t);
            pokef(p + 88 + 4 * k, peekf(p + 88 + 4 * k) * t);
        }
    }
    const float drag = peekf(p + 112), dragged = drag > 0.0f ? std::pow(drag, t) : 1.0f + (drag - 1.0f) * t;
    const float moment = peekf(p + 116) * peekf(p + 136);
    for (int k = 0; k < 3; ++k) {
        const float base = peekf(p + 64 + 4 * k) * dragged;
        pokef(p + 64 + 4 * k, base);
        const float fields = peekf(p + 88 + 4 * k) + peekf(p + 100 + 4 * k);
        pokef(p + 88 + 4 * k, fields);
        pokef(p + 52 + 4 * k, (base + fields) * moment);
    }
    return true;
}

bool position_step(rt::Cpu& c) {
    const uint32_t p = c.r[3];
    const float t = static_cast<float>(g_step);
    for (int k = 0; k < 3; ++k) {
        const float local = peekf(p + 28 + 4 * k) + peekf(p + 52 + 4 * k) * t;
        pokef(p + 28 + 4 * k, local);
        pokef(p + 40 + 4 * k, std::fma(local, peekf(kWork + 236 + 4 * k), peekf(p + 16 + 4 * k)));
    }
    return true;
}

// Rotation: +192 += +194 a step, here times s, the fraction kept per particle.
std::unordered_map<uint32_t, float> g_turns;
void turn(uint32_t p, uint16_t before) {
    const int speed = static_cast<int16_t>(rt::peek16(p + 194));
    float& part = g_turns[p];
    const float want = static_cast<float>(speed) * static_cast<float>(g_step) + part;
    const int whole = static_cast<int>(std::floor(want));
    part = want - static_cast<float>(whole);
    rt::poke16(p + 192, static_cast<uint16_t>(before + whole));
}
template <uint32_t Address>
bool processes(rt::Cpu& c) {
    const uint32_t p = c.r[4];
    const uint16_t before = rt::peek16(p + 192);
    rt::call_original(c, Address);
    turn(p, before);
    return true;
}

// Each node of the game's lists: +0 the object, +12 the next node.
template <class F>
void each_in_list(uint32_t node, F&& f) {
    for (unsigned n = 0; node && n < (1u << 20); ++n, node = rt::peek32(node + 12)) f(rt::peek32(node));
}

bool emitter_calc(rt::Cpu& c) {
    if (g_tick) {
        rt::call_original(c, kEmitterCalc);
        return true;
    }
    // Between ticks: the emitter's particles and children move on.
    const uint32_t emitter = c.r[3];
    if ((rt::peek32(emitter + 596) & 2) || rt::peek8(emitter + 980) || rt::peek8(emitter + 981)) return true;  // stopped or waiting
    rt::call(c, kEmitterSetUp);  // the work area: this emitter's position and scale
    for (const uint32_t list : {428u, 440u}) {
        const bool children = list == 440;
        std::vector<uint32_t> ps;
        each_in_list(rt::peek32(emitter + list), [&](uint32_t p) { ps.push_back(p); });
        for (const uint32_t p : ps) {
            if (rt::peek8(p + 268) != 0 || (rt::peek32(p + 204) & 0x82)) continue;  // waiting to start, or ending
            c.r[3] = p;
            age_step(c);
            if (rt::peek32(p + 204) & 0x80) continue;
            if (!children || static_cast<int>(peekf(p + 120)) != 0) {
                c.r[3] = p;
                velocity_step(c);
            }
            c.r[3] = p;
            position_step(c);
            turn(p, rt::peek16(p + 192));
        }
    }
    return true;
}

// ---------------------------------------------------------------- the step

constexpr uint32_t kGameStep = 0x025F16EC;

bool game_step(rt::Cpu& c) {
    const auto now = std::chrono::steady_clock::now();
    g_step = g_last_frame == std::chrono::steady_clock::time_point{}
                 ? 1.0
                 : std::min(1.0, std::chrono::duration<double>(now - g_last_frame).count() * 30.0);
    g_last_frame = now;
    ++g_frames;
    g_tick_time += g_step;
    g_tick = g_tick_time >= 1.0 - 1e-9;
    if (g_tick) g_tick_time -= 1.0;
    if (g_frames % 3000 == 0) g_turns.clear();
    static auto report = now;
    static uint64_t frames_was = 0;
    if (now - report >= std::chrono::seconds(5)) {
        const double secs = std::chrono::duration<double>(now - report).count();
        const double frames = double(std::max<uint64_t>(1, g_frames - frames_was));
        rt::log("frame rate: %.1f frames a second, the game's logic on each at %.3f of a 30 Hz step; %.0f animations and %.0f particles a frame",
                double(g_frames - frames_was) / secs, g_step, double(g_animations.exchange(0)) / frames, double(g_particles.exchange(0)) / frames);
        report = now, frames_was = g_frames;
        const std::lock_guard g(g_rates_mutex);
        if (g_rates.size() > 100000) g_rates.clear();  // controllers long gone
    }
    if (find_between_at() && g_frames == find_between_at()) keep_memory();
    rt::call_original(c, kGameStep);
    if (find_between_at() && g_frames == find_between_at()) compare_memory("one frame's logic");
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
            rt::override_function(kFrameCtrlUpdate, &frame_ctrl_update);
            rt::override_function(kAgeStep, &age_step);
            rt::override_function(kVelocityStep, &velocity_step);
            rt::override_function(kPositionStep, &position_step);
            rt::override_function(kProcesses, &processes<kProcesses>);
            rt::override_function(kChildProcesses, &processes<kChildProcesses>);
            rt::override_function(kEmitterCalc, &emitter_calc);
            rt::log("frame rate: %u frames a second; the game's logic on every frame, scaled to its time", rate);
        }
    }
}

}  // namespace windwaker
