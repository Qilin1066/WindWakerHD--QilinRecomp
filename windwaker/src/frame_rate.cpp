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
    for (uint64_t a = 0x10000000; a < 0xF6000000; a += kPage) {  // MEM2, and MEM1 (0xF4000000, 32 MB)
        if (a == 0x60000000) a = 0xF4000000;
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
            } else if (now + 1 == was && was < 0x01000000 && was != 0) {
                kind = "-1", ++counted;
            } else if ((addr & 2) == 0 && (now >> 16) + 1 == (was >> 16) && (now & 0xFFFF) == (was & 0xFFFF)) {
                kind = "-1 (16-bit, high)", ++counted;
            } else if ((now & 0xFFFF) + 1 == (was & 0xFFFF) && (now >> 16) == (was >> 16)) {
                kind = "-1 (16-bit, low)", ++counted;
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
    rt::log("between: %s: %u words changed (%u floats stepped by a neighbour, %u words up or down by one); by 64 KiB block:%s", what, changed, stepped,
            counted, hist.c_str());
    rt::log("%s", sample.c_str());
}

// QILIN_FIND_WHOLE=t: from t seconds in, every word of the guest's memory
// that changes from one frame's start to the next is followed over eight
// frames more, as a float and as two 16-bit halves. Logged: those whose
// change a frame is steadier than their change divided by s (a value moved
// on a whole step a frame changes by about the same amount each frame; one
// scaled by s changes in step with s), moving the same way every frame.
// State still moved on a whole step a frame, wherever it lives. Above 30
// frames a second only; over those frames s is set to 0.25 and 0.75 in turn
// (game time keeps its pace), so the two kinds of change can't look alike.
constexpr int kWholeFrames = 8;
struct Whole {
    uint32_t addr, last;
    float d[3][kWholeFrames];  // the float's change, the high half's, the low half's
    uint8_t mask;              // 1 float, 2 high half, 4 low half: still a candidate
};
std::vector<Whole> g_whole;
std::vector<double> g_whole_steps;
int g_whole_phase = 0;
double g_whole_from = -1;
std::map<uint32_t, uint32_t> g_whole_processes;  // the processes run while it follows them: address, kind
// The process an address is in (within 0x2000 of one's start), as text.
std::string whole_owner(uint32_t addr) {
    auto it = g_whole_processes.upper_bound(addr);
    if (it == g_whole_processes.begin()) return "";
    --it;
    if (addr - it->first >= 0x2000) return "";
    char text[48];
    std::snprintf(text, sizeof text, " [kind %u +%X]", it->second, addr - it->first);
    return text;
}
// s for this frame while the search runs (from the frame that keeps memory
// to the last it compares), else the clock's.
double whole_step(double since_start, double step) {
    if (g_whole_from < 0 || since_start < g_whole_from || g_whole_phase >= kWholeFrames) return step;
    return g_whole_phase % 2 ? 0.25 : 0.75;
}
bool plain_float(uint32_t w) {
    const float f = std::bit_cast<float>(w);
    return std::isfinite(f) && std::abs(f) < 1e7f && (f == 0 || std::abs(f) > 1e-6f);
}
// The change of each reading from was to now; clears what no longer moves.
uint8_t whole_delta(uint32_t was, uint32_t now, uint8_t mask, float out[3]) {
    out[0] = plain_float(was) && plain_float(now) ? std::bit_cast<float>(now) - std::bit_cast<float>(was) : 0;
    out[1] = static_cast<int16_t>((now >> 16) - (was >> 16));
    out[2] = static_cast<int16_t>((now & 0xFFFF) - (was & 0xFFFF));
    for (int r = 0; r < 3; ++r)
        if (out[r] == 0) mask &= ~(1u << r);
    return mask;
}
// The spread of xs relative to their mean (all of one sign: else infinite).
double relative_spread(const double* xs, int n) {
    double mean = 0;
    for (int i = 0; i < n; ++i) mean += xs[i];
    mean /= n;
    double var = 0;
    for (int i = 0; i < n; ++i) {
        if ((xs[i] > 0) != (mean > 0)) return 1e30;
        var += (xs[i] - mean) * (xs[i] - mean);
    }
    return std::sqrt(var / n) / std::abs(mean);
}
void find_whole(double since_start, double step) {
    static double last_step = 1.0;  // the s of the frame whose change is compared now
    const double made_with = last_step;
    last_step = step;
    if (g_whole_from < 0 || g_whole_phase > kWholeFrames || since_start < g_whole_from) return;
    if (g_whole_phase == 0) {
        keep_memory();
        ++g_whole_phase;
        return;
    }
    // The change since the last frame's start was made with the last frame's s.
    const int frame = g_whole_phase - 1;
    if (g_whole_phase == 1) {
        for (const Kept& k : g_kept)
            for (size_t i = 0; i < k.words.size(); ++i) {
                const uint32_t addr = k.start + uint32_t(i * 4), now = rt::peek32(addr);
                if (now == k.words[i]) continue;
                Whole w{addr, now, {}, 0};
                float d[3];
                w.mask = whole_delta(k.words[i], now, 7, d);
                for (int r = 0; r < 3; ++r) w.d[r][0] = d[r];
                if (w.mask) g_whole.push_back(w);
            }
        g_kept.clear();
        g_kept.shrink_to_fit();
        rt::log("whole: %zu words changed in a frame; following them", g_whole.size());
    } else {
        std::vector<Whole> kept;
        for (Whole& w : g_whole) {
            const uint32_t now = rt::peek32(w.addr);
            float d[3];
            w.mask = whole_delta(w.last, now, w.mask, d);
            if (!w.mask) continue;
            for (int r = 0; r < 3; ++r) w.d[r][frame] = d[r];
            w.last = now;
            kept.push_back(w);
        }
        g_whole = std::move(kept);
    }
    g_whole_steps.push_back(made_with);
    if (++g_whole_phase <= kWholeFrames) return;
    // g_whole_steps[i] is the s of the frame whose change is d[.][i].
    std::string steps;
    for (int i = 0; i < kWholeFrames; ++i) {
        char item[16];
        std::snprintf(item, sizeof item, " %.3f", g_whole_steps[i]);
        steps += item;
    }
    std::string out;
    std::map<uint32_t, unsigned> blocks;
    unsigned found = 0;
    static const char* kReading[3] = {"float", "high half", "low half"};
    for (const Whole& w : g_whole)
        for (int r = 0; r < 3; ++r) {
            if (!(w.mask & (1u << r))) continue;
            double raw[kWholeFrames], per_step[kWholeFrames];
            for (int i = 0; i < kWholeFrames; ++i) raw[i] = w.d[r][i], per_step[i] = w.d[r][i] / g_whole_steps[i];
            const double a = relative_spread(raw, kWholeFrames), b = relative_spread(per_step, kWholeFrames);
            if (!(a < 0.5 * b) || a > 0.2) continue;
            if (r == 0 && std::abs(raw[0]) < 1e-5 * std::max(1.0, double(std::abs(std::bit_cast<float>(w.last))))) continue;  // rounding
            ++found;
            ++blocks[w.addr & ~0xFFFFu];
            if (out.size() > 60000) continue;
            char line[200];
            std::snprintf(line, sizeof line, "\n  %08X = %08X (%g): %s %+g a frame (spread %.3f; over s %.3f)", w.addr, w.last,
                          double(std::bit_cast<float>(w.last)), kReading[r], raw[0], a, b);
            out += line;
            out += whole_owner(w.addr);
        }
    std::string hist;
    for (const auto& [blk, n] : blocks) {
        char item[32];
        std::snprintf(item, sizeof item, " %08X:%u", blk, n);
        hist += item;
    }
    g_whole_processes.clear();
    rt::log("whole: %u readings moved about the same every frame over %d frames (s:%s); by 64 KiB block:%s%s", found, kWholeFrames, steps.c_str(),
            hist.c_str(), out.c_str());
    g_whole.clear();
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
// A process scaled by its fields is running (below): the per-function
// conversions pass through rather than scale twice.
bool g_object_scaled = false;
// A function converted by hand is running (Link's move step, the clouds):
// the stepped stores inside it are left as the game makes them, its own
// conversion scaling what it moved.
bool g_by_hand = false;
struct ByHand {
    bool was = g_by_hand;
    ByHand() { g_by_hand = true; }
    ~ByHand() { g_by_hand = was; }
    ByHand(const ByHand&) = delete;
    ByHand& operator=(const ByHand&) = delete;
};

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

// ---------------------------------------------------------------- actors' movement

// An actor (this build's fopAc_ac_c: the GameCube's layout 0x11C further
// on): +0x314 its position, +0x33C its speed, +0x322 its facing (16-bit),
// +0x370 its forward speed, +0x374 gravity, +0x378 the fastest it falls.
// fn_025D6768 (fopAcM_calcSpeed: speed from the forward speed and facing,
// gravity added to the vertical) is given gravity times s; fn_025D67C0
// (fopAcM_posMoveF, 45 callers; fn_025D6830, fopAcM_posMove, both, 134)
// moves the position by speed (and the ground's movement, if given) times
// s. The speeds stay a step's: they're what the step is a share of.
constexpr uint32_t kCalcSpeed = 0x025D6768, kPosMoveF = 0x025D67C0;
std::atomic<uint64_t> g_moves{0};

bool calc_speed(rt::Cpu& c) {
    if (g_object_scaled) {
        rt::call_original(c, kCalcSpeed);
        return true;
    }
    const uint32_t actor = c.r[3];
    const uint32_t gravity = rt::peek32(actor + 884);
    pokef(actor + 884, std::bit_cast<float>(gravity) * static_cast<float>(g_step));
    rt::call_original(c, kCalcSpeed);
    rt::poke32(actor + 884, gravity);
    return true;
}
bool pos_move_f(rt::Cpu& c) {
    if (g_object_scaled) {
        rt::call_original(c, kPosMoveF);
        return true;
    }
    const uint32_t actor = c.r[3], ground = c.r[4];
    const float t = static_cast<float>(g_step);
    for (int k = 0; k < 3; ++k) {
        float v = peekf(actor + 788 + 4 * k) + peekf(actor + 828 + 4 * k) * t;
        if (ground) v += peekf(ground + 4 * k) * t;
        pokef(actor + 788 + 4 * k, v);
    }
    ++g_moves;
    return true;
}

// ---------------------------------------------------------------- easing (cLib)

// The game's easing and chasing (SComponent's cLib_*), used by actors and
// the camera everywhere, given their share: a fraction k of the way a step
// becomes 1 - (1 - k)^s, a step's length times s. Their own code then runs
// (so what they return, as "reached", stays true). The 16-bit angle ones
// are worked here, with the fraction of a unit each frame leaves kept for
// the next.
//   fn_0200ED84 cLib_addCalc2 (v, target f1, k f2, longest f3), 1467 callers
//   fn_0200EDC8 cLib_addCalc0 (v, k f1, longest f2), 359
//   fn_0200ECD4 cLib_addCalc (v, target f1, k f2, longest f3, shortest f4), 253
//   fn_0200F5C8 cLib_chaseF (v, target f1, step f2), 215
//   fn_0200F428 cLib_addCalcAngleS2 (s16 v, target, divisor, longest), 1244
//   fn_0200F378 cLib_addCalcAngleS (s16 v, target, divisor, longest, shortest), 317
constexpr uint32_t kAddCalc2 = 0x0200ED84, kAddCalc0 = 0x0200EDC8, kAddCalc = 0x0200ECD4, kChaseF = 0x0200F5C8;
constexpr uint32_t kAddCalcAngleS2 = 0x0200F428, kAddCalcAngleS = 0x0200F378;
std::atomic<uint64_t> g_eases{0};

double share(double k) {  // k of the way a step: the frame's share of it
    if (k > 0.0 && k < 1.0) return 1.0 - std::pow(1.0 - k, g_step);
    return k * g_step;
}
double single(double v) { return static_cast<double>(static_cast<float>(v)); }

bool add_calc2(rt::Cpu& c) {
    if (g_object_scaled) {
        rt::call_original(c, kAddCalc2);
        return true;
    }
    c.ps0[2] = single(share(c.ps0[2]));
    c.ps0[3] = single(c.ps0[3] * g_step);
    ++g_eases;
    rt::call_original(c, kAddCalc2);
    return true;
}
bool add_calc0(rt::Cpu& c) {
    if (g_object_scaled) {
        rt::call_original(c, kAddCalc0);
        return true;
    }
    c.ps0[1] = single(share(c.ps0[1]));
    c.ps0[2] = single(c.ps0[2] * g_step);
    ++g_eases;
    rt::call_original(c, kAddCalc0);
    return true;
}
bool add_calc(rt::Cpu& c) {
    if (g_object_scaled) {
        rt::call_original(c, kAddCalc);
        return true;
    }
    c.ps0[2] = single(share(c.ps0[2]));
    c.ps0[3] = single(c.ps0[3] * g_step);
    c.ps0[4] = single(c.ps0[4] * g_step);
    ++g_eases;
    rt::call_original(c, kAddCalc);
    return true;
}
bool chase_f(rt::Cpu& c) {
    if (g_object_scaled) {
        rt::call_original(c, kChaseF);
        return true;
    }
    c.ps0[2] = single(c.ps0[2] * g_step);
    ++g_eases;
    rt::call_original(c, kChaseF);
    return true;
}

thread_local std::unordered_map<uint32_t, double> g_angle_parts;  // the fraction of a unit an angle is owed (the game's thread's)
// The angle at a moved on by d (a fraction of the frame's work), the
// fraction kept; the angle as it is now.
int16_t turn_angle(uint32_t a, double d) {
    double& part = g_angle_parts[a];
    const double want = d + part;
    const double whole = std::trunc(want);
    part = want - whole;
    const int16_t v = static_cast<int16_t>(static_cast<int16_t>(rt::peek16(a)) + static_cast<int>(whole));
    rt::poke16(a, static_cast<uint16_t>(v));
    return v;
}
bool add_calc_angle_s2(rt::Cpu& c) {
    if (g_object_scaled) {
        rt::call_original(c, kAddCalcAngleS2);
        return true;
    }
    const uint32_t a = c.r[3];
    const int v = static_cast<int16_t>(rt::peek16(a));
    const int diff = static_cast<int16_t>(static_cast<int>(c.r[4]) - v);
    const int divisor = static_cast<int>(c.r[5]), longest = static_cast<int>(c.r[6]);
    if (divisor == 0) {
        rt::call_original(c, kAddCalcAngleS2);  // as the game does
        return true;
    }
    double d = diff * share(1.0 / divisor);
    d = std::clamp(d, -longest * g_step, longest * g_step);
    turn_angle(a, d);
    ++g_eases;
    return true;
}
bool add_calc_angle_s(rt::Cpu& c) {
    if (g_object_scaled) {
        rt::call_original(c, kAddCalcAngleS);
        return true;
    }
    const uint32_t a = c.r[3];
    const int v = static_cast<int16_t>(rt::peek16(a)), target = static_cast<int16_t>(c.r[4]);
    const int diff = static_cast<int16_t>(target - v);
    const int divisor = static_cast<int>(c.r[5]), longest = static_cast<int>(c.r[6]), shortest = static_cast<int>(c.r[7]);
    ++g_eases;
    if (v == target) {
        c.r[3] = 0;
        return true;
    }
    if (divisor == 0) {
        rt::call_original(c, kAddCalcAngleS);
        return true;
    }
    const int step = static_cast<int16_t>(diff / divisor);
    if (step > shortest || step < -shortest) {  // eased, at most the longest
        double d = diff * share(1.0 / divisor);
        d = std::clamp(d, -longest * g_step, longest * g_step);
        const int16_t now = turn_angle(a, d);
        c.r[3] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(target - now)));
        return true;
    }
    // The shortest step towards it, stopping there.
    const double d = (diff >= 0 ? shortest : -shortest) * g_step;
    {
        const double want = d + g_angle_parts[a];
        if ((diff >= 0 && want >= diff) || (diff < 0 && want <= diff)) {
            g_angle_parts.erase(a);
            rt::poke16(a, static_cast<uint16_t>(target));
            c.r[3] = 0;
            return true;
        }
    }
    const int16_t now = turn_angle(a, d);
    c.r[3] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(target - now)));
    return true;
}

