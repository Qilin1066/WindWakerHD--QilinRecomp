// GX2, the Wii U's graphics library: what a game draws with.
//
// The plan (docs/graphics.md): GX2 is provided at its API, each call turned
// into the renderer's own commands on Vulkan 1.3, with the game's shaders
// translated at build time. This file has the first part: initialisation,
// the television's and the GamePad's scan buffers, the swap and its pacing
// (60 swaps a second at most, as the console's display), the GPU's clocks,
// the drawing calls recorded (with display lists), counted and logged, and
// of those, the clears carried out and shown (not yet the draws). A call that isn't in either part stops the program,
// naming it, as every import nothing provides does.
//
// Names, enum values and structure layouts are from wut's headers (zlib licence).
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cafe.hpp"
#include "gx2.hpp"
#include "kernel.hpp"
#include "qilin/rt/profile.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#include "qilin/rt/system.hpp"

namespace windwaker {

using namespace qilin;

namespace {

// ---------------------------------------------------------------- state

struct ScanBuffer {
    uint32_t address = 0, size = 0, mode = 0, format = 0, buffering = 0;
    bool enabled = false;
    uint32_t scale_x = 0, scale_y = 0;
};

std::mutex g_mutex;
bool g_initialised = false;
int g_main_core = -1;
uint32_t g_command_base = 0, g_command_size = 0;  // the command buffer pool the program gave GX2Init
ScanBuffer g_tv, g_drc;
uint32_t g_swap_interval = 1;
std::atomic<uint32_t> g_swaps{0}, g_flips{0};
std::atomic<uint64_t> g_gpu_clock{0};  // sample_gpu_cycle's: the last swap's time, a tick on per sample
std::atomic<uint64_t> g_last_flip{0}, g_last_vsync{0};
kernel::Clock::time_point g_vsync_epoch{};  // refresh 0 (GX2Init); refreshes every 1/60 s from it
int64_t g_flip_refresh = -1;                // the refresh the last swap was shown at

// ---------------------------------------------------------------- sizes

struct Dims {
    uint32_t w, h;
};
// GX2TVRenderMode: 1 480p 4:3, 2 480p 16:9, 3 720p, 5 1080p (4 is unused).
std::optional<Dims> tv_dims(uint32_t mode) {
    switch (mode) {
    case 1: return Dims{640, 480};
    case 2: return Dims{854, 480};
    case 3: return Dims{1280, 720};
    case 5: return Dims{1920, 1080};
    default: return std::nullopt;
    }
}
uint32_t bytes_per_pixel(rt::Cpu& c, uint32_t format, const char* call) {
    switch (format) {
    case 0x01A: case 0x41A: case 0x019: return 4;  // R8G8B8A8 (UNORM, SRGB), R10G10B10A2
    default: rt::fatal(&c, "%s with scan buffer format %03X, which isn't handled yet", call, format);
    }
}
uint32_t buffers(rt::Cpu& c, uint32_t mode, const char* call) {
    if (mode < 1 || mode > 3) rt::fatal(&c, "%s with buffering mode %u, which isn't one", call, mode);
    return mode;  // single 1, double 2, triple 3
}

// ---------------------------------------------------------------- initialisation

// void GX2Init(uint32_t* attributes): (attribute, value) pairs, ended by 0.
void GX2Init(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    if (g_initialised) rt::fatal(&c, "GX2Init twice");
    for (uint32_t at = c.r[3]; at;) {
        const uint32_t attribute = rt::peek32(at);
        if (attribute == 0) break;
        const uint32_t value = rt::peek32(at + 4);
        switch (attribute) {
        case 1: g_command_base = value; break;  // GX2_INIT_CMD_BUF_BASE
        case 2: g_command_size = value; break;  // GX2_INIT_CMD_BUF_POOL_SIZE
        case 7: case 8: case 9: case 10: case 11: break;  // argc, argv, profiling, toss stage, the I/O thread's stack: nothing here
        default: rt::fatal(&c, "GX2Init with attribute %u, which isn't known", attribute);
        }
        at += 8;
    }
    g_main_core = kernel::core_of(kernel::current());
    g_initialised = true;
    g_vsync_epoch = kernel::Clock::now();
    rt::log("GX2: initialised on core %d (command buffer pool %08X, %u bytes)", g_main_core, g_command_base, g_command_size);
}
void GX2Shutdown(rt::Cpu&) {
    const std::lock_guard g(g_mutex);
    g_initialised = false;
}
// The commands run as they're given: nothing waits in a queue.
void GX2Flush(rt::Cpu&) {}
void gpu_wait_idle();
std::atomic<uint64_t> g_wait_ns_drawdone{0}, g_wait_ns_handover{0}, g_wait_ns_vsync{0}, g_wait_ns_swap{0};  // the game's waits for the renderer, logged each second
void GX2DrawDone(rt::Cpu& c) {  // the frame handed over is drawn
    const auto start = std::chrono::steady_clock::now();
    kernel::outside([](void*) { gpu_wait_idle(); }, nullptr);
    g_wait_ns_drawdone += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    c.r[3] = 1;
}

// uint32_t GX2TempGetGPUVersion(void): the Wii U's GPU (Latte) is version 2.
void GX2TempGetGPUVersion(rt::Cpu& c) { c.r[3] = 2; }

// ---------------------------------------------------------------- scan buffers

// void GX2CalcTVSize(GX2TVRenderMode, GX2SurfaceFormat, GX2BufferingMode, uint32_t* size, uint32_t* scaleNeeded)
void GX2CalcTVSize(rt::Cpu& c) {
    const auto d = tv_dims(c.r[3]);
    if (!d) rt::fatal(&c, "GX2CalcTVSize with render mode %u, which isn't one", c.r[3]);
    const uint32_t size = d->w * d->h * bytes_per_pixel(c, c.r[4], "GX2CalcTVSize") * buffers(c, c.r[5], "GX2CalcTVSize");
    if (c.r[6]) rt::poke32(c.r[6], size);
    if (c.r[7]) rt::poke32(c.r[7], 0);
}
// void GX2CalcDRCSize(GX2DrcRenderMode, GX2SurfaceFormat, GX2BufferingMode, uint32_t* size, uint32_t* unk)
void GX2CalcDRCSize(rt::Cpu& c) {
    if (c.r[3] != 1 && c.r[3] != 2) rt::fatal(&c, "GX2CalcDRCSize with render mode %u, which isn't one", c.r[3]);
    const uint32_t size = 854 * 480 * bytes_per_pixel(c, c.r[4], "GX2CalcDRCSize") * buffers(c, c.r[5], "GX2CalcDRCSize");
    if (c.r[6]) rt::poke32(c.r[6], size);
    if (c.r[7]) rt::poke32(c.r[7], 0);
}
// void GX2SetTVBuffer(void*, uint32_t size, GX2TVRenderMode, GX2SurfaceFormat, GX2BufferingMode), and DRC's.
void set_scan_buffer(rt::Cpu& c, ScanBuffer& s, const char* call) {
    if (!rt::mapped(c.r[3], c.r[4])) rt::fatal(&c, "%s with %u bytes at %08X, which isn't all memory", call, c.r[4], c.r[3]);
    const std::lock_guard g(g_mutex);
    s.address = c.r[3], s.size = c.r[4], s.mode = c.r[5], s.format = c.r[6], s.buffering = c.r[7];
}
void GX2SetTVBuffer(rt::Cpu& c) {
    if (!tv_dims(c.r[5])) rt::fatal(&c, "GX2SetTVBuffer with render mode %u, which isn't one", c.r[5]);
    set_scan_buffer(c, g_tv, "GX2SetTVBuffer");
    rt::log("GX2: the television's picture %ux%u (mode %u), format %03X, %u buffers", tv_dims(c.r[5])->w, tv_dims(c.r[5])->h,
            c.r[5], c.r[6], c.r[7]);
}
void GX2SetDRCBuffer(rt::Cpu& c) {
    set_scan_buffer(c, g_drc, "GX2SetDRCBuffer");
    rt::log("GX2: the GamePad's picture 854x480, format %03X, %u buffers", c.r[6], c.r[7]);
}
void GX2SetTVEnable(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    g_tv.enabled = c.r[3] != 0;
}
void GX2SetDRCEnable(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    g_drc.enabled = c.r[3] != 0;
}
void GX2SetTVScale(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    g_tv.scale_x = c.r[3], g_tv.scale_y = c.r[4];
}
void GX2SetDRCScale(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    g_drc.scale_x = c.r[3], g_drc.scale_y = c.r[4];
}

// ---------------------------------------------------------------- swapping and pacing

// QILIN_SWAP_INTERVAL=n: the game's own (two for this game) overridden, for
// finding out how its logic keeps time.
uint32_t refresh_ticks();
void GX2SetSwapInterval(rt::Cpu& c) {
    static const uint32_t forced = [] {
        const char* e = std::getenv("QILIN_SWAP_INTERVAL");
        return e && *e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 10)) : 0u;
    }();
    g_swap_interval = (forced ? forced : std::max<uint32_t>(c.r[3], 1)) * refresh_ticks();
    if (forced) rt::log("GX2: swap interval %u (the game asked for %u)", forced, c.r[3]);
}

