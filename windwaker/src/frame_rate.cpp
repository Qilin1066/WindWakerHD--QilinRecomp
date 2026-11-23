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
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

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
        rt::log("frame rate: %.1f game steps a second (30 is the game's speed), %.1f frames a second", double(g_whole - whole_was) / secs,
                double(g_whole + g_between - whole_was - between_was) / secs);
        report = now, whole_was = g_whole, between_was = g_between;
    }
    g_game_time += g_step;
    if (g_game_time >= 1.0 - 1e-9) {
        g_game_time -= 1.0;
        ++g_whole;
        rt::call_original(c, kGameStep);
        return true;
    }
    ++g_between;
    // The draw half alone. Registers the step's caller relies on are the
    // ones the guest's calling convention keeps (r1, r13-r31, f14-f31): the
    // functions called keep them themselves.
    rt::call(c, kMtxInit);
    c.r[3] = kDrawIterator;
    c.r[4] = kDrawIteratorArg;
    rt::call(c, kDrawHandler);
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
        if (rate >= 30 && rate <= 240 && rate % 15 == 0 && rate != 30) {
            rt::override_function(kGameStep, &game_step);
            rt::log("frame rate: %u frames a second; the game's steps by the clock", rate);
        }
    }
}

}  // namespace windwaker