// The countdown timers (cLib_calcTimer's copies: if not zero, less one,
// returning it) count on ticks only; between, they return what they hold.
struct Timer {
    uint32_t address;
    int bytes;
    bool sign;
};
constexpr Timer kTimers[] = {{0x02055B64, 2, true}, {0x0211D2F8, 4, false}, {0x025AADC8, 4, false}, {0x0207A9A0, 1, false},
                             {0x022ED854, 1, false}, {0x0220CCB8, 1, true}, {0x02235570, 2, false}};
template <size_t I>
bool timer(rt::Cpu& c) {
    constexpr Timer t = kTimers[I];
    if (g_tick) {
        rt::call_original(c, t.address);
        return true;
    }
    const uint32_t a = c.r[3];
    uint32_t v = t.bytes == 4 ? rt::peek32(a) : t.bytes == 2 ? rt::peek16(a) : rt::peek8(a);
    if (t.sign && t.bytes == 2) v = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(v)));
    if (t.sign && t.bytes == 1) v = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(v)));
    c.r[3] = v;
    return true;
}
template <size_t... I>
void timers_all(std::index_sequence<I...>) {
    (rt::override_function(kTimers[I].address, &timer<I>), ...);
}

// ---------------------------------------------------------------- Link

// Link moves himself (fn_023FDA74: his own posMove, fn_023FCBA0, in its
// modes, then the collision, which can set his position outright). The
// frame's change to his position is scaled by s (the collision has passed
// the whole step's end, and the shorter move lies along it), and the
// change to his vertical speed when it's no more than gravity (a jump or a
// knock sets it outright and stays whole). Measured before (QILIN_LINK_FIELDS):
// his position moved a whole step's distance a frame at 144 while his
// animation's frames moved s of a step.
constexpr uint32_t kLinkMove = 0x023FDA74;
bool link_move(rt::Cpu& c) {
    const uint32_t link = c.r[3];
    float pos[3];
    for (int k = 0; k < 3; ++k) pos[k] = peekf(link + 788 + 4 * k);
    const float vy = peekf(link + 832), gravity = peekf(link + 884);
    {
        const ByHand by_hand;
        rt::call_original(c, kLinkMove);
    }
    const float t = static_cast<float>(g_step);
    const float vy_now = peekf(link + 832);
    for (int k = 0; k < 3; ++k) {
        const float now = peekf(link + 788 + 4 * k);
        if (!std::isfinite(now) || !std::isfinite(pos[k])) continue;
        // His height: scaled where it moved freely by his vertical speed (in
        // the air); a height the collision set (on the ground, a step up or
        // down) is kept, or each frame would leave him off the ground and the
        // next snap him back, and the camera bob with him.
        if (k == 1 && std::abs(now - (pos[1] + vy_now)) > 0.01f) continue;
        pokef(link + 788 + 4 * k, pos[k] + (now - pos[k]) * t);
    }
    if (std::isfinite(vy_now) && std::abs(vy_now - vy) <= std::abs(gravity) * 1.01f) pokef(link + 832, vy + (vy_now - vy) * t);
    return true;
}