// The display's refreshes, at 60 Hz from GX2Init: the number of the one
// at or before `t`, and when refresh `n` happens. QILIN_FRAME_RATE=n (a
// frames a second, 30 to 480: the game keeps its speed by the clock, so any
// rate works): the game (swapping every second refresh) paced
// to n frames a second, with the refreshes counted in eighths
// (refresh_ticks; the swap interval scaled to match), so a frame that comes
// late is shown within a sixteenth of a frame, not at the next refresh.
// The game's logic keeps its speed by the clock (frame_rate.cpp).
// QILIN_FRAME_RATE=n: a frame's time, 1/n seconds (0 without it).
double frame_rate_period() {
    static const double period = [] {
        const char* e = std::getenv("QILIN_FRAME_RATE");
        return e && *e ? 1.0 / std::strtod(e, nullptr) : 0.0;
    }();
    return period;
}
uint32_t refresh_ticks() {
    static const uint32_t ticks = [] {
        const char* e = std::getenv("QILIN_FRAME_RATE");
        return e && *e ? 8u : 1u;
    }();
    return ticks;
}
kernel::Clock::duration refresh_period() {
    static const kernel::Clock::duration period = [] {
        double hz = 60.0;
        if (const char* e = std::getenv("QILIN_FRAME_RATE"); e && *e) {
            const unsigned n = static_cast<unsigned>(std::strtoul(e, nullptr, 10));
            if (n < 30 || n > 480) rt::fatal(nullptr, "QILIN_FRAME_RATE=%s: 30 to 480 frames a second", e);
            hz = 2.0 * n * refresh_ticks();
            rt::log("GX2: paced to %u frames a second", n);
        }
        return std::chrono::duration_cast<kernel::Clock::duration>(std::chrono::duration<double>(1.0 / hz));
    }();
    return period;
}
int64_t refresh_at(kernel::Clock::time_point t) { return (t - g_vsync_epoch) / refresh_period(); }
kernel::Clock::time_point refresh_time(int64_t n) { return g_vsync_epoch + refresh_period() * n; }

// Swaps and flips as the console has them: a swap is queued, not waited
// for, and flipped onto the screen at the first refresh at least the swap
// interval after the last flip (two refreshes for a 30 frames a second
// game); GX2GetSwapStatus counts the flips done by now. The game paces
// itself on that (after a swap it waits for refreshes until the flips catch
// up with the swaps). A swap waits only when two are already queued, as the
// console's two scan buffers allow.
std::deque<int64_t> g_queued_flips;  // the refreshes queued swaps flip at (under g_mutex)

// The flips due by now (under g_mutex).
void catch_up_flips(kernel::Clock::time_point now) {
    while (!g_queued_flips.empty() && refresh_time(g_queued_flips.front()) <= now) {
        const auto late = std::chrono::duration_cast<std::chrono::nanoseconds>(now - refresh_time(g_queued_flips.front())).count();
        g_queued_flips.pop_front();
        ++g_flips;
        g_last_flip = calendar_ticks() - static_cast<uint64_t>(late) * kTimerHz / 1'000'000'000;
    }
}

// void GX2WaitForVsync(void): until the display's next refresh.
void GX2WaitForVsync(rt::Cpu&) {
    kernel::Clock::time_point next;
    {
        const std::lock_guard g(g_mutex);
        next = refresh_time(refresh_at(kernel::Clock::now()) + 1);
    }
    const auto waited_from = kernel::Clock::now();
    kernel::sleep_until(next);
    g_wait_ns_vsync += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(kernel::Clock::now() - waited_from).count());
    const std::lock_guard g(g_mutex);
    catch_up_flips(kernel::Clock::now());
    g_last_vsync = calendar_ticks();
}

// void GX2SwapScanBuffers(void): the scan buffers go to the screens (above).
void end_frame();
void GX2SwapScanBuffers(rt::Cpu&) {
    const auto began = kernel::Clock::now();
    end_frame();
    {  // the GPU's clock to now (the frame is carried out here), never back
        const uint64_t now = system_ticks();
        uint64_t was = g_gpu_clock.load();
        while (was < now && !g_gpu_clock.compare_exchange_weak(was, now)) {}
    }
    if (const double period = frame_rate_period(); period > 0) {
        // QILIN_FRAME_RATE: the swap waits (once, precisely) until a frame's
        // time after the last flip, then flips there and then; the game's own
        // wait for the flip (GX2WaitForVsync until GX2GetSwapStatus's flips
        // catch up) finds it done. Its logic keeps time by the clock, so
        // there's nothing to pace to the refreshes.
        static kernel::Clock::time_point last{};
        const auto due = last + std::chrono::duration_cast<kernel::Clock::duration>(std::chrono::duration<double>(period));
        if (kernel::Clock::now() < due) {
            const auto waited_from = kernel::Clock::now();
            kernel::sleep_until(due);
            g_wait_ns_swap += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(kernel::Clock::now() - waited_from).count());
        }
        last = std::max(due, kernel::Clock::now() - std::chrono::duration_cast<kernel::Clock::duration>(std::chrono::duration<double>(period)));
        const std::lock_guard g(g_mutex);
        catch_up_flips(kernel::Clock::now());
        ++g_swaps;
        ++g_flips;
        g_last_flip = calendar_ticks();
    } else
    for (;;) {  // both scan buffers queued: until the first flips
        kernel::Clock::time_point until;
        {
            const std::lock_guard g(g_mutex);
            catch_up_flips(kernel::Clock::now());
            if (g_queued_flips.size() < 2) {
                const int64_t now = refresh_at(kernel::Clock::now());
                g_flip_refresh = g_flip_refresh < 0 ? now + 1 : std::max(now + 1, g_flip_refresh + int64_t{g_swap_interval});
                g_queued_flips.push_back(g_flip_refresh);
                ++g_swaps;
                break;
            }
            until = refresh_time(g_queued_flips.front());
        }
        const auto waited_from = kernel::Clock::now();
        kernel::sleep_until(until);
        g_wait_ns_swap += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(kernel::Clock::now() - waited_from).count());
    }
    {  // every 300 swaps: their rate, and how long the game took between them
        static auto since = kernel::Clock::now();
        static double busy_ms = 0;
        static auto last_end = kernel::Clock::now();
        busy_ms += std::chrono::duration<double, std::milli>(began - last_end).count();
        last_end = kernel::Clock::now();
        if (g_swaps % 300 == 0) {
            const double secs = std::chrono::duration<double>(last_end - since).count();
            rt::log("GX2: %.1f swaps a second; %.1f ms a frame between swaps on average", 300.0 / secs, busy_ms / 300.0);
            since = last_end, busy_ms = 0;
        }
    }
}

// void GX2GetSwapStatus(uint32_t* swaps, uint32_t* flips, OSTime* lastFlip, OSTime* lastVsync)
void GX2GetSwapStatus(rt::Cpu& c) {
    auto put64 = [](uint32_t a, uint64_t v) {
        if (!a) return;
        rt::poke32(a, static_cast<uint32_t>(v >> 32));
        rt::poke32(a + 4, static_cast<uint32_t>(v));
    };
    const std::lock_guard g(g_mutex);
    catch_up_flips(kernel::Clock::now());
    if (c.r[3]) rt::poke32(c.r[3], g_swaps);
    if (c.r[4]) rt::poke32(c.r[4], g_flips);
    put64(c.r[5], g_last_flip);
    put64(c.r[6], g_last_vsync);
}

// ---------------------------------------------------------------- the GPU's clock

// void GX2SampleTopGPUCycle(uint64_t*), GX2SampleBottomGPUCycle(uint64_t*):
// when the GPU reaches the command. The renderer carries a frame's
// commands out at the swap, all at once, so the GPU's clock here is the
// time of the last swap, a tick on for each sample (it never goes back):
// a frame's GPU work takes no time, as on a GPU far faster than the
// console's. Sampled when recorded, as it was, the "GPU time" was the CPU's
// time to build the frame, and the game's dynamic resolution
// (fn_0272AA80: from 1920x1080 down to 1280x720 when a frame's GPU time
// passes its limit) took a slow CPU for a slow GPU and stayed at 720p.
// In the CPU's ticks, which GX2GPUTimeToCPUTime gives back as they are.
void sample_gpu_cycle(rt::Cpu& c) {
    uint64_t t = g_gpu_clock.load(std::memory_order_relaxed);
    if (t == 0) g_gpu_clock.store(t = system_ticks());
    t = g_gpu_clock.fetch_add(1) + 1;
    rt::poke32(c.r[3], static_cast<uint32_t>(t >> 32));
    rt::poke32(c.r[3] + 4, static_cast<uint32_t>(t));
}
void GX2GPUTimeToCPUTime(rt::Cpu&) {}  // uint64_t in r3:r4 to OSTime in r3:r4: the same

// ---------------------------------------------------------------- recording

// Every drawing call is recorded as a command: its name and arguments, into
// the frame being built, or into a display list between
// GX2BeginDisplayListEx and GX2EndDisplayList (one open list a core: as on
// the console, each core can build its own). A display list called later
// is replayed into wherever recording goes then. Nothing is drawn from the
// commands yet: the renderer is the next part (docs/graphics.md). Until
// then each frame's commands are counted, and the counts logged once a
// second, so what the game does is visible.
using gx2::Command;
struct Recording {
    std::vector<Command> commands;
    std::vector<uint32_t> words;  // the commands' copied words (Command::data_at)
    void clear() { commands.clear(), words.clear(); }
    // `from`'s commands added, their words with them.
    void append(const Recording& from) {
        const uint32_t base = static_cast<uint32_t>(words.size());
        words.insert(words.end(), from.words.begin(), from.words.end());
        const size_t was = commands.size();
        commands.insert(commands.end(), from.commands.begin(), from.commands.end());
        for (size_t i = was; i < commands.size(); ++i) commands[i].data_at += base;
    }
};

std::map<uint32_t, Recording> g_lists;  // display lists, by the buffer the game gave
std::array<uint32_t, 3> g_open_list{};  // each core's buffer being recorded into (0: the frame)
std::array<Recording*, 3> g_open_recording{};  // and its recording (map entries don't move)
Recording g_frame;
// Each command's data pointed into its frame's words (once they no longer move).
void point_data(std::vector<Command>& commands, const std::vector<uint32_t>& words) {
    for (Command& k : commands) k.data = words.data() + k.data_at;
}
uint64_t g_frames = 0;
kernel::Clock::time_point g_last_report{};