// ---------------------------------------------------------------- the swim meter

// The swim meter's per-frame method (fn_026E743C, in a table at 1010741C)
// shows the stamina left (the game's state +0x5B4C) over its most (+0x5B50)
// and, while it drains (+0x5BB0), takes one from it: on ticks only, so it
// drains 30 a second whatever the frame rate; the gauge is drawn from it on
// every frame.
constexpr uint32_t kSwimMeter = 0x026E743C, kStaminaLeft = 0x5B4C;
uint32_t state_of(rt::Cpu& c) {  // fn_025200D8: the game's state
    const uint32_t r3 = c.r[3];
    rt::call(c, 0x025200D8);
    const uint32_t info = c.r[3];
    c.r[3] = r3;
    return info;
}
bool swim_meter(rt::Cpu& c) {
    const uint32_t info = state_of(c);
    const uint32_t before = rt::peek32(info + kStaminaLeft);
    rt::call_original(c, kSwimMeter);
    if (!g_tick && rt::peek32(info + kStaminaLeft) + 1 == before) rt::poke32(info + kStaminaLeft, before);
    return true;
}

// ---------------------------------------------------------------- the clouds

// fn_0256A44C moves the clouds (the environment, fn_02555D10, +2720 its
// work, the elements from +160 in it, 56 bytes each, as many as the
// environment's +2552 says): floats at +0 to +44 (+40 eased through
// cLib_addCalc, scaled already), a 16-bit countdown at +50, its state at
// +52. Its own code runs; then each float it moved is moved by that times
// s, the 16-bit fields keep their change on ticks only, and an element
// whose state changed is left as the game made it.
constexpr uint32_t kClouds = 0x0256A44C, kEnvironment = 0x02555D10;
bool clouds(rt::Cpu& c) {
    const uint32_t r3 = c.r[3];
    rt::call(c, kEnvironment);
    const uint32_t env = c.r[3];
    c.r[3] = r3;
    const uint32_t work = rt::peek32(env + 2720);
    const int count = static_cast<int16_t>(rt::peek16(env + 2552));
    if (!work || count <= 0 || count > 1024 || !rt::mapped(work + 160, static_cast<uint32_t>(count) * 56)) {
        rt::call_original(c, kClouds);
        return true;
    }
    thread_local std::vector<uint8_t> was;
    was.resize(static_cast<size_t>(count) * 56);
    std::memcpy(was.data(), rt::guest_ptr(work + 160), was.size());
    {
        const ByHand by_hand;
        rt::call_original(c, kClouds);
    }
    const float t = static_cast<float>(g_step);
    for (int i = 0; i < count; ++i) {
        const uint32_t e = work + 160 + static_cast<uint32_t>(i) * 56;
        const uint8_t* old = was.data() + static_cast<size_t>(i) * 56;
        if (rt::peek8(e + 52) != old[52]) continue;  // its state changed: as the game made it
        for (uint32_t o = 0; o < 48; o += 4) {
            if (o == 40) continue;
            uint32_t ob;
            std::memcpy(&ob, old + o, 4);
            ob = std::byteswap(ob);
            const uint32_t nb = rt::peek32(e + o);
            if (ob == nb) continue;
            const float of = std::bit_cast<float>(ob), nf = std::bit_cast<float>(nb);
            if (std::isfinite(of) && std::isfinite(nf)) pokef(e + o, of + (nf - of) * t);
        }
        if (!g_tick) {
            for (uint32_t o = 48; o < 52; ++o) rt::poke8(e + o, old[o]);
        }
    }
    return true;
}

// ---------------------------------------------------------------- counters

// The game's frame counters count steps: much of its logic times itself by
// them (every n frames, blinking, cycles). cCt_Counter (fn_0200E6EC, two
// counters at 101FF558, the second reset when called with 1) runs on ticks
// only; the counters the logic adds to in place are put back after a frame
// that isn't a tick: 101FF560 (by the play scene, at 025B0178),
// 10474AC4, 1048D0A8 (by the step itself) and 1046D9D4 to 1046D9E0 (by
// the environment, fn_0246C08C).
constexpr uint32_t kCounter = 0x0200E6EC;
// The time of day (the game's state +0x4F24, 0 to 360, advanced by its rate
// at +0x4F1C each step): its change a frame scaled by s (not across its
// wrap to 0, and not a jump: a setting, or a sleep).
constexpr uint32_t kTimeOfDay = 0x10473FD4;
constexpr uint32_t kStepCounters[] = {0x101FF560, 0x10474AC4, 0x1048D0A8, 0x1046D9D4, 0x1046D9D8, 0x1046D9DC, 0x1046D9E0};
bool counter(rt::Cpu& c) {
    if (g_tick) rt::call_original(c, kCounter);
    return true;
}

// ---------------------------------------------------------------- the step

constexpr uint32_t kGameStep = 0x025F16EC;

// QILIN_MEASURE=1: how far Link (the game's state +0x5804, his position at
// +0x314) and the camera's eye (+0x5AF8, +0xDC) go a second, logged every
// five seconds, at any frame rate (at 30 too): the game's speed, read from
// its own state.
struct Travel {
    double link = 0, eye = 0, drained = 0, day = 0;
    float day_was = -1;
    uint32_t stamina_was = 0;
    float link_was[3] = {}, eye_was[3] = {};
    bool have = false;
};
Travel g_travel;
void measure(rt::Cpu& c) {
    const uint32_t r3 = c.r[3];
    rt::call(c, 0x025200D8);
    const uint32_t info = c.r[3];
    c.r[3] = r3;
    const float day = peekf(kTimeOfDay);
    if (g_travel.day_was >= 0 && day >= g_travel.day_was && day - g_travel.day_was < 5.0f) g_travel.day += day - g_travel.day_was;
    g_travel.day_was = day;
    const uint32_t stamina = rt::peek32(info + 0x5B4C);
    if (stamina < g_travel.stamina_was) g_travel.drained += g_travel.stamina_was - stamina;
    g_travel.stamina_was = stamina;
    const uint32_t link = rt::peek32(info + 0x5804), camera = rt::peek32(info + 0x5AF8);
    if (link < 0x10000000 || camera < 0x10000000 || !rt::mapped(link, 0x400) || !rt::mapped(camera, 0x200)) {
        g_travel.have = false;
        return;
    }
    float l[3], e[3];
    for (int k = 0; k < 3; ++k) l[k] = peekf(link + 0x314 + 4 * k), e[k] = peekf(camera + 0xDC + 4 * k);
    if (g_travel.have) {
        double dl = 0, de = 0;
        for (int k = 0; k < 3; ++k) {
            dl += double(l[k] - g_travel.link_was[k]) * double(l[k] - g_travel.link_was[k]);
            de += double(e[k] - g_travel.eye_was[k]) * double(e[k] - g_travel.eye_was[k]);
        }
        if (dl < 1000.0 * 1000.0) g_travel.link += std::sqrt(dl);  // not a warp
        if (de < 1000.0 * 1000.0) g_travel.eye += std::sqrt(de);
    }
    std::memcpy(g_travel.link_was, l, sizeof l);
    std::memcpy(g_travel.eye_was, e, sizeof e);
    g_travel.have = true;
    static auto report = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - report >= std::chrono::seconds(5)) {
        const double secs = std::chrono::duration<double>(now - report).count();
        rt::log("measure: Link went %.1f units a second, the camera's eye %.1f; swim stamina drained %.1f a second; the time of day %.4f a second",
                g_travel.link / secs, g_travel.eye / secs, g_travel.drained / secs, g_travel.day / secs);
        g_travel.link = g_travel.eye = g_travel.drained = g_travel.day = 0;
        report = now;
    }
}
bool g_measuring = false;

// QILIN_ACTOR_FIELDS=t[,seconds]: for three seconds (or as given) from t
// seconds in, every process's logic (fpcEx_Execute, fn_025DF508, the
// process at [r3 + 12]) watched: its first 0x1400 bytes before and after, and for each process kind (+8) and
// offset how much the word changed a frame on average (as a float where it
// looks like one, else as a number), logged at the end. A run at 30 against
// one at a higher rate, kind by kind and offset by offset: a field changing
// as much a frame at both is still stepped a whole step a frame.
constexpr uint32_t kProcessExecute = 0x025DF508, kWatchedBytes = 0x1400;
struct FieldStat {
    double sum = 0;
    uint32_t frames = 0;
    bool fp = true;
};
std::map<std::pair<uint32_t, uint32_t>, FieldStat> g_field_stats;  // (kind, offset)
std::map<uint32_t, uint32_t> g_kind_frames;                         // frames a kind was seen
double g_actor_from = 0, g_actor_for = 3.0;
std::chrono::steady_clock::time_point g_actor_start{};
bool g_actor_logged = false;
std::vector<uint32_t> g_actor_kept;
// ---------------------------------------------------------------- processes scaled by their fields