// The core the calling guest thread runs on. Read without the kernel's
// lock: a thread's core changes only while it isn't running, and it's
// running here (the game makes some 30,000 GX2 calls a frame; the lock
// each time held other threads up).
size_t calling_core(rt::Cpu& c) {
    const int core = kernel::core_of(kernel::current());
    if (core < 0 || core > 2) rt::fatal(&c, "GX2 called from a thread that holds no core");
    return static_cast<size_t>(core);
}

Recording& target(size_t core) {
    return g_open_recording[core] ? *g_open_recording[core] : g_frame;
}

std::atomic<uint64_t> g_recorded{0};  // drawing calls recorded so far (gx2::commands_recorded)

// The structures a call is given that are copied when it's recorded.
struct Copied {
    const char* call;
    uint8_t arg[2];     // which argument (3: r3), 0: none
    uint32_t size[2];
};

// How a call is recorded, worked out once for each call (by its name).
void copier_want(uint64_t key);  // (below)
struct RecordSpec {
    uint8_t reads = 0;  // the memory it has the GPU read: 1 a vertex buffer, 2 a uniform block, 3 indices
    bool stack_args = false;   // integer arguments past the eighth, from the caller's stack
    bool uniform_regs = false;  // GX2Set*UniformReg: the values copied
    bool fetch = false;         // GX2SetFetchShader: its attribute streams copied too
    const void* copied = nullptr;  // the structures copied (a Copied), or none
};
RecordSpec spec_of(const char* name);

// GX2InitFetchShaderEx's records (below): the tag at the start of the buffer,
// and each buffer's attribute streams (under g_mutex).
constexpr uint32_t kAttribStream = 0x20, kFetchMagic = 0x51465331;  // "QFS1"
std::map<uint32_t, std::vector<uint8_t>> g_fetch;

void record(rt::Cpu& c, const char* name, const RecordSpec& spec) {
    g_recorded.fetch_add(1, std::memory_order_relaxed);
    Command k{name, {}, {}, {}, {}};
    std::memcpy(k.r, &c.r[3], sizeof k.r);
    for (int i = 0; i < 8; ++i) k.f[i] = c.ps0[1 + i];
    // Integer arguments past the eighth are in the caller's parameter area, from 8(r1).
    if (spec.stack_args)
        for (uint32_t i = 0; i < 5; ++i) k.stack[i] = rt::peek32(c.r[1] + 8 + 4 * i);
    // GX2Set{Vertex,Pixel,Geometry}UniformReg(offset, count, values): the
    // values go into the command buffer at the call.
    thread_local std::vector<uint32_t> words;  // the command's words, gathered before the lock
    words.clear();
    if (spec.uniform_regs) {
        const uint32_t count = c.r[4], values = c.r[5];
        if (count > 1024 || !rt::mapped(values, count * 4)) rt::fatal(&c, "%s with %u values at %08X", name, count, values);
        words.resize(count);
        for (uint32_t i = 0; i < count; ++i) words[i] = rt::peek32(values + 4 * i);
    }
    // The structures it was given (wut's sizes), copied.
    if (spec.copied) {
        const auto& w = *static_cast<const Copied*>(spec.copied);
        for (int i = 0; i < 2; ++i) {
            if (!w.arg[i]) continue;
            const uint32_t at = c.r[w.arg[i]];
            if (!at) continue;
            if (!rt::mapped(at, w.size[i])) rt::fatal(&c, "%s with a structure at %08X, which isn't memory", name, at);
            k.structs[i] = static_cast<uint32_t>(words.size());
            const size_t was = words.size();
            words.resize(was + w.size[i] / 4);
            for (uint32_t o = 0; o < w.size[i]; o += 4) words[was + o / 4] = rt::peek32(at + o);
        }
    }
    // (index, size, stride, buffer); (location, size, data); (mode, count, type, indices, ...)
    if (spec.reads == 1 && k.r[1]) k.reads = uint64_t(k.r[3]) << 32 | k.r[1];
    if (spec.reads == 2 && k.r[1]) k.reads = uint64_t(k.r[2]) << 32 | k.r[1];
    if (spec.reads == 3 && k.r[1]) k.reads = uint64_t(k.r[3]) << 32 | (k.r[1] * ((k.r[2] == 1 || k.r[2] == 9) ? 4u : 2u));
    const size_t core = calling_core(c);
    const std::lock_guard g(g_mutex);
    Recording& t = target(core);
    // GX2SetFetchShader: the attribute streams GX2InitFetchShaderEx kept for its
    // buffer, as they are now (the second structure: big-endian words, eight a
    // stream). The game makes its fetch shaders afresh every frame in buffers
    // it reuses, often with other streams, before the renderer reaches the
    // frame: looked up later, or kept by address, a draw got another
    // shader's streams (the ground's colour as its position: drawn nowhere).
    // Only while the buffer still holds the runtime's record (the game may have
    // written a fetch shader of its own there since).
    if (spec.fetch && k.structs[0] != Command::kNone) {
        const uint32_t buffer = words[k.structs[0] + 0xC / 4];
        const auto it = g_fetch.find(buffer);
        if (it != g_fetch.end() && rt::mapped(buffer, 8) && rt::peek32(buffer) == kFetchMagic &&
            rt::peek32(buffer + 4) * kAttribStream == it->second.size()) {
            k.structs[1] = static_cast<uint32_t>(words.size());
            const std::vector<uint8_t>& b = it->second;
            for (size_t i = 0; i + 4 <= b.size(); i += 4)
                words.push_back(uint32_t(b[i]) << 24 | uint32_t(b[i + 1]) << 16 | uint32_t(b[i + 2]) << 8 | b[i + 3]);
        }
    }
    if (k.reads && &t == &g_frame) copier_want(k.reads);
    k.data_at = static_cast<uint32_t>(t.words.size());
    k.data_size = static_cast<uint32_t>(words.size());
    if (!words.empty()) t.words.insert(t.words.end(), words.begin(), words.end());  // (most calls copy nothing)
    t.commands.push_back(k);
}

constexpr uint32_t kColour = 0x9C, kDepth = 0xAC, kSurface = 0x74, kTexture = 0x9C, kSampler = 0x0C;
constexpr Copied kCopied[] = {
        {"GX2ClearColor", {3, 0}, {kColour, 0}},
        {"GX2ClearBuffersEx", {3, 4}, {kColour, kDepth}},
        {"GX2ClearDepthStencilEx", {3, 0}, {kDepth, 0}},
        {"GX2CopyColorBufferToScanBuffer", {3, 0}, {kColour, 0}},
        {"GX2CopySurface", {3, 6}, {kSurface, kSurface}},
        {"GX2SetColorBuffer", {3, 0}, {kColour, 0}},
        {"GX2SetDepthBuffer", {3, 0}, {kDepth, 0}},
        {"GX2ExpandDepthBuffer", {3, 0}, {kDepth, 0}},
        {"GX2ExpandAAColorBuffer", {3, 0}, {kColour, 0}},
        {"GX2SetPixelTexture", {3, 0}, {kTexture, 0}},
        {"GX2SetVertexTexture", {3, 0}, {kTexture, 0}},
        {"GX2SetGeometryTexture", {3, 0}, {kTexture, 0}},
        {"GX2SetPixelSampler", {3, 0}, {kSampler, 0}},
        {"GX2SetVertexSampler", {3, 0}, {kSampler, 0}},
        {"GX2SetGeometrySampler", {3, 0}, {kSampler, 0}},
        {"GX2SetFetchShader", {3, 0}, {0x20, 0}},
        {"GX2SetVertexShader", {3, 0}, {0x134, 0}},
        {"GX2SetPixelShader", {3, 0}, {0xE8, 0}},
        {"GX2SetGeometryShader", {3, 0}, {0xB0, 0}},
        // The register structures (GX2Set*Reg): Latte's registers as the game made them.
        {"GX2SetAlphaTestReg", {3, 0}, {8, 0}},
        {"GX2SetBlendConstantColorReg", {3, 0}, {16, 0}},
        {"GX2SetBlendControlReg", {3, 0}, {8, 0}},
        {"GX2SetColorControlReg", {3, 0}, {4, 0}},
        {"GX2SetDepthStencilControlReg", {3, 0}, {4, 0}},
        {"GX2SetPolygonControlReg", {3, 0}, {4, 0}},
        {"GX2SetPolygonOffsetReg", {3, 0}, {20, 0}},
};

RecordSpec spec_of(const char* name) {
    const std::string_view n = name;
    RecordSpec s;
    s.stack_args = n == "GX2SetDepthStencilControl" || n == "GX2SetPolygonControl";
    s.uniform_regs = n.ends_with("UniformReg");
    s.fetch = n == "GX2SetFetchShader";
    s.reads = n == "GX2SetAttribBuffer" ? 1 : n.ends_with("UniformBlock") ? 2 : n == "GX2DrawIndexedEx" ? 3 : 0;
    for (const Copied& w : kCopied)
        if (n == w.call) s.copied = &w;
    return s;
}

// A drawing call recorded as it is (the renderer will carry it out).
template <const char* Name>
void recorded(rt::Cpu& c) {
    static const RecordSpec spec = spec_of(Name);
    record(c, Name, spec);
}