// Processes that move things on in code of their own (the camera's run,
// an actor family's movement, the sea's or the grass's motion): their logic
// runs as it is, then the fields of theirs seen moving continuously as
// floats at 30 (QILIN_ACTOR_FIELDS on the scripted walk round Outset; the
// home and old positions left out, a copy of the current) have the change
// scaled by s. Nothing else of theirs is touched: pointers, numbers and
// states are never in a table. While such a process runs, the per-function
// conversions (easing, movement) pass through, so nothing is scaled twice.
// Not for a process that sets its fields outright from something else each
// frame (kind 68, the King of Red Lions moored, set from the sea's waves):
// scaling that only makes it trail; what drives it is to be paced.
//   476 the camera; 194, 89, 173, 255 actors (by their process kind,
// +8); with the 16-bit angles of theirs seen turning steadily at 30 (the
// turn times s, the fraction kept).
struct KindFields {
    uint32_t kind;
    std::vector<uint32_t> offsets;  // floats
    std::vector<uint32_t> angles = {};  // 16-bit, turning steadily
    // Exclusive: every field the process moves is here, and the per-function
    // conversions pass through while it runs. Additive: only the fields
    // measured still whole-step are here, and the conversions go on scaling
    // the rest (a process moving only now and then by them).
    bool exclusive = true;
};
const std::vector<KindFields> kScaledKinds = {
    {320, {0x380, 0x384, 0x950, 0x954}, {}, false},  // idle at 144: these a whole step a frame (fn_02274A80, fn_02267B64)
    {321, {0x9B4}, {}, false},                      // fn_0227D7E0
    // The moored boat (fn_02362C58): +14C0 its bob's phase (512 and a global a
    // step; its height is the sea's there plus the bob), +328/+32C its tilt
    // (eased rates added each step), +644/+646 phases of its rotation.
    {68, {}, {0x328, 0x32C, 0x644, 0x646, 0x14C0}, false},
    {255, {}, {0x30E, 0x322}},  // turning at 799 a step: its facing, its model's
    {89, {0x110, 0x114, 0x118, 0x11C, 0x120, 0x124, 0x194, 0x198, 0x19C, 0x314, 0x318, 0x31C, 0x588, 0x58C, 0x590, 0x594, 0x598, 0x59C}, {0x554, 0x556, 0x568}},
    {173, {0x4AC, 0x4B0, 0x4B4, 0x4B8, 0x4BC, 0x4C0, 0x4C4, 0x4C8, 0x4CC, 0x4D0, 0x4D4, 0x4D8, 0x4DC, 0x4E0, 0x4E4, 0x4E8, 0x4EC, 0x4F0, 0x4F4, 0x4F8, 0x4FC, 0x500, 0x504, 0x508, 0x50C, 0x510, 0x514, 0x518, 0x51C, 0x520, 0x524, 0x528, 0x52C, 0x530, 0x534, 0x538, 0x53C, 0x540, 0x544, 0x548, 0x54C, 0x550, 0x554, 0x558, 0x55C, 0x560, 0x564, 0x568, 0x56C, 0x570, 0x574, 0x578, 0x57C, 0x580, 0x584, 0x588, 0x58C, 0x59C, 0x5A0, 0x5A4, 0x5A8, 0x5AC, 0x5B0, 0x5B4, 0x5B8, 0x5BC, 0x5C0, 0x5C4, 0x5C8, 0x5D8, 0x5DC, 0x5E0, 0x5E4, 0x5E8, 0x5EC, 0x5F0, 0x5F4, 0x5F8, 0x5FC, 0x600, 0x604, 0x608, 0x60C, 0x610, 0x614, 0x618, 0x61C, 0x620, 0x624, 0x628, 0x62C, 0x630, 0x634, 0x638, 0x63C, 0x640, 0x644, 0x648, 0x64C, 0x650, 0x654, 0x658, 0x65C, 0x660, 0x664, 0x668, 0x66C, 0x670, 0x674, 0x678, 0x67C, 0x680, 0x684, 0x688, 0x68C, 0x690, 0x694, 0x698, 0x69C, 0x6A0, 0x6A4, 0x6A8, 0x6AC, 0x6B0, 0x6B4, 0x6B8, 0x6C8, 0x6CC, 0x6D0, 0x6D4, 0x6D8, 0x6DC, 0x6E0, 0x6E4, 0x6E8, 0x6EC, 0x6F0, 0x6F4, 0x6F8, 0x6FC, 0x700, 0x704, 0x708, 0x70C, 0x710, 0x714, 0x718, 0x71C, 0x720, 0x724, 0x728, 0x72C, 0x730, 0x734, 0x738, 0x73C, 0x740, 0x744, 0x748, 0x74C, 0x750, 0x754, 0x758, 0x75C, 0x760, 0x764, 0x768, 0x76C, 0x770, 0x774, 0x778, 0x77C, 0x780, 0x784, 0x788, 0x78C, 0x790, 0x794, 0x798, 0x79C, 0x7A0, 0x7A4, 0x7A8, 0x7AC, 0x7B0, 0x7B4, 0x7B8, 0x7BC, 0x7C0, 0x7C4, 0x7C8, 0x7CC, 0x7D0, 0x7D4, 0x7D8, 0x7DC, 0x7E0, 0x7E4, 0x7E8, 0x7EC, 0x7F0, 0x7F4, 0x7F8, 0x7FC}},
    {194, {0x314, 0x318, 0x31C, 0x33C, 0x344, 0x37C, 0x380, 0x384}, {0x30E, 0x322}},  // +318, +344, +380 and its facing seen whole-step (QILIN_FIND_WHOLE)
    {476, {0xDC, 0xE0, 0xE4, 0xE8, 0xF0, 0x144, 0x14C, 0x150, 0x154, 0x158, 0x15C, 0x160, 0x164, 0x168, 0x16C, 0x170, 0x1E4, 0x1EC, 0x1F4, 0x1F8, 0x1FC, 0x204, 0x208, 0x20C, 0x250, 0x258, 0x260, 0x264, 0x268, 0x26C, 0x284, 0x28C, 0x294, 0x298, 0x29C, 0x2A0, 0x474, 0x47C, 0x480, 0x484, 0x488, 0x490, 0x4D0, 0x4D8, 0x52C, 0x534, 0x618, 0x61C, 0x620, 0x62C}},
};
std::atomic<uint64_t> g_objects_scaled{0};
bool g_stepped_on = false;  // QILIN_STEPPED: the stepped stores do the work of the entries that aren't exclusive
const KindFields* scaled_kind(uint32_t kind) {
    for (const KindFields& k : kScaledKinds)
        if (k.kind == kind) return g_stepped_on && !k.exclusive ? nullptr : &k;
    return nullptr;
}