// QILIN_SHADER_DUMP=<folder>: each shader program the game sets, written
// once as <hash>.vs, .ps or .gs (its microcode as the game gave it). For
// working out how the build finds the game's shaders, and checking that it
// finds them all; the files are the game's, so they stay on the player's
// machine.
uint64_t fnv1a(const uint8_t* p, size_t n) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}
void dump_shaders(const std::vector<Command>& frame) {
    static const char* folder = std::getenv("QILIN_SHADER_DUMP");
    static std::set<uint64_t> written;
    if (!folder) return;
    for (const Command& k : frame) {
        const std::string_view name = k.name;
        uint32_t size_at = 0;
        const char* kind = nullptr;
        if (name == "GX2SetVertexShader") size_at = 0xD0, kind = "vs";
        else if (name == "GX2SetPixelShader") size_at = 0xA4, kind = "ps";
        else if (name == "GX2SetGeometryShader") size_at = 0x4C, kind = "gs";
        else continue;
        const uint32_t shader = k.r[0];
        if (!shader) continue;
        const uint32_t size = rt::peek32(shader + size_at), program = rt::peek32(shader + size_at + 4);
        if (!size || !rt::mapped(program, size)) continue;
        const uint64_t h = fnv1a(rt::guest_ptr(program), size);
        if (!written.insert(h).second) continue;
        char file[512];
        std::snprintf(file, sizeof file, "%s/%016llx.%s", folder, static_cast<unsigned long long>(h), kind);
        std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(rt::guest_ptr(program)), size);
    }
}

// void GX2BeginDisplayListEx(void* list, uint32_t bytes, BOOL profiling)
void GX2BeginDisplayListEx(rt::Cpu& c) {
    const size_t core = calling_core(c);
    const std::lock_guard g(g_mutex);
    if (g_open_list[core])
        rt::fatal(&c, "GX2BeginDisplayListEx at %08X while %08X is being recorded on this core", c.r[3], g_open_list[core]);
    for (size_t other = 0; other < g_open_list.size(); ++other)
        if (g_open_list[other] == c.r[3]) rt::fatal(&c, "GX2BeginDisplayListEx at %08X, which core %zu is recording", c.r[3], other);
    g_open_list[core] = c.r[3];
    g_open_recording[core] = &g_lists[c.r[3]];
    g_open_recording[core]->clear();
}
// uint32_t GX2EndDisplayList(void* list): the bytes used. The list is the
// runtime's, not command packets: a size of 4 bytes a command, as close to
// the console's count as matters (a program only uses it to call the list).
void GX2EndDisplayList(rt::Cpu& c) {
    const size_t core = calling_core(c);
    const std::lock_guard g(g_mutex);
    if (g_open_list[core] != c.r[3])
        rt::fatal(&c, "GX2EndDisplayList(%08X) while %08X is being recorded on this core", c.r[3], g_open_list[core]);
    const uint32_t used = static_cast<uint32_t>(std::max<size_t>(g_lists[c.r[3]].commands.size(), 1) * 4);
    g_open_list[core] = 0;
    g_open_recording[core] = nullptr;
    c.r[3] = used;
}
// void GX2CallDisplayList(const void* list, uint32_t bytes), and Direct.
void GX2CallDisplayList(rt::Cpu& c) {
    const size_t core = calling_core(c);
    const std::lock_guard g(g_mutex);
    const auto it = g_lists.find(c.r[3]);
    if (it == g_lists.end())
        rt::fatal(&c, "GX2CallDisplayList(%08X): nothing was recorded there (a list made some other way isn't handled)", c.r[3]);
    Recording& t = target(core);
    if (&t == &g_frame)
        for (const Command& k : it->second.commands)
            if (k.reads) copier_want(k.reads);
    if (&t == &it->second) {  // a list called into itself: from a copy
        const Recording copy = it->second;
        t.append(copy);
    } else {
        t.append(it->second);
    }
}
// void GX2GetCurrentDisplayList(void** list, uint32_t* bytes)
void GX2GetCurrentDisplayList(rt::Cpu& c) {
    const size_t core = calling_core(c);
    const std::lock_guard g(g_mutex);
    const uint32_t open = g_open_list[core];
    if (c.r[3]) rt::poke32(c.r[3], open);
    if (c.r[4]) rt::poke32(c.r[4], open ? static_cast<uint32_t>(g_lists[open].commands.size() * 4) : 0);
}

// void GX2SetupContextStateEx(GX2ContextState*, BOOL profiling): the state
// starts as GX2's defaults and becomes the current one. Recorded (the
// renderer keeps each state's values by its address).
constexpr char kSetupContextState[] = "GX2SetupContextStateEx";
void GX2SetupContextStateEx(rt::Cpu& c) {
    static const RecordSpec spec = spec_of(kSetupContextState);
    record(c, kSetupContextState, spec);
}
// void GX2GetContextStateDisplayList(const GX2ContextState*, void** list, uint32_t* bytes):
// a display list that makes the state current: recorded as that, keyed by
// the state's own address.
constexpr char kSetContextState[] = "GX2SetContextState";
void GX2GetContextStateDisplayList(rt::Cpu& c) {
    const uint32_t state = c.r[3];
    {
        const std::lock_guard g(g_mutex);
        Command k{kSetContextState, {}, {}, {}, {}};
        k.r[0] = state;
        g_lists[state].clear();
        g_lists[state].commands = {k};
    }
    if (c.r[4]) rt::poke32(c.r[4], state);
    if (c.r[5]) rt::poke32(c.r[5], 4);
}

// ---------------------------------------------------------------- shaders

// The fetch shader: on the console, code GX2 writes to fetch the vertex
// attributes. Here the program holds the attribute streams themselves (a
// 16-byte header, "QFS1" and the count, then the GX2AttribStreams as given),
// which the renderer reads; the size is what that needs.
// A fetch shader's size as the console's: Latte's control flow (an 8-byte
// word for each clause of up to 16 fetches, and the return), padded to 16
// bytes, then a 16-byte fetch for each attribute. The game allocates by it,
// thousands of times (its particle heap has no room for more). The buffer
// holds the runtime's own record instead: a tag and the attribute streams'
// key in g_fetch (above), where the streams are kept.
uint32_t fetch_size(uint32_t attribs) {
    const uint32_t clauses = (attribs + 15) / 16;
    return (((clauses + 1) * 8 + 15) & ~15u) + 16 * attribs;
}

// uint32_t GX2CalcFetchShaderSizeEx(uint32_t attribs, GX2FetchShaderType, GX2TessellationMode)
void GX2CalcFetchShaderSizeEx(rt::Cpu& c) {
    if (c.r[3] > 32) rt::fatal(&c, "GX2CalcFetchShaderSizeEx for %u attributes, more than GX2's 32", c.r[3]);
    c.r[3] = fetch_size(c.r[3]);
}
// void GX2InitFetchShaderEx(GX2FetchShader*, uint8_t* buffer, uint32_t count,
//                           const GX2AttribStream*, GX2FetchShaderType, GX2TessellationMode)
void GX2InitFetchShaderEx(rt::Cpu& c) {
    const uint32_t fs = c.r[3], buffer = c.r[4], count = c.r[5], attribs = c.r[6];
    if (count > 32) rt::fatal(&c, "GX2InitFetchShaderEx with %u attributes, more than GX2's 32", count);
    if (!rt::mapped(buffer, fetch_size(count)) || !rt::mapped(attribs, kAttribStream * count))
        rt::fatal(&c, "GX2InitFetchShaderEx with a buffer (%08X) or attributes (%08X) that aren't memory", buffer, attribs);
    rt::poke32(buffer, kFetchMagic);
    rt::poke32(buffer + 4, count);
    rt::poke32(buffer + 8, c.r[7]);
    rt::poke32(buffer + 12, c.r[8]);
    {
        const uint8_t* from = rt::guest_ptr(attribs);
        const std::lock_guard g(g_mutex);
        g_fetch[buffer].assign(from, from + kAttribStream * count);
    }
    // Divisors: the instanced streams' (above 1), at most two distinct.
    uint32_t divisors[2] = {0, 0}, n = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t d = rt::peek32(attribs + kAttribStream * i + 0x14);
        if (d <= 1 || (n > 0 && divisors[0] == d) || (n > 1 && divisors[1] == d)) continue;
        if (n == 2) rt::fatal(&c, "GX2InitFetchShaderEx with more than two instance divisors");
        divisors[n++] = d;
    }
    rt::poke32(fs + 0x00, c.r[7]);  // type
    rt::poke32(fs + 0x04, 0);       // sq_pgm_resources_fs
    rt::poke32(fs + 0x08, fetch_size(count));
    rt::poke32(fs + 0x0C, buffer);
    rt::poke32(fs + 0x10, count);
    rt::poke32(fs + 0x14, n);
    rt::poke32(fs + 0x18, divisors[0]);
    rt::poke32(fs + 0x1C, divisors[1]);
}

// The registers each shader structure starts with: sq_pgm_resources_*, whose
// low byte is the GPRs the shader uses and the next its stack entries.
void GX2GetShaderGPRs(rt::Cpu& c) { c.r[3] = rt::peek32(c.r[3]) & 0xFF; }
void GX2GetShaderStackEntries(rt::Cpu& c) { c.r[3] = (rt::peek32(c.r[3]) >> 8) & 0xFF; }

// uint32_t GX2CalcGeometryShaderInputRingBufferSize(uint32_t itemSize), and Output's:
// memory the console's geometry shaders pass vertices through. The renderer
// doesn't use the game's; the size is a generous one of the runtime's.
void GX2CalcRingBufferSize(rt::Cpu& c) { c.r[3] = std::max<uint32_t>(c.r[3], 1) * 4 * 1024; }

// ---------------------------------------------------------------- surfaces

// GX2Surface: dim 0x00, width 0x04, height 0x08, depth 0x0C, mipLevels 0x10,
// format 0x14, aa 0x18, use 0x1C, imageSize 0x20, image 0x24, mipmapSize
// 0x28, mipmaps 0x2C, tileMode 0x30, swizzle 0x34, alignment 0x38, pitch
// 0x3C, mipLevelOffset[13] 0x40.
namespace surface {
constexpr uint32_t dim = 0x00, width = 0x04, height = 0x08, depth = 0x0C, mips = 0x10, format = 0x14, aa = 0x18,
                   image_size = 0x20, mipmap_size = 0x28, tile_mode = 0x30, swizzle = 0x34, alignment = 0x38, pitch = 0x3C,
                   mip_offsets = 0x40;
}

struct Element {
    uint32_t bytes;  // per element: a pixel, or a 4x4 block of a compressed format
    uint32_t block;  // 1, or 4
};
std::optional<Element> element_of(uint32_t format) {
    switch (format & 0x3F) {
    case 0x01: case 0x02: return Element{1, 1};                                    // R8, R4G4
    case 0x05: case 0x06: case 0x07: case 0x08: case 0x0A: case 0x0B: case 0x0C:
        return Element{2, 1};                                                       // 16-bit
    case 0x0D: case 0x0E: case 0x0F: case 0x10: case 0x11: case 0x16: case 0x19: case 0x1A: case 0x1B:
        return Element{4, 1};                                                       // 32-bit (and D24S8, R11G11B10)
    case 0x1C: case 0x1D: case 0x1E: case 0x1F: case 0x20: return Element{8, 1};   // 64-bit
    case 0x22: case 0x23: return Element{16, 1};                                    // 128-bit
    case 0x31: case 0x34: return Element{8, 4};                                     // BC1, BC4
    case 0x32: case 0x33: case 0x35: return Element{16, 4};                         // BC2, BC3, BC5
    default: return std::nullopt;
    }
}
uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }

// void GX2CalcSurfaceSizeAndAlignment(GX2Surface*): the sizes, pitch,
// alignment and mip offsets for a surface's description.
//
// Latte's tiling as the public descriptions of the R600 family give it, for
// the Wii U's two pipes, four banks and 256-byte pipe interleave. A micro
// tile is 8x8 elements (pixels, or 4x4 blocks of a compressed format); a
// 2D-tiled macro tile is 32x16 elements (4 banks by 2 pipes of micro tiles),
// aligned to its own size (wider for elements under 4 bytes: 64 for 2-byte,
// 128 for 1-byte); a 1D-tiled surface is micro tiles in rows,
// aligned to the pipe interleave; a linear one is rows of 64 elements or
// 256 bytes at least. Levels after the first are padded to powers of two,
// and a level after the first smaller than a macro tile in either dimension
// falls back to 1D tiling, the surface's tile mode then saying 1D. (The
// game's texture files keep a small first level 2D-tiled, padded to a macro
// tile, as all 435 of its 2D-tiled layout textures are: texture.cpp reads
// them so. Laid out so here too, the game's own heaps overflow: a crash
// before the first picture.)
void GX2CalcSurfaceSizeAndAlignment(rt::Cpu& c) {
    using namespace surface;
    const uint32_t a = c.r[3];
    const uint32_t fmt = rt::peek32(a + format);
    const auto e = element_of(fmt);
    if (!e) rt::fatal(&c, "GX2CalcSurfaceSizeAndAlignment with surface format %03X, which isn't handled yet", fmt);
    uint32_t tile = rt::peek32(a + tile_mode);
    if (tile == 0) tile = 4;  // the default: 2D-tiled, as GX2 picks for most surfaces
    if (tile > 16) rt::fatal(&c, "GX2CalcSurfaceSizeAndAlignment with tile mode %u, which isn't one", tile);
    const bool linear = tile == 1 || tile == 16;
    const bool thick = tile == 3 || tile == 7 || tile == 11 || tile == 13 || tile == 15;
    const uint32_t samples = 1u << std::min<uint32_t>(rt::peek32(a + aa), 3);
    const uint32_t d = rt::peek32(a + dim);
    const uint32_t levels = std::clamp<uint32_t>(rt::peek32(a + mips), 1, 14);
    const uint32_t w0 = std::max<uint32_t>(rt::peek32(a + width), 1), h0 = std::max<uint32_t>(rt::peek32(a + height), 1);
    const uint32_t depth0 = std::max<uint32_t>(rt::peek32(a + depth), 1);
    const bool volume = d == 2;  // 3D: depth shrinks with the level; arrays and cubes keep their slices
    const uint32_t element = e->bytes * samples * (thick ? 4 : 1);  // bytes an element of a micro tile's column
    auto pow2 = [](uint32_t v) { return std::bit_ceil(std::max<uint32_t>(v, 1)); };
    struct Level {
        uint32_t pitch, bytes, align;
    };
    auto layout = [&](uint32_t w, uint32_t h, uint32_t slices) -> Level {
        const uint32_t ew = (w + e->block - 1) / e->block, eh = (h + e->block - 1) / e->block;
        if (linear) {
            const uint32_t p = align_up(ew, std::max<uint32_t>(64, 256 / e->bytes));
            return {p, align_up(p * eh * e->bytes * samples * slices, 256), 256};
        }
        const uint32_t macro_w = 32 * std::max<uint32_t>(1, 4 / (e->bytes * samples));
        const bool two_d = tile >= 4 && ew >= macro_w && eh >= 16;  // smaller than a macro tile: 1D
        if (two_d) {
            const uint32_t p = align_up(ew, macro_w), rows = align_up(eh, 16);
            const uint32_t macro = macro_w * 16 * element;
            return {p, align_up(p * rows * element * (thick ? slices / 4 : slices), macro), std::max<uint32_t>(macro, 2048)};
        }
        const uint32_t p = align_up(ew, std::max<uint32_t>(8, 256 / (8 * element))), rows = align_up(eh, 8);
        return {p, align_up(p * rows * element * (thick ? slices / 4 : slices), 256), 256};
    };
    uint32_t image = 0, mipmaps = 0, pitch0 = 0, base_align = 256;
    for (uint32_t l = 0; l < levels; ++l) {
        uint32_t w = std::max<uint32_t>(w0 >> l, 1), h = std::max<uint32_t>(h0 >> l, 1);
        uint32_t slices = volume ? std::max<uint32_t>(depth0 >> l, 1) : depth0;
        if (l > 0) w = pow2(w), h = pow2(h), slices = volume ? pow2(slices) : slices;
        if (thick) slices = align_up(slices, 4);
        const Level v = layout(w, h, slices);
        if (uint64_t{v.bytes} > 0x40000000u) rt::fatal(&c, "GX2CalcSurfaceSizeAndAlignment: a surface of over 1 GB (%ux%u)", w0, h0);
        if (l == 0) {
            pitch0 = v.pitch;
            image = v.bytes;
            base_align = v.align;
        } else {
            // mipLevelOffset[l - 1]: where level l starts, from the mipmaps' base (level 1 at 0).
            mipmaps = align_up(mipmaps, v.align);
            if (l - 1 < 13) rt::poke32(a + mip_offsets + 4 * (l - 1), mipmaps);
            mipmaps += v.bytes;
        }
    }
    for (uint32_t l = levels; l < 14; ++l)
        if (l - 1 < 13 && l >= 1) rt::poke32(a + mip_offsets + 4 * (l - 1), 0);
    // A 2D-tiled surface whose first level is smaller than a macro tile is
    // laid out 1D-tiled here, and says so: the renderer reads a first level
    // marked 2D as 2D however small (as the game's texture files have them).
    if (tile >= 4 && !linear && !thick) {
        const uint32_t ew = (w0 + e->block - 1) / e->block, eh = (h0 + e->block - 1) / e->block;
        if (ew < 32 * std::max<uint32_t>(1, 4 / (e->bytes * samples)) || eh < 16) tile = 2;
    }
    rt::poke32(a + tile_mode, tile);
    rt::poke32(a + image_size, image);
    rt::poke32(a + mipmap_size, mipmaps);
    rt::poke32(a + alignment, base_align);
    rt::poke32(a + pitch, pitch0);
}

// The register words GX2 keeps in colour buffers, depth buffers and
// textures: this renderer reads the structures' own fields, never these.
void GX2InitRegs(rt::Cpu&) {}
void GX2InitDepthBufferHiZEnable(rt::Cpu&) {}

// void GX2CalcColorBufferAuxInfo(GX2ColorBuffer*, uint32_t* size, uint32_t* alignment):
// the multisampled buffer's extra data; GX2CalcDepthBufferHiZInfo, the
// depth buffer's hierarchical Z. Neither is used by this renderer; the
// sizes are generous ones of its own (an eighth of a pixel's worth).
void aux_info(rt::Cpu& c) {
    const uint32_t w = rt::peek32(c.r[3] + surface::width), h = rt::peek32(c.r[3] + surface::height);
    const uint32_t size = align_up(std::max<uint32_t>((w + 7) / 8 * ((h + 7) / 8) * 4, 2048), 2048);
    if (c.r[4]) rt::poke32(c.r[4], size);
    if (c.r[5]) rt::poke32(c.r[5], 2048);
}

// void GX2SetSurfaceSwizzle(GX2Surface*, uint32_t): bits 8-10 of the swizzle word.
void GX2SetSurfaceSwizzle(rt::Cpu& c) {
    const uint32_t at = c.r[3] + surface::swizzle;
    rt::poke32(at, (rt::peek32(at) & ~0x700u) | ((c.r[4] & 7) << 8));
}

// ---------------------------------------------------------------- samplers

// GX2Sampler is three words: the GPU's SQ_TEX_SAMPLER_WORD0-2. The fields are
// laid out as R6xx's register reference has them (the game's model files
// carry samplers already encoded, so the renderer reads this one encoding):
//   word0: clamp x 0-2, y 3-5, z 6-8; mag filter 9-11, min filter 12-14,
//          z filter 15-16, mip filter 17-18, max anisotropy 19-21,
//          border colour type 22-23, depth compare 26-28
//   word1: min LOD 0-9, max LOD 10-19 (unsigned 4.6), LOD bias 20-31 (signed 6.6)
// To check against the samplers in the game's model files.
void set_field(uint32_t a, unsigned lo, unsigned bits, uint32_t v) {
    const uint32_t mask = ((1u << bits) - 1) << lo;
    rt::poke32(a, (rt::peek32(a) & ~mask) | ((v << lo) & mask));
}
uint32_t lod(double v, double lo, double hi, double scale) { return static_cast<uint32_t>(std::lround(std::clamp(v, lo, hi) * scale)); }