// QILIN_WATCH_FIELDS=kind:offset,... (hex offsets): the first process of
// each kind has the word at that offset watched (QILIN_WATCH's log names
// the functions that write it).
std::vector<std::pair<uint32_t, uint32_t>> g_watch_fields;
void watch_fields(uint32_t process) {
    if (g_watch_fields.empty()) return;
    const uint32_t kind = rt::peek16(process + 8);
    for (auto it = g_watch_fields.begin(); it != g_watch_fields.end();)
        if (it->first == kind) {
            gx2::watch_address(process + it->second);
            rt::log("watch: process kind %u at %08X, its +%X", kind, process, it->second);
            it = g_watch_fields.erase(it);
        } else {
            ++it;
        }
}
bool g_tools_on = false;  // QILIN_ACTOR_FIELDS or QILIN_WATCH_FIELDS
bool tools_execute(rt::Cpu& c);
// A process's logic, and for a kind with a table its fields' change scaled.
void run_process(rt::Cpu& c) {
    const uint32_t process = rt::peek32(c.r[3] + 12);
    const KindFields* k = g_step < 1.0 && process >= 0x10000000 && rt::mapped(process, 0x2000) ? scaled_kind(rt::peek16(process + 8)) : nullptr;
    if (!k) {
        rt::call_original(c, kProcessExecute);
        return;
    }
    float was[256];
    uint16_t turned[64];
    const size_t n = std::min<size_t>(k->offsets.size(), 256), na = std::min<size_t>(k->angles.size(), 64);
    for (size_t i = 0; i < n; ++i) was[i] = peekf(process + k->offsets[i]);
    for (size_t i = 0; i < na; ++i) turned[i] = rt::peek16(process + k->angles[i]);
    g_object_scaled = k->exclusive;
    rt::call_original(c, kProcessExecute);
    g_object_scaled = false;
    const float t = static_cast<float>(g_step);
    for (size_t i = 0; i < n; ++i) {
        const uint32_t a = process + k->offsets[i];
        const float now = peekf(a);
        if (std::isfinite(now) && std::isfinite(was[i]) && now != was[i]) pokef(a, was[i] + (now - was[i]) * t);
    }
    for (size_t i = 0; i < na; ++i) {  // the angle's turn times s, the fraction kept
        const uint32_t a = process + k->angles[i];
        const int d = static_cast<int16_t>(static_cast<uint16_t>(rt::peek16(a) - turned[i]));
        if (d == 0) continue;
        double& part = g_angle_parts[a];
        const double want = d * g_step + part;
        const double whole = std::trunc(want);
        part = want - whole;
        rt::poke16(a, static_cast<uint16_t>(turned[i] + static_cast<int>(whole)));
    }
    ++g_objects_scaled;
}
bool process_execute(rt::Cpu& c) {
    if (g_whole_phase >= 1 && g_whole_phase <= kWholeFrames) {
        const uint32_t p = rt::peek32(c.r[3] + 12);
        if (p >= 0x10000000 && rt::mapped(p, 16)) g_whole_processes[p] = rt::peek16(p + 8);
    }
    if (g_tools_on) return tools_execute(c);
    run_process(c);
    return true;
}
// QILIN_LOG_FIELDS=kind:offset,offset,...@t[,n] (hex offsets, t seconds):
// from t seconds in, the first process of that kind seen has those fields'
// values logged after its logic, a line a frame for n frames (90 if not
// given; as floats and as words, with the frame's s and whether it is a
// tick): what a field is, a phase stepping
// on, a value set outright, or one following another.
uint32_t g_log_kind = 0, g_log_process = 0;
std::vector<uint32_t> g_log_offsets;
double g_log_from = 0;
int g_log_left = 90, g_log_total = 90;
uint32_t g_log_method = 0, g_log_argument = 0;  // fpcEx_Execute's method pair for the logged process
void log_fields(uint32_t process, double secs) {
    if (g_log_left <= 0 || secs < g_log_from || rt::peek16(process + 8) != g_log_kind) return;
    if (!g_log_process) g_log_process = process;
    if (process != g_log_process) return;
    if (g_log_left + 1 == g_log_total) {
        // The process's methods: the table at +0xA8, execute the third entry.
        const auto word = [](uint32_t a) { return rt::mapped(a, 4) ? rt::peek32(a) : 0u; };  // a non-actor's tables may not be there
        const uint32_t methods = word(process + 0xA8);
        rt::log("fields: kind %u at %08X: execute method %08X (argument %08X); its method table %08X: %08X %08X %08X %08X %08X", g_log_kind, process,
                g_log_method, g_log_argument, methods, word(methods), word(methods + 4), word(methods + 8), word(methods + 12), word(methods + 16));
        // The leaf process's execute calls the third entry of the table at
        // +0xBC (an actor's: fn_025D471C), and that the third entry of the
        // actor's own table at +0xF0: its own logic.
        const uint32_t own = word(process + 0xF0);
        rt::log("fields: kind %u: execute %08X, its own %08X (table %08X)", g_log_kind, word(word(process + 0xBC) + 8), word(own + 8), own);
    }
    --g_log_left;
    std::string out;
    for (const uint32_t o : g_log_offsets) {
        char item[64];
        std::snprintf(item, sizeof item, " +%X %.7g (%08X)", o, peekf(process + o), rt::peek32(process + o));
        out += item;
    }
    rt::log("fields: kind %u at %08X, s %.3f%s:%s", g_log_kind, process, g_step, g_tick ? " (tick)" : "", out.c_str());
}
bool tools_execute(rt::Cpu& c) {
    if (!g_watch_fields.empty()) {
        const uint32_t p = rt::peek32(c.r[3] + 12);
        if (p >= 0x10000000 && rt::mapped(p, 16)) watch_fields(p);
    }
    if (g_log_kind) {
        const uint32_t p = rt::peek32(c.r[3] + 12);
        if (p >= 0x10000000 && rt::mapped(p, 0x1000)) {
            if (p == g_log_process || (!g_log_process && rt::peek16(p + 8) == g_log_kind))
                g_log_method = rt::peek32(c.r[4]), g_log_argument = rt::peek32(c.r[4] + 4);
            run_process(c);
            log_fields(p, std::chrono::duration<double>(std::chrono::steady_clock::now() - g_actor_start).count());
            return true;
        }
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_actor_start).count();
    const bool on = secs >= g_actor_from && secs < g_actor_from + g_actor_for && !(g_frames > 0 && !g_tick && false);
    const uint32_t process = rt::peek32(c.r[3] + 12);
    if (!on || g_actor_logged || process < 0x10000000 || !rt::mapped(process, kWatchedBytes)) {
        if (secs >= g_actor_from + g_actor_for && !g_actor_logged && !g_field_stats.empty()) {
            g_actor_logged = true;
            std::string out;
            for (const auto& [key, f] : g_field_stats) {
                if (f.sum == 0) continue;
                char item[96];
                std::snprintf(item, sizeof item, "\n  kind %u +%X %s %.5f (%u frames of %u)", key.first, key.second, f.fp ? "f" : "i",
                              f.sum / g_kind_frames[key.first], f.frames, g_kind_frames[key.first]);
                out += item;
            }
            rt::log("actor fields (per frame, average |change|):%s", out.c_str());
        }
        run_process(c);
        return true;
    }
    const uint32_t kind = rt::peek16(process + 8);
    g_actor_kept.resize(kWatchedBytes / 4);
    for (uint32_t o = 0; o < kWatchedBytes; o += 4) g_actor_kept[o / 4] = rt::peek32(process + o);
    run_process(c);
    ++g_kind_frames[kind];
    for (uint32_t o = 0; o < kWatchedBytes; o += 4) {
        const uint32_t was = g_actor_kept[o / 4], now = rt::peek32(process + o);
        if (was == now) continue;
        FieldStat& f = g_field_stats[{kind, o}];
        const float a = std::bit_cast<float>(was), b = std::bit_cast<float>(now);
        const bool looks_fp = std::isfinite(a) && std::isfinite(b) && (std::abs(a) > 1e-6f || a == 0) && (std::abs(b) > 1e-6f || b == 0) &&
                              std::abs(a) < 1e7f && std::abs(b) < 1e7f;
        if (!looks_fp) f.fp = false;
        f.sum += looks_fp && f.fp ? std::abs(double(b) - double(a)) : std::abs(double(static_cast<int32_t>(now - was)));
        ++f.frames;
        if (!looks_fp)  // as two 16-bit values (angles): offset + 0x10000 and + 0x10002 in the log's keys
            for (uint32_t h = 0; h < 2; ++h) {
                const int d = static_cast<int16_t>(static_cast<uint16_t>((now >> (16 - 16 * h)) - (was >> (16 - 16 * h))));
                if (d == 0) continue;
                FieldStat& g = g_field_stats[{kind, 0x10000 + o + 2 * h}];
                g.fp = false;
                g.sum += std::abs(double(d));
                ++g.frames;
            }
    }
    return true;
}

// QILIN_LINK_FIELDS=t: from t seconds in, for three frames, every word of
// Link's object (the game's state +0x5804, 0x6000 bytes) the frame's logic
// changed: to compare a run at 30 with one at a higher rate, field by field.
std::vector<uint32_t> g_link_kept;
uint32_t g_link_at = 0;
int g_link_logged = 0;
bool link_fields_due() {
    static const double at = [] {
        const char* e = std::getenv("QILIN_LINK_FIELDS");
        return e && *e ? std::strtod(e, nullptr) : 0.0;
    }();
    static const auto start = std::chrono::steady_clock::now();
    return at > 0 && g_link_logged < 3 && std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() >= at;
}
void link_fields_before(rt::Cpu& c) {
    if (!link_fields_due()) return;
    const uint32_t r3 = c.r[3];
    rt::call(c, 0x025200D8);
    g_link_at = rt::peek32(c.r[3] + 0x5804);
    c.r[3] = r3;
    g_link_kept.clear();
    if (g_link_at < 0x10000000 || !rt::mapped(g_link_at, 0x6000)) return;
    for (uint32_t o = 0; o < 0x6000; o += 4) g_link_kept.push_back(rt::peek32(g_link_at + o));
}
void link_fields_after() {
    if (g_link_kept.empty()) return;
    std::string out;
    for (uint32_t o = 0; o < 0x6000; o += 4) {
        const uint32_t was = g_link_kept[o / 4], now = rt::peek32(g_link_at + o);
        if (was == now) continue;
        char item[96];
        std::snprintf(item, sizeof item, " %X:%08X>%08X(%g>%g)", o, was, now, double(std::bit_cast<float>(was)), double(std::bit_cast<float>(now)));
        out += item;
    }
    rt::log("link fields frame %llu (s %.3f):%s", static_cast<unsigned long long>(g_frames.load()), g_step, out.c_str());
    g_link_kept.clear();
    ++g_link_logged;
}
bool measure_only(rt::Cpu& c) {  // at 30: the step as it is, measured
    link_fields_before(c);
    rt::call_original(c, kGameStep);
    link_fields_after();
    const uint32_t result = c.r[3];
    measure(c);
    c.r[3] = result;
    return true;
}

// ---------------------------------------------------------------- stepped stores