// void GX2InitSampler(GX2Sampler*, GX2TexClampMode, GX2TexXYFilterMode)
void GX2InitSampler(rt::Cpu& c) {
    const uint32_t s = c.r[3], clamp = c.r[4] & 7, filter = c.r[5] & 7;
    rt::poke32(s, clamp | clamp << 3 | clamp << 6 | filter << 9 | filter << 12);
    rt::poke32(s + 4, lod(15.0, 0, 15.984375, 64) << 10);  // every level
    rt::poke32(s + 8, 0);
}
void GX2InitSamplerClamping(rt::Cpu& c) {
    set_field(c.r[3], 0, 3, c.r[4]);
    set_field(c.r[3], 3, 3, c.r[5]);
    set_field(c.r[3], 6, 3, c.r[6]);
}
// void GX2InitSamplerXYFilter(GX2Sampler*, mag, min, GX2TexAnisoRatio)
void GX2InitSamplerXYFilter(rt::Cpu& c) {
    set_field(c.r[3], 9, 3, c.r[4]);
    set_field(c.r[3], 12, 3, c.r[5]);
    set_field(c.r[3], 19, 3, c.r[6]);
}
// void GX2InitSamplerZMFilter(GX2Sampler*, GX2TexZFilterMode, GX2TexMipFilterMode)
void GX2InitSamplerZMFilter(rt::Cpu& c) {
    set_field(c.r[3], 15, 2, c.r[4]);
    set_field(c.r[3], 17, 2, c.r[5]);
}
void GX2InitSamplerBorderType(rt::Cpu& c) { set_field(c.r[3], 22, 2, c.r[4]); }
void GX2InitSamplerDepthCompare(rt::Cpu& c) { set_field(c.r[3], 26, 3, c.r[4]); }
// void GX2InitSamplerLOD(GX2Sampler*, float min, float max, float bias)
void GX2InitSamplerLOD(rt::Cpu& c) {
    const int32_t bias = static_cast<int32_t>(std::lround(std::clamp(c.ps0[3], -32.0, 31.984375) * 64));
    rt::poke32(c.r[3] + 4, lod(c.ps0[1], 0, 15.984375, 64) | lod(c.ps0[2], 0, 15.984375, 64) << 10 |
                               (static_cast<uint32_t>(bias) & 0xFFF) << 20);
}

// ---------------------------------------------------------------- carrying out the frame

// What the renderer does with the frame's commands so far: the clears.
// Each colour buffer's image (by its address in guest memory) holds the
// colour it was last cleared to; GX2CopyColorBufferToScanBuffer copies that
// to the television's or the GamePad's picture, and the swap shows both.
// Drawing comes next (docs/graphics.md): a buffer anything is drawn into
// still shows only its clear colour.
std::map<uint32_t, uint32_t> g_cleared;  // image address -> 0xRRGGBBAA
uint32_t g_tv_colour = 0x000000FF, g_drc_colour = 0x000000FF;
void (*g_present)(uint32_t tv, uint32_t drc, uint64_t frame) = nullptr;

uint32_t rgba(const double* f) {
    auto c = [](double v) { return static_cast<uint32_t>(std::lround(std::clamp(v, 0.0, 1.0) * 255.0)); };
    return c(f[0]) << 24 | c(f[1]) << 16 | c(f[2]) << 8 | c(f[3]);
}
constexpr uint32_t kSurfaceImage = 0x24;  // GX2Surface.image, at the start of a GX2ColorBuffer

void carry_out(const std::vector<Command>& commands) {
    for (const Command& k : commands) {
        const std::string_view name = k.name;
        if (name == "GX2ClearColor") {
            if (k.has(0)) g_cleared[k.word(0, kSurfaceImage)] = rgba(k.f);
        } else if (name == "GX2ClearBuffersEx") {
            if (k.has(0)) g_cleared[k.word(0, kSurfaceImage)] = rgba(k.f);
        } else if (name == "GX2CopyColorBufferToScanBuffer") {
            const auto it = k.has(0) ? g_cleared.find(k.word(0, kSurfaceImage)) : g_cleared.end();
            const uint32_t colour = it != g_cleared.end() ? it->second : 0x000000FF;
            if (k.r[1] & 1) g_tv_colour = colour;  // GX2_SCAN_TARGET_TV
            if (k.r[1] & 4) g_drc_colour = colour; // GX2_SCAN_TARGET_DRC
        }
    }
}

// The frame's end: carried out, shown, counted, reported once a second, and cleared.
void (*g_renderer)(const gx2::Frame&) = nullptr;
bool (*g_capture)(const gx2::Frame&) = nullptr;
// The renderer's thread: the console's GPU, a frame behind the program at
// most. The program hands a frame over at its swap and goes on with the
// next while this one is drawn (as the console's CPU does), waiting only if
// the frame before is still being drawn, or at GX2DrawDone.
// A frame is "released" once the game may write the memory it reads: when
// the renderer has kept a copy of it (capture), or else when it's drawn.
// GX2DrawDone waits for the frames handed over to be released, not drawn,
// so the game makes its next frame while this one is drawn.
struct GpuThread {
    std::mutex m;
    std::condition_variable cv;
    std::optional<gx2::Frame> next;  // handed over, not started
    uint64_t handed = 0, released = 0, taken = 0;  // frames handed over, released (in order), and taken by run()
    void run() {
        kernel::profile_host_thread("GPU");
        for (;;) {
            gx2::Frame f;
            uint64_t number;
            {
                std::unique_lock l(m);
                cv.wait(l, [&] { return next.has_value(); });
                f = std::move(*next);
                next.reset();
                number = ++taken;
            }
            // QILIN_SKIP_RENDER=1: frames not drawn, for timing the game's own code.
            static const bool skip = [] {
                const char* e = std::getenv("QILIN_SKIP_RENDER");
                return e && *e && *e != '0';
            }();
            const bool kept = skip || f.memory.kept || (g_capture && g_capture(f));
            if (f.memory.kept && g_capture) g_capture(f);  // (the renderer takes the frame's memory)
            if (kept) release(number);
            if (!skip) g_renderer(f);
            if (!kept) release(number);
        }
    }
    void release(uint64_t number) {
        {
            const std::lock_guard l(m);
            released = std::max(released, number);
        }
        cv.notify_all();
    }
    void wait_idle() {
        std::unique_lock l(m);
        cv.wait(l, [&] { return !next && released >= handed; });
    }
    void hand_over(gx2::Frame&& f) {
        {
            std::unique_lock l(m);
            cv.wait(l, [&] { return !next; });
            const bool kept = f.memory.kept;
            next = std::move(f);
            ++handed;
            // Its memory kept already, and every frame before released: nothing to wait for.
            if (kept && released + 1 >= handed) released = handed;
        }
        cv.notify_all();
    }
};
GpuThread& gpu_thread() {
    static GpuThread* t = [] {
        auto* p = new GpuThread;  // never freed: the program's end stops it
        std::thread([p] { p->run(); }).detach();
        return p;
    }();
    return *t;
}

void gpu_wait_idle() {
    if (g_renderer) gpu_thread().wait_idle();
}

// QILIN_WATCH=address[,address...] (hex, guest), and addresses added while
// running (gx2::watch_address: QILIN_WATCH_FIELDS, frame_rate.cpp): on
// Windows, the pages holding them are made read-only at each frame's end,
// and every write to them is counted with the lifted function that made it
// (each write single-stepped, the page protected again after it). Every 300
// frames, for each address: the writers so far, and whether they wrote the
// watched word itself. For finding what updates the game's per-frame state
// (roadmap step 8).
#if defined(_WIN32)
namespace watch {
struct Watched {
    uint32_t address;
    uint8_t* page;
};
std::mutex g_mutex;
std::vector<Watched> g_watched;                                        // (under g_mutex)
std::map<std::tuple<uint32_t, uint32_t, bool>, unsigned> g_writers;   // (address, function, the word itself), count
std::vector<uint32_t> g_wanted;                                        // added, not yet armed
thread_local uint8_t* tl_stepping = nullptr;  // the page this thread wrote past, to protect again after the write
bool g_handler = false;
LONG CALLBACK on_fault(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD& r = *e->ExceptionRecord;
#if defined(_M_X64) || defined(__x86_64__)
    if (r.ExceptionCode == EXCEPTION_SINGLE_STEP && tl_stepping) {
        DWORD old;
        VirtualProtect(tl_stepping, 4096, PAGE_READONLY, &old);
        tl_stepping = nullptr;
        e->ContextRecord->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
#endif
    if (r.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r.NumberParameters < 2 || r.ExceptionInformation[0] != 1) return EXCEPTION_CONTINUE_SEARCH;
    const auto at = reinterpret_cast<uint8_t*>(r.ExceptionInformation[1]);
    uint8_t* page = nullptr;
    {
        const std::lock_guard g(g_mutex);
        for (const Watched& w : g_watched)
            if (at >= w.page && at < w.page + 4096) page = w.page;
        if (!page) return EXCEPTION_CONTINUE_SEARCH;
#if defined(_M_X64) || defined(__x86_64__)
        const uintptr_t pc = e->ContextRecord->Rip;
#else
        const uintptr_t pc = e->ContextRecord->Pc;
#endif
        const uint32_t guest = uint32_t(at - rt::guest_ptr(0));
        const uint32_t fn = rt::function_at_host(pc);
        for (const Watched& w : g_watched)
            if (w.page == page) ++g_writers[{w.address, fn, (guest & ~3u) == (w.address & ~3u)}];
    }
    DWORD old;
    VirtualProtect(page, 4096, PAGE_READWRITE, &old);
#if defined(_M_X64) || defined(__x86_64__)
    // Past this one write (single-stepped), the page is protected again: every write is seen.
    tl_stepping = page;
    e->ContextRecord->EFlags |= 0x100u;
#endif
    return EXCEPTION_CONTINUE_EXECUTION;
}
void arm(uint64_t frame) {
    static bool parsed = false;
    if (!parsed) {
        parsed = true;
        if (const char* e = std::getenv("QILIN_WATCH"); e && *e) {
            const std::lock_guard g(g_mutex);
            for (const char* p = e; *p;) {
                char* end = nullptr;
                const unsigned long v = std::strtoul(p, &end, 16);
                if (end == p) break;
                g_wanted.push_back(static_cast<uint32_t>(v));
                p = *end == ',' ? end + 1 : end;
            }
        }
    }
    std::vector<uint8_t*> pages;
    {
        const std::lock_guard g(g_mutex);
        for (uint32_t a : g_wanted) {
            uint8_t* page = reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(rt::guest_ptr(a)) & ~uintptr_t{4095});
            g_watched.push_back({a, page});
            rt::log("watch: writes to the page of %08X", a);
        }
        g_wanted.clear();
        if (g_watched.empty()) return;
        if (!g_handler) AddVectoredExceptionHandler(1, on_fault), g_handler = true;
        for (const Watched& w : g_watched) pages.push_back(w.page);
    }
    for (uint8_t* page : pages) {
        DWORD old;
        VirtualProtect(page, 4096, PAGE_READONLY, &old);
    }
    if (frame % 300 == 0) {
        const std::lock_guard g(g_mutex);
        for (const Watched& w : g_watched) {
            std::string line;
            for (const auto& [k, n] : g_writers) {
                if (std::get<0>(k) != w.address) continue;
                char item[64];
                std::snprintf(item, sizeof item, " fn_%08X%s x%u", std::get<1>(k), std::get<2>(k) ? "(the word)" : "", n);
                line += item;
            }
            rt::log("watch: writers to the page of %08X:%s", w.address, line.c_str());
        }
    }
}
void add(uint32_t address) {
    const std::lock_guard g(g_mutex);
    g_wanted.push_back(address);
}
}  // namespace watch
#endif