// The general case (QILIN_STEPPED, with a frame rate): the recompiler finds
// every place the game loads a value, adds to it or scales it, and stores it
// back (recomp's accumulate.hpp), and in the code of the game's processes
// the lifted code passes each such store through here. Whether one is a
// step's worth (a position by its speed, a phase by its rate, a timer by
// one) or an event (an impulse, a count of something) the code doesn't say,
// so it is told by what happens: an address updated the frame before and
// still holding what was stored then is being moved on continuously, and
// gets the frame's share (a float the change times s; a 16-bit value the
// same, the fraction kept; a count by one only on ticks); anything else (the
// first update after a while, a value something else has set since) is an
// event and stored as the game made it. A count updated twice in a frame (a
// depth, a reference: up and down again) is never a timer and is left be.
// Not while a process scaled by its fields runs (it is scaled after), and
// not for the kinds done by hand.
struct Stepped {
    uint64_t frame = 0;       // the last frame it was updated
    uint32_t value = 0;       // what was stored then
    double part = 0;          // a 16-bit value's fraction owed
    uint8_t updates = 0;      // in that frame
    bool continuous = false;  // that update was a step's share
    bool plain = false;       // a count that isn't a timer
};
thread_local std::unordered_map<uint32_t, Stepped> t_stepped;
thread_local bool t_game_thread = false;  // the thread the game's logic runs on
std::vector<bool> g_stepped_skip;         // by kind: done by hand
std::atomic<uint64_t> g_stepped_shares{0}, g_stepped_events{0};
bool g_stepped_log = false;                               // QILIN_STEPPED_LOG: which kinds' code, every five seconds
thread_local std::map<uint32_t, uint64_t> t_stepped_by_kind;  // shares given, by the code's kind
// Why a store was taken for an event, counted (QILIN_STEPPED_LOG): never
// seen, not updated the frame before, holding another value than was stored
// (something else wrote it), following an event in the same frame, a count
// that isn't a timer; and by kind, those whose value something else wrote.
enum StepReason { kNew, kGap, kWritten, kChained, kPlain, kReasons };
thread_local uint64_t t_step_reasons[kReasons] = {};
thread_local std::map<uint32_t, uint64_t> t_written_by_kind;

// Is anything to be done for this code now?
bool stepped_now(uint32_t code) {
    if (g_step >= 1.0 || g_object_scaled || g_by_hand || !t_game_thread) return false;
    const uint32_t kind = code >> 4;
    return !(kind < g_stepped_skip.size() && g_stepped_skip[kind]);
}
// What to store at a, which held `old`, where the game made `made` (both of
// the value's width).
uint32_t stepped_value(uint32_t a, uint32_t old, uint32_t made, uint32_t code) {
    const uint32_t what = code & 15, kind = code >> 4;
    Stepped& e = t_stepped[a];
    const uint64_t frame = g_frames;
    const bool same_frame = e.frame == frame;
    const bool continuous = e.frame != 0 && e.value == old && (e.frame + 1 == frame || (same_frame && e.continuous));
    uint32_t out = made;
    switch (what) {
    case rt::kSteppedFloat:
        if (continuous) {
            const float was = std::bit_cast<float>(old), now = std::bit_cast<float>(made);
            if (std::isfinite(was) && std::isfinite(now)) out = std::bit_cast<uint32_t>(was + (now - was) * static_cast<float>(g_step));
        }
        break;
    case rt::kSteppedHalf:
        if (continuous) {
            const int d = static_cast<int16_t>(static_cast<uint16_t>(made - old));
            const double want = d * g_step + e.part;
            const double whole = std::trunc(want);
            e.part = want - whole;
            out = static_cast<uint16_t>(old + static_cast<uint32_t>(static_cast<int>(whole)));
        } else {
            e.part = 0;
        }
        break;
    default:  // a count by one
        e.updates = same_frame ? static_cast<uint8_t>(std::min(e.updates + 1, 2)) : uint8_t{1};
        if (e.updates > 1) e.plain = true;
        if (continuous && !e.plain && !g_tick) out = old;
        break;
    }
    if (g_stepped_log) {
        if (continuous && !(what >= rt::kSteppedCount16 && e.plain)) {
            ++t_stepped_by_kind[kind];
        } else {
            const StepReason why = continuous ? kPlain : e.frame == 0 ? kNew : e.value != old ? kWritten : same_frame ? kChained : kGap;
            ++t_step_reasons[why];
            if (why == kWritten) ++t_written_by_kind[kind];
        }
    }
    e.frame = frame, e.value = out, e.continuous = continuous;
    ++(continuous ? g_stepped_shares : g_stepped_events);
    return out;
}
uint32_t stepped_store(rt::Cpu&, uint32_t a, uint32_t v, uint32_t code) {
    if (!stepped_now(code)) return v;
    const uint32_t what = code & 15;
    const bool wide = what == rt::kSteppedFloat || what == rt::kSteppedCount32, half = what == rt::kSteppedHalf || what == rt::kSteppedCount16;
    const uint32_t mask = wide ? 0xFFFFFFFFu : half ? 0xFFFFu : 0xFFu;
    const uint32_t old = wide ? rt::peek32(a) : half ? rt::peek16(a) : rt::peek8(a);
    const uint32_t made = v & mask;
    if (old == made) return v;
    return (v & ~mask) | stepped_value(a, old, made, code);
}
// Floats stored some other way (a paired-single store, a vector helper
// working in place): each of the n at a, which held `held`, as above.
void stepped_fix(rt::Cpu&, uint32_t a, const uint32_t* held, uint32_t n, uint32_t code) {
    if (!stepped_now(code)) return;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t at = a + 4 * i, made = rt::peek32(at);
        if (made == held[i]) continue;
        const uint32_t out = stepped_value(at, held[i], made, code);
        if (out != made) rt::poke32(at, out);
    }
}

bool game_step(rt::Cpu& c) {
    t_game_thread = true;
    const auto now = std::chrono::steady_clock::now();
    g_step = g_last_frame == std::chrono::steady_clock::time_point{}
                 ? 1.0
                 : std::min(1.0, std::chrono::duration<double>(now - g_last_frame).count() * 30.0);
    g_last_frame = now;
    static const auto started = now;
    const double since_start = std::chrono::duration<double>(now - started).count();
    if (g_step < 1.0) g_step = whole_step(since_start, g_step);
    ++g_frames;
    g_tick_time += g_step;
    g_tick = g_tick_time >= 1.0 - 1e-9;
    if (g_tick) g_tick_time -= 1.0;
    if (g_frames % 3000 == 0) {
        g_turns.clear();
        g_angle_parts.clear();
        std::erase_if(t_stepped, [](const auto& item) { return item.second.frame + 600 < g_frames; });  // objects long gone
    }
    static auto report = now;
    static uint64_t frames_was = 0;
    if (now - report >= std::chrono::seconds(5)) {
        const double secs = std::chrono::duration<double>(now - report).count();
        const double frames = double(std::max<uint64_t>(1, g_frames - frames_was));
        rt::log("frame rate: %.1f frames a second, the game's logic on each at %.3f of a 30 Hz step; a frame: %.0f animations, %.0f particles, %.0f actor moves, %.0f eases",
                double(g_frames - frames_was) / secs, g_step, double(g_animations.exchange(0)) / frames, double(g_particles.exchange(0)) / frames,
                double(g_moves.exchange(0)) / frames, double(g_eases.exchange(0)) / frames);
        if (g_stepped_on)
            rt::log("frame rate: stepped stores, a frame: %.0f given the frame's share, %.0f stored as made", double(g_stepped_shares.exchange(0)) / frames,
                    double(g_stepped_events.exchange(0)) / frames);
        if (g_stepped_log) {
            std::string kinds;
            for (const auto& [kind, n] : t_stepped_by_kind) {
                char item[32];
                std::snprintf(item, sizeof item, " %u:%.1f", kind, double(n) / frames);
                kinds += item;
            }
            rt::log("frame rate: shares a frame by the code's kind (65535: shared):%s", kinds.c_str());
            t_stepped_by_kind.clear();
            std::string written;
            for (const auto& [kind, n] : t_written_by_kind) {
                char item[32];
                std::snprintf(item, sizeof item, " %u:%.1f", kind, double(n) / frames);
                written += item;
            }
            rt::log("frame rate: events a frame: %.1f new, %.1f after a gap, %.1f written by something else, %.1f after an event in the frame, %.1f counts that aren't timers; written by something else, by kind:%s",
                    double(t_step_reasons[kNew]) / frames, double(t_step_reasons[kGap]) / frames, double(t_step_reasons[kWritten]) / frames,
                    double(t_step_reasons[kChained]) / frames, double(t_step_reasons[kPlain]) / frames, written.c_str());
            for (uint64_t& n : t_step_reasons) n = 0;
            t_written_by_kind.clear();
        }
        report = now, frames_was = g_frames;
        const std::lock_guard g(g_rates_mutex);
        if (g_rates.size() > 100000) g_rates.clear();  // controllers long gone
    }
    static bool found_once = false;
    static const double find_seconds = [] {
        const char* e = std::getenv("QILIN_FIND_BETWEEN_SECONDS");
        return e && *e ? std::strtod(e, nullptr) : 0.0;
    }();
    const bool due = (find_between_at() && g_frames >= find_between_at()) ||
                     (find_seconds > 0 && std::chrono::duration<double>(now - started).count() >= find_seconds);
    const bool finding = due && !g_tick && !found_once;
    if (finding) keep_memory(), found_once = true;
    else if (g_step < 1.0) find_whole(since_start, g_step);
    uint32_t counted[std::size(kStepCounters)];
    for (size_t i = 0; i < std::size(kStepCounters); ++i) counted[i] = rt::peek32(kStepCounters[i]);
    link_fields_before(c);
    const float day_was = peekf(kTimeOfDay);
    rt::call_original(c, kGameStep);
    link_fields_after();
    {
        const float day = peekf(kTimeOfDay);
        if (std::isfinite(day) && std::isfinite(day_was) && day != day_was && std::abs(day - day_was) < 5.0f)
            pokef(kTimeOfDay, day_was + (day - day_was) * static_cast<float>(g_step));
    }
    if (!g_tick)
        for (size_t i = 0; i < std::size(kStepCounters); ++i) rt::poke32(kStepCounters[i], counted[i]);
    if (finding) compare_memory("one frame's logic (not a tick)");
    if (g_measuring) {
        const uint32_t result = c.r[3];
        measure(c);
        c.r[3] = result;
    }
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
    if (const char* e = std::getenv("QILIN_MEASURE"); e && *e && *e != '0') g_measuring = true;
    bool stepped = false;
    if (const char* e = std::getenv("QILIN_FRAME_RATE"); e && *e) {
        const unsigned rate = static_cast<unsigned>(std::strtoul(e, nullptr, 10));
        if (rate > 30 && rate <= 480) {
            rt::override_function(kGameStep, &game_step);
            stepped = true;
            rt::override_function(kFrameCtrlUpdate, &frame_ctrl_update);
            rt::override_function(kAgeStep, &age_step);
            rt::override_function(kVelocityStep, &velocity_step);
            rt::override_function(kPositionStep, &position_step);
            rt::override_function(kProcesses, &processes<kProcesses>);
            rt::override_function(kChildProcesses, &processes<kChildProcesses>);
            rt::override_function(kEmitterCalc, &emitter_calc);
            rt::override_function(kCounter, &counter);
            rt::override_function(kCalcSpeed, &calc_speed);
            rt::override_function(kPosMoveF, &pos_move_f);
            rt::override_function(kAddCalc2, &add_calc2);
            rt::override_function(kAddCalc0, &add_calc0);
            rt::override_function(kAddCalc, &add_calc);
            rt::override_function(kChaseF, &chase_f);
            rt::override_function(kAddCalcAngleS2, &add_calc_angle_s2);
            rt::override_function(kAddCalcAngleS, &add_calc_angle_s);
            timers_all(std::make_index_sequence<std::size(kTimers)>{});
            rt::override_function(kClouds, &clouds);
            // QILIN_STEPPED_LINK (with QILIN_STEPPED): Link by the stepped stores too, his move step as the game wrote it.
            const char* link_env = std::getenv("QILIN_STEPPED_LINK");
            const bool link_stepped = link_env && *link_env && *link_env != '0';
            if (!link_stepped) rt::override_function(kLinkMove, &link_move);
            rt::override_function(kSwimMeter, &swim_meter);
            if (const char* on = std::getenv("QILIN_STEPPED"); on && *on && *on != '0') {
                g_stepped_on = true;
                // Done by hand: Link (168: his move step, his height).
                g_stepped_skip.assign(0x10000, false);
                g_stepped_log = std::getenv("QILIN_STEPPED_LOG") != nullptr;
                g_stepped_skip[168] = !link_stepped;
                if (const char* skip = std::getenv("QILIN_STEPPED_SKIP"))  // more kinds to leave be: n,n,...
                    for (const char* p = skip; *p;) {
                        char* end = nullptr;
                        const unsigned long k = std::strtoul(p, &end, 10);
                        if (end == p) break;
                        if (k < g_stepped_skip.size()) g_stepped_skip[k] = true;
                        p = *end == ',' ? end + 1 : end;
                    }
                rt::g_stepped_store = &stepped_store;
                rt::g_stepped_fix = &stepped_fix;
            }
            rt::log("frame rate: %u frames a second; the game's logic on every frame, scaled to its time%s", rate,
                    g_stepped_on ? "; stepped stores given their share (QILIN_STEPPED)" : "");
        }
    }
    if (g_measuring && !stepped) rt::override_function(kGameStep, &measure_only);
    if (const char* e = std::getenv("QILIN_WATCH_FIELDS"); e && *e) {
        for (const char* p = e; *p;) {
            char* end = nullptr;
            const unsigned long kind = std::strtoul(p, &end, 10);
            if (*end != ':') break;
            const unsigned long off = std::strtoul(end + 1, &end, 16);
            g_watch_fields.emplace_back(static_cast<uint32_t>(kind), static_cast<uint32_t>(off));
            p = *end == ',' ? end + 1 : end;
        }
    }
    if (const char* e = std::getenv("QILIN_FIND_WHOLE"); e && *e) g_whole_from = std::strtod(e, nullptr);
    if (const char* e = std::getenv("QILIN_LOG_FIELDS"); e && *e) {
        char* end = nullptr;
        g_log_kind = static_cast<uint32_t>(std::strtoul(e, &end, 10));
        while (*end == ':' || *end == ',') {
            g_log_offsets.push_back(static_cast<uint32_t>(std::strtoul(end + 1, &end, 16)));
        }
        if (*end == '@') g_log_from = std::strtod(end + 1, &end);
        if (*end == ',') g_log_left = static_cast<int>(std::strtol(end + 1, &end, 10));
        g_log_total = g_log_left;
        if (g_log_offsets.empty()) rt::fatal(nullptr, "QILIN_LOG_FIELDS is kind:offset,offset,...@seconds, not %s", e);
    }
    const char* actor_fields = std::getenv("QILIN_ACTOR_FIELDS");
    if (actor_fields && *actor_fields) {  // t[,seconds]
        char* end = nullptr;
        g_actor_from = std::strtod(actor_fields, &end);
        if (end && *end == ',') g_actor_for = std::strtod(end + 1, nullptr);
    }
    else g_actor_from = 1e9;  // never
    g_actor_start = std::chrono::steady_clock::now();
    g_tools_on = (actor_fields && *actor_fields) || !g_watch_fields.empty() || g_log_kind;
    if (g_tools_on || stepped) rt::override_function(kProcessExecute, &process_execute);
}

}  // namespace windwaker