// QILIN_FIND_STEPS=n: at frame n the guest's memory is kept, and at frame
// n+1 every float that grew by exactly the value of a float near it (an
// animation's frame += rate, a position += speed) is logged with the
// offset of that step, for finding the game's per-frame state (roadmap
// step 8, docs/frame-loop.md). Big-endian words.
void find_steps(uint64_t frame) {
    static const uint64_t at = [] {
        const char* e = std::getenv("QILIN_FIND_STEPS");
        return e && *e ? std::strtoull(e, nullptr, 10) : 0ull;
    }();
    if (!at || (frame != at && frame != at + 1)) return;
    static std::vector<std::pair<uint32_t, std::vector<uint32_t>>> kept;  // (start, words) of each mapped range
    constexpr uint32_t kPage = 0x10000;
    if (frame == at) {
        for (uint64_t a = 0x10000000; a < 0x60000000; a += kPage) {
            const uint32_t p = uint32_t(a);
            if (!rt::mapped(p, kPage)) continue;
            if (kept.empty() || kept.back().first + kept.back().second.size() * 4 != p) kept.push_back({p, {}});
            for (uint32_t i = 0; i < kPage; i += 4) kept.back().second.push_back(rt::peek32(p + i));
        }
        rt::log("steps: kept %zu ranges at frame %llu", kept.size(), static_cast<unsigned long long>(frame));
        return;
    }
    std::map<int, unsigned> by_offset;
    std::string sample;
    unsigned found = 0;
    for (const auto& [start, words] : kept) {
        for (size_t i = 2; i + 2 < words.size(); ++i) {
            const uint32_t addr = start + uint32_t(i * 4);
            const float was = std::bit_cast<float>(words[i]), now = std::bit_cast<float>(rt::peek32(addr));
            if (!(std::isfinite(was) && std::isfinite(now)) || was == now || std::abs(was) > 1e5f) continue;
            for (int off : {-8, -4, 4, 8}) {
                const float rate = std::bit_cast<float>(rt::peek32(uint32_t(int64_t(addr) + off)));
                if (!(rate >= 0.05f && rate <= 4.0f) || std::abs(now - (was + rate)) > 1e-5f * std::max(1.0f, std::abs(now))) continue;
                ++by_offset[off];
                if (++found <= 300) {
                    char line[256];
                    std::snprintf(line, sizeof line, "  %08X %g -> %g (rate %g at %+d) | %08X %08X %08X %08X %08X %08X\n", addr, double(was), double(now),
                                  double(rate), off, rt::peek32(addr - 16), rt::peek32(addr - 12), rt::peek32(addr - 8), rt::peek32(addr - 4),
                                  rt::peek32(addr), rt::peek32(addr + 4));
                    sample += line;
                }
                break;
            }
        }
    }
    std::string hist;
    for (const auto& [off, n] : by_offset) hist += " " + std::to_string(off) + ":" + std::to_string(n);
    rt::log("steps: %u floats stepped by a neighbour between frames %llu and %llu; by the step's offset:%s", found,
            static_cast<unsigned long long>(at), static_cast<unsigned long long>(frame), hist.c_str());
    rt::log("%s", sample.c_str());
    kept.clear();
}

// The copier: what the frame being recorded reads of the game's memory,
// copied on a thread of its own as the draws are recorded (FrameMemory).
const uint8_t* FrameMemory_find(const gx2::FrameMemory& m, uint32_t address, uint32_t size) {
    const uint64_t key = uint64_t(address) << 32 | size;
    const auto it = std::lower_bound(m.keys.begin(), m.keys.end(), key);
    if (it == m.keys.end() || *it != key) return nullptr;
    const size_t a = m.at[size_t(it - m.keys.begin())];
    return a == SIZE_MAX ? nullptr : m.bytes.data() + a;
}
struct Copier {
    std::mutex m;
    std::condition_variable cv;
    std::vector<uint64_t> queue;  // wanted, not copied yet
    bool busy = false;            // the thread is copying a batch
    // The frame's copies so far (the thread's alone while busy).
    std::vector<std::pair<uint64_t, size_t>> copied;
    std::vector<uint8_t> bytes;
    std::unordered_set<uint64_t> seen;
    void want(uint64_t key) {
        bool wake;
        {
            const std::lock_guard l(m);
            wake = queue.empty();
            queue.push_back(key);
        }
        if (wake) cv.notify_one();
    }
    void run() {
        std::vector<uint64_t> batch;
        for (;;) {
            {
                std::unique_lock l(m);
                busy = false;
                cv.notify_all();
                cv.wait(l, [&] { return !queue.empty(); });
                batch.swap(queue);
                busy = true;
            }
            for (const uint64_t key : batch) {
                if (!seen.insert(key).second) continue;
                const uint32_t address = uint32_t(key >> 32), size = uint32_t(key);
                if (!rt::mapped(address, size)) {
                    copied.push_back({key, SIZE_MAX});
                    continue;
                }
                copied.push_back({key, bytes.size()});
                bytes.insert(bytes.end(), rt::guest_ptr(address), rt::guest_ptr(address) + size);
            }
            batch.clear();
        }
    }
    // At the swap: everything wanted, copied, as the frame's memory; ready for the next.
    gx2::FrameMemory finish() {
        std::unique_lock l(m);
        cv.wait(l, [&] { return queue.empty() && !busy; });
        gx2::FrameMemory f;
        std::sort(copied.begin(), copied.end());
        f.keys.reserve(copied.size());
        f.at.reserve(copied.size());
        for (const auto& [key, at] : copied) f.keys.push_back(key), f.at.push_back(at);
        f.bytes = std::move(bytes);
        bytes = {};
        bytes.reserve(f.bytes.size());
        copied.clear();
        seen.clear();
        return f;
    }
};
Copier& copier() {
    static Copier* c = [] {
        auto* p = new Copier;  // never freed: the program's end stops it
        std::thread([p] { p->run(); }).detach();
        return p;
    }();
    return *c;
}
void copier_want(uint64_t key) {
    if (g_renderer) copier().want(key);  // (without a renderer nothing takes the copies)
}

void end_frame() {
    find_steps(g_frames + 1);
#if defined(_WIN32)
    watch::arm(g_frames + 1);
#endif
    {  // what's logged of the frame, before it goes
        const std::lock_guard g(g_mutex);
        point_data(g_frame.commands, g_frame.words);
        dump_shaders(g_frame.commands);
        const auto now = kernel::Clock::now();
        if (now - g_last_report >= std::chrono::seconds(1)) {
            g_last_report = now;
            std::map<std::string, unsigned> counts;
            for (const Command& k : g_frame.commands) ++counts[k.name];
            std::string line;
            for (const auto& [name, n] : counts) line += " " + name + " " + std::to_string(n);
            rt::log(g_renderer ? "GX2: frame %llu: %zu commands:%s" : "GX2: frame %llu: %zu commands (not drawn: no renderer):%s",
                    static_cast<unsigned long long>(g_frames + 1), g_frame.commands.size(), line.c_str());
            static uint64_t frames_was = 0;
            if (const uint64_t n = g_frames - frames_was) {
                rt::log("GX2: the game waited for the renderer %.2f ms a frame in GX2DrawDone, %.2f ms at the swap; for refreshes %.2f ms "
                        "(GX2WaitForVsync), for a scan buffer %.2f ms",
                        double(g_wait_ns_drawdone.exchange(0)) / 1e6 / double(n), double(g_wait_ns_handover.exchange(0)) / 1e6 / double(n),
                        double(g_wait_ns_vsync.exchange(0)) / 1e6 / double(n), double(g_wait_ns_swap.exchange(0)) / 1e6 / double(n));
            }
            frames_was = g_frames;
        }
    }
    if (g_renderer) {
        gx2::Frame f;
        {
            const std::lock_guard g(g_mutex);
            f.commands = std::move(g_frame.commands);  // handed over whole, not copied
            f.words = std::move(g_frame.words);
            point_data(f.commands, f.words);  // (the words' buffer moved with them)
            // What it reads, copied as it was recorded; complete unless the
            // frame also copies surfaces (the renderer decides those, and keeps
            // its own copy, which the game waits for).
            f.memory = copier().finish();
            f.memory.kept = std::none_of(f.commands.begin(), f.commands.end(),
                                         [](const Command& k) { return std::string_view(k.name) == "GX2CopySurface"; });
            g_frame = {};
            g_frame.commands.reserve(f.commands.size());
            g_frame.words.reserve(f.words.size());
            f.number = g_frames + 1;
            if (const auto d = tv_dims(g_tv.mode)) f.tv_width = d->w, f.tv_height = d->h;
            f.tv_enabled = g_tv.enabled, f.drc_enabled = g_drc.enabled;
        }
        // The core is free while the frame before is finished.
        const auto start = std::chrono::steady_clock::now();
        kernel::outside([](void* p) { gpu_thread().hand_over(std::move(*static_cast<gx2::Frame*>(p))); }, &f);
        g_wait_ns_handover += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    } else {
        uint32_t tv, drc;
        uint64_t frame;
        {
            const std::lock_guard g(g_mutex);
            carry_out(g_frame.commands);
            tv = g_tv_colour, drc = g_drc_colour, frame = g_frames + 1;
        }
        if (g_present) g_present(tv, drc, frame);
    }
    const std::lock_guard g(g_mutex);
    ++g_frames;
    g_frame.clear();
}

#define GX2_RECORDED(X)                                                                                                  \
    X(GX2SetAlphaTest) X(GX2SetAlphaTestReg) X(GX2SetAlphaToMask) X(GX2SetAttribBuffer) X(GX2SetBlendConstantColor)       \
    X(GX2SetBlendConstantColorReg) X(GX2SetBlendControl) X(GX2SetBlendControlReg) X(GX2SetClearDepthStencil)               \
    X(GX2SetColorBuffer) X(GX2SetColorControl) X(GX2SetColorControlReg) X(GX2SetDepthBuffer)                              \
    X(GX2SetDepthStencilControl) X(GX2SetDepthStencilControlReg) X(GX2SetFetchShader) X(GX2SetGeometrySampler)            \
    X(GX2SetGeometrySamplerBorderColor) X(GX2SetGeometryShader) X(GX2SetGeometryShaderInputRingBuffer)                    \
    X(GX2SetGeometryShaderOutputRingBuffer) X(GX2SetGeometryTexture) X(GX2SetGeometryUniformBlock) X(GX2SetLineWidth)     \
    X(GX2SetPixelSampler) X(GX2SetPixelSamplerBorderColor) X(GX2SetPixelShader) X(GX2SetPixelTexture)                     \
    X(GX2SetPixelUniformBlock) X(GX2SetPixelUniformReg) X(GX2SetPointSize) X(GX2SetPolygonControl)                        \
    X(GX2SetPolygonControlReg) X(GX2SetPolygonOffsetReg) X(GX2SetRasterizerClipControl) X(GX2SetScissor)                  \
    X(GX2SetShaderModeEx) X(GX2SetStencilMask) X(GX2SetTargetChannelMasks) X(GX2SetVertexSampler)                        \
    X(GX2SetVertexSamplerBorderColor) X(GX2SetVertexShader) X(GX2SetVertexTexture) X(GX2SetVertexUniformBlock)            \
    X(GX2SetVertexUniformReg) X(GX2SetViewport) X(GX2Invalidate) X(GX2DrawEx) X(GX2DrawIndexedEx) X(GX2ClearColor)        \
    X(GX2ClearBuffersEx) X(GX2ClearDepthStencilEx) X(GX2CopySurface) X(GX2ExpandAAColorBuffer) X(GX2ExpandDepthBuffer)    \
    X(GX2CopyColorBufferToScanBuffer) X(GX2SetContextState)
#define GX2_NAME(name) constexpr char k_##name[] = #name;
GX2_RECORDED(GX2_NAME)
#undef GX2_NAME

const rt::NativeEntry kGx2[] = {
#define GX2_ENTRY(name) {"gx2", #name, recorded<k_##name>},
    GX2_RECORDED(GX2_ENTRY)
#undef GX2_ENTRY
    {"gx2", "GX2BeginDisplayListEx", GX2BeginDisplayListEx},
    {"gx2", "GX2EndDisplayList", GX2EndDisplayList},
    {"gx2", "GX2CallDisplayList", GX2CallDisplayList},
    {"gx2", "GX2DirectCallDisplayList", GX2CallDisplayList},
    {"gx2", "GX2GetCurrentDisplayList", GX2GetCurrentDisplayList},
    {"gx2", "GX2SetupContextStateEx", GX2SetupContextStateEx},
    {"gx2", "GX2CalcFetchShaderSizeEx", GX2CalcFetchShaderSizeEx},
    {"gx2", "GX2CalcSurfaceSizeAndAlignment", GX2CalcSurfaceSizeAndAlignment},
    {"gx2", "GX2InitColorBufferRegs", GX2InitRegs},
    {"gx2", "GX2InitDepthBufferRegs", GX2InitRegs},
    {"gx2", "GX2InitTextureRegs", GX2InitRegs},
    {"gx2", "GX2InitDepthBufferHiZEnable", GX2InitDepthBufferHiZEnable},
    {"gx2", "GX2CalcColorBufferAuxInfo", aux_info},
    {"gx2", "GX2CalcDepthBufferHiZInfo", aux_info},
    {"gx2", "GX2SetSurfaceSwizzle", GX2SetSurfaceSwizzle},
    {"gx2", "GX2InitSampler", GX2InitSampler},
    {"gx2", "GX2InitSamplerClamping", GX2InitSamplerClamping},
    {"gx2", "GX2InitSamplerXYFilter", GX2InitSamplerXYFilter},
    {"gx2", "GX2InitSamplerZMFilter", GX2InitSamplerZMFilter},
    {"gx2", "GX2InitSamplerBorderType", GX2InitSamplerBorderType},
    {"gx2", "GX2InitSamplerDepthCompare", GX2InitSamplerDepthCompare},
    {"gx2", "GX2InitSamplerLOD", GX2InitSamplerLOD},
    {"gx2", "GX2InitFetchShaderEx", GX2InitFetchShaderEx},
    {"gx2", "GX2GetVertexShaderGPRs", GX2GetShaderGPRs},
    {"gx2", "GX2GetPixelShaderGPRs", GX2GetShaderGPRs},
    {"gx2", "GX2GetGeometryShaderGPRs", GX2GetShaderGPRs},
    {"gx2", "GX2GetVertexShaderStackEntries", GX2GetShaderStackEntries},
    {"gx2", "GX2GetPixelShaderStackEntries", GX2GetShaderStackEntries},
    {"gx2", "GX2GetGeometryShaderStackEntries", GX2GetShaderStackEntries},
    {"gx2", "GX2CalcGeometryShaderInputRingBufferSize", GX2CalcRingBufferSize},
    {"gx2", "GX2CalcGeometryShaderOutputRingBufferSize", GX2CalcRingBufferSize},
    {"gx2", "GX2GetContextStateDisplayList", GX2GetContextStateDisplayList},
    {"gx2", "GX2Init", GX2Init},
    {"gx2", "GX2Shutdown", GX2Shutdown},
    {"gx2", "GX2Flush", GX2Flush},
    {"gx2", "GX2DrawDone", GX2DrawDone},
    {"gx2", "GX2TempGetGPUVersion", GX2TempGetGPUVersion},
    {"gx2", "GX2CalcTVSize", GX2CalcTVSize},
    {"gx2", "GX2CalcDRCSize", GX2CalcDRCSize},
    {"gx2", "GX2SetTVBuffer", GX2SetTVBuffer},
    {"gx2", "GX2SetDRCBuffer", GX2SetDRCBuffer},
    {"gx2", "GX2SetTVEnable", GX2SetTVEnable},
    {"gx2", "GX2SetDRCEnable", GX2SetDRCEnable},
    {"gx2", "GX2SetTVScale", GX2SetTVScale},
    {"gx2", "GX2SetDRCScale", GX2SetDRCScale},
    {"gx2", "GX2SetSwapInterval", GX2SetSwapInterval},
    {"gx2", "GX2WaitForVsync", GX2WaitForVsync},
    {"gx2", "GX2SwapScanBuffers", GX2SwapScanBuffers},
    {"gx2", "GX2GetSwapStatus", GX2GetSwapStatus},
    {"gx2", "GX2SampleTopGPUCycle", sample_gpu_cycle},
    {"gx2", "GX2SampleBottomGPUCycle", sample_gpu_cycle},
    {"gx2", "GX2GPUTimeToCPUTime", GX2GPUTimeToCPUTime},
};

}  // namespace

void provide_gx2() { rt::provide(kGx2); }

void set_present_sink(void (*sink)(uint32_t tv, uint32_t drc, uint64_t frame)) { g_present = sink; }

namespace gx2 {
uint64_t commands_recorded() { return g_recorded.load(std::memory_order_relaxed); }
void watch_address(uint32_t address) {
#if defined(_WIN32)
    watch::add(address);
#else
    (void)address;
#endif
}

const uint8_t* FrameMemory::find(uint32_t address, uint32_t size) const { return FrameMemory_find(*this, address, size); }

void set_renderer(void (*render)(const Frame&), bool (*capture)(const Frame&)) {
    g_capture = capture; g_renderer = render; }
std::vector<uint8_t> fetch_streams(uint32_t fetch_shader) {
    const std::lock_guard g(g_mutex);
    const auto it = g_fetch.find(fetch_shader);
    return it == g_fetch.end() ? std::vector<uint8_t>{} : it->second;
}
}  // namespace gx2

}  // namespace windwaker