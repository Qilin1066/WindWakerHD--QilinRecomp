// AX (snd_core), the Wii U's sound library: voices the game plays, mixed
// every audio frame (3 ms) into the television's output.
//
// Here: initialisation, the voices (acquired by priority, 96 of them), their
// sample data (16-bit and 8-bit PCM and DSP ADPCM, with loops), pitch
// (linear sample-rate conversion), volume and its ramp, and the mix of each
// voice into the television's channels (the main bus; front left and right,
// with the surround and centre channels folded in), at 32 kHz: AX's input
// rate, at which the console mixes its voices and runs the game's callbacks
// whichever renderer it outputs through (its 48 kHz one converts up after).
// The 32 kHz mix goes to the host, which converts it to the device's. The game's
// frame callbacks run on the runtime's AX thread before each mix, as the
// console runs them; then each device's final-mix callback gets the mix to
// read or change (the television's comes back to be played; the GamePad's
// is a copy, heard nowhere yet); the mix goes to the host's audio
// (set_audio_sink).
//
// Each voice goes through its low-pass and biquad filters (`ax_dsp.hpp`),
// then into the main bus and the three aux buses (A, B, C). Each aux bus
// with a callback (AXRegisterAuxCallback: the game's reverb and echo) has
// its mix handed to the callback, which changes it in place; what comes
// back joins the main mix at the bus's return volume. The callback's
// arguments are read from what this game's callback does with them: the
// channels' sample pointers (32-bit), the context, and {channels, samples
// a channel}.
//
// Not yet (each logged once, so what's missing is heard and read): the
// GamePad's own mix (and so its aux buses) and its virtual surround, the
// Wii Remote's speaker (there is none here), volume ramps on the buses.
//
// Names, structure layouts and enum values are from wut's headers (zlib
// licence) and the Wii's AX, whose documented structures it keeps. wut
// leaves the final-mix callback's argument untyped: its layout here is read
// from what this game's callback does with it (a pointer to the channels'
// sample pointers, the first being all of them end to end at a channel's
// length apart; the number of channels at +4; the samples a channel at +6).
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "ax_dsp.hpp"
#include "cafe.hpp"
#include "kernel.hpp"
#include "qilin/rt/system.hpp"

namespace windwaker {

using namespace qilin;

namespace {

constexpr uint32_t kVoices = 96, kVoiceSize = 0x58;
// AX's input rate and frame: what a voice's SRC ratio is against (the game
// plays its 32,000 Hz music streams at a ratio of exactly 1.0), and the
// samples a frame its callbacks are handed. At 48 kHz (144 samples a frame)
// the game's own mixing, which runs in its final-mix callback and fills
// each sample it's given from its sources at a 32 kHz step, played half as
// fast again and as much higher (Link's voice, every effect).
constexpr uint32_t kRate = 32000, kFrame = 96;  // 3 ms at 32 kHz
constexpr int32_t kOk = 0, kInvalidDevice = -1;

// AXVoice, as the program sees it: index 0x00, state 0x04, volume 0x08,
// renderer 0x0C, priority 0x1C, callback 0x20, userContext 0x24, offsets
// 0x34 (dataType u16, loop u16, loopOffset, endOffset, currentOffset, data),
// callbackEx 0x48, callbackReason 0x4C.
namespace field {
constexpr uint32_t index = 0x00, state = 0x04, volume = 0x08, priority = 0x1C, context = 0x24, offsets = 0x34,
                   callback_ex = 0x48;
}

enum Format : uint16_t { kAdpcm = 0, kPcm16 = 10, kPcm8 = 25 };

struct Voice {
    bool acquired = false, playing = false;
    uint32_t priority = 0, callback_ex = 0, context = 0;
    uint16_t format = kPcm16;
    bool loop = false;
    bool stream = false;  // AXSetVoiceType's stream type: a loop keeps the decoder's history
    uint32_t loop_offset = 0, end_offset = 0, current = 0;  // samples (ADPCM: nibbles), from data
    uint32_t data = 0;
    uint32_t ratio = 0x10000;  // 16.16
    uint32_t frac = 0;         // 0.16
    int16_t last[2] = {0, 0};  // the two most recent decoded samples, for interpolation
    uint16_t volume = 0x8000;  // 1.15
    int16_t delta = 0;
    float mix[2] = {0, 0};     // the main bus into left and right
    float aux[3][2] = {};      // aux A, B and C into left and right
    ax::Lpf lpf;
    ax::Biquad biquad;
    // ADPCM
    int16_t coefs[16] = {};
    uint16_t pred_scale = 0;
    int16_t hist[2] = {0, 0};
    uint16_t loop_pred_scale = 0;
    int16_t loop_hist[2] = {0, 0};
    uint32_t loops = 0;
};

bool ax_log();  // QILIN_AX_LOG (AXSetVoiceState's note)

std::mutex g_mutex;
bool g_initialised = false;
uint32_t g_renderer_rate = 48000;  // the renderer the game asked for (its output; the mix is at kRate either way)
uint32_t g_voice_base = 0;  // the AXVoice structures, in system memory
std::array<Voice, kVoices> g_voices;
std::vector<uint32_t> g_frame_callbacks;
constexpr uint32_t kDevices = 2, kFinalChannels = 2;  // the television and the GamePad; stereo (AXGetDeviceMode's answer)
std::array<uint32_t, kDevices> g_final_mix{};          // each device's final-mix callback, or 0
uint32_t g_final_data = 0;                             // the callbacks' argument, its pointers and samples, in system memory
std::atomic<int> g_user_protect{0};
void (*g_sink)(const int16_t*, size_t, unsigned) = nullptr;
std::set<std::string> g_logged;
// The aux buses: each device's three, with a callback (0 if none), its
// context, and the volume their result returns at (1.15).
constexpr uint32_t kAuxBuses = 3;
struct AuxBus {
    uint32_t callback = 0, context = 0;
    float return_volume = 1.0f;
};
std::array<std::array<AuxBus, kAuxBuses>, kDevices> g_aux{};
uint32_t g_aux_data = 0;  // the aux callbacks' arguments and samples, in system memory

void log_once(const char* what) {
    if (g_logged.insert(what).second) rt::log("AX: %s", what);
}

uint32_t voice_address(uint32_t i) { return g_voice_base + kVoiceSize * i; }
Voice& voice_of(rt::Cpu& c, uint32_t a, const char* call) {
    if (a < g_voice_base || a >= g_voice_base + kVoiceSize * kVoices || (a - g_voice_base) % kVoiceSize)
        rt::fatal(&c, "%s with %08X, which isn't one of AX's voices", call, a);
    return g_voices[(a - g_voice_base) / kVoiceSize];
}

// The voice's offsets and state, written back where the program reads them.
void publish(uint32_t i) {
    const Voice& v = g_voices[i];
    const uint32_t a = voice_address(i);
    rt::poke32(a + field::state, v.playing ? 1 : 0);
    rt::poke32(a + field::volume, v.volume);
    const uint32_t o = a + field::offsets;
    rt::poke16(o, v.format);
    rt::poke16(o + 2, v.loop ? 1 : 0);
    rt::poke32(o + 4, v.loop_offset);
    rt::poke32(o + 8, v.end_offset);
    rt::poke32(o + 12, v.current);
    rt::poke32(o + 16, v.data);
}

// ---------------------------------------------------------------- decoding

// The next sample of a voice, advancing it; false when it has ended.
bool next_sample(Voice& v, int16_t& out) {
    for (;;) {
        // Past the end: a looping voice goes on from its loop offset. Only
        // when the sample just played was the end's, as the DSP compares
        // the offset with the end's for equality: a stream that chains its
        // blocks (this game's music) points the loop offset at the next
        // block, beyond the end, and moves the end there once the voice has
        // jumped. Comparing with ">" jumped again on every sample after the
        // jump until the end moved: a stutter at every block (about every
        // half second), the "tapping" heard on the owner's PC.
        if (v.loop ? v.current == v.end_offset + 1 : v.current > v.end_offset) {
            if (!v.loop) return false;
            v.current = v.loop_offset;
            if (v.format == kAdpcm) {
                if (v.stream) {
                    v.pred_scale = rt::peek8(v.data + (v.current & ~15u) / 2);
                } else {
                    v.pred_scale = v.loop_pred_scale;
                    v.hist[0] = v.loop_hist[0], v.hist[1] = v.loop_hist[1];
                }
            }
            ++v.loops;
        }
        switch (v.format) {
        case kPcm16: {
            out = static_cast<int16_t>(rt::peek16(v.data + 2 * v.current));
            ++v.current;
            return true;
        }
        case kPcm8: {
            out = static_cast<int16_t>(static_cast<int8_t>(rt::peek8(v.data + v.current)) << 8);
            ++v.current;
            return true;
        }
        case kAdpcm: {
            // DSP ADPCM: 8-byte frames of a header (predictor, scale) and 14
            // nibbles; offsets count nibbles, two to a frame's header.
            const uint32_t n = v.current;
            if (n % 16 < 2) {
                if (n % 16 == 0) v.pred_scale = rt::peek8(v.data + n / 2);
                v.current = (n & ~15u) + 2;
                continue;
            }
            const uint8_t byte = rt::peek8(v.data + n / 2);
            int32_t nibble = (n & 1) ? (byte & 15) : (byte >> 4);
            if (nibble >= 8) nibble -= 16;
            const unsigned pred = (v.pred_scale >> 4) & 7, scale = v.pred_scale & 15;
            const int32_t c1 = v.coefs[2 * pred], c2 = v.coefs[2 * pred + 1];
            int32_t s = ((nibble << scale) << 11) + c1 * v.hist[0] + c2 * v.hist[1];
            s = std::clamp((s + 1024) >> 11, -32768, 32767);
            v.hist[1] = v.hist[0];
            v.hist[0] = static_cast<int16_t>(s);
            out = static_cast<int16_t>(s);
            ++v.current;
            // Past a frame's last nibble, on to the next frame's first: the
            // offset a program reads is always a sample's, never a header's.
            if (v.current % 16 == 0 && v.current <= v.end_offset) {
                v.pred_scale = rt::peek8(v.data + v.current / 2);
                v.current += 2;
            }
            return true;
        }
        default: return false;
        }
    }
}

// ---------------------------------------------------------------- the mixer

using Bus = std::array<int32_t, kFrame * 2>;  // left and right, interleaved
void mix_frame(Bus& out, std::array<Bus, kAuxBuses>& aux) {
    out.fill(0);
    for (Bus& b : aux) b.fill(0);
    for (uint32_t i = 0; i < kVoices; ++i) {
        Voice& v = g_voices[i];
        if (!v.acquired || !v.playing || !v.data) continue;
        const double step = static_cast<double>(v.ratio) / 65536.0;  // input samples an output sample (both at kRate)
        const uint32_t step16 = static_cast<uint32_t>(std::lround(step * 65536.0));
        bool ended = false;
        for (uint32_t k = 0; k < kFrame; ++k) {
            // Linear interpolation between the last two samples.
            const int32_t s = v.last[1] + ((v.last[0] - v.last[1]) * static_cast<int32_t>(v.frac >> 1) >> 15);
            const int32_t vol = std::clamp<int32_t>(v.volume + v.delta, 0, 0xFFFF);
            v.volume = static_cast<uint16_t>(vol);
            const int32_t sv = v.biquad.run(v.lpf.run(s)) * vol >> 15;
            out[2 * k] += static_cast<int32_t>(sv * v.mix[0]);
            out[2 * k + 1] += static_cast<int32_t>(sv * v.mix[1]);
            for (uint32_t b = 0; b < kAuxBuses; ++b) {
                if (v.aux[b][0] == 0 && v.aux[b][1] == 0) continue;
                aux[b][2 * k] += static_cast<int32_t>(sv * v.aux[b][0]);
                aux[b][2 * k + 1] += static_cast<int32_t>(sv * v.aux[b][1]);
            }
            v.frac += step16;
            while (v.frac >= 0x10000) {
                v.frac -= 0x10000;
                int16_t next = 0;
                if (!next_sample(v, next)) {
                    ended = true;
                    break;
                }
                v.last[1] = v.last[0];
                v.last[0] = next;
            }
            if (ended) break;
        }
        if (ended) v.playing = false;
        publish(i);
    }
}

// The AX thread: every 3 ms, the program's frame callbacks, then the mix.
void ax_main(rt::Cpu& c, void*) {
    using namespace std::chrono;
    auto next = kernel::Clock::now();
    const auto period = duration_cast<kernel::Clock::duration>(duration<double>(double(kFrame) / kRate));
    Bus mixed;
    std::array<Bus, kAuxBuses> aux;
    std::array<int16_t, kFrame * 2> pcm;
    for (;;) {
        next += period;
        if (next < kernel::Clock::now() - milliseconds(100)) next = kernel::Clock::now();  // after a pause: no catching up
        kernel::sleep_until(next);
        std::vector<uint32_t> callbacks;
        {
            const std::lock_guard g(g_mutex);
            callbacks = g_frame_callbacks;
        }
        for (uint32_t fn : callbacks) {
            c.lr = 0;
            rt::call(c, fn);
        }
        std::array<uint32_t, kDevices> final_mix;
        std::array<AuxBus, kAuxBuses> tv_aux;
        {
            const std::lock_guard g(g_mutex);
            mix_frame(mixed, aux);
            final_mix = g_final_mix;
            tv_aux = g_aux[0];
        }
        // The television's aux buses through the game's callbacks, then into the mix.
        for (uint32_t b = 0; b < kAuxBuses; ++b) {
            if (!tv_aux[b].callback) continue;
            // The channel pointers (16 bytes), the counts (8), then the samples.
            const uint32_t pointers = g_aux_data, info = g_aux_data + 0x10, samples = g_aux_data + 0x20;
            for (uint32_t ch = 0; ch < kFinalChannels; ++ch) rt::poke32(pointers + 4 * ch, samples + ch * kFrame * 4);
            rt::poke32(info, kFinalChannels);
            rt::poke32(info + 4, kFrame);
            for (uint32_t ch = 0; ch < kFinalChannels; ++ch)
                for (uint32_t k = 0; k < kFrame; ++k) rt::poke32(samples + (ch * kFrame + k) * 4, static_cast<uint32_t>(aux[b][2 * k + ch]));
            c.lr = 0;
            c.r[3] = pointers, c.r[4] = tv_aux[b].context, c.r[5] = info;
            rt::call(c, tv_aux[b].callback);
            const float back = tv_aux[b].return_volume;
            for (uint32_t ch = 0; ch < kFinalChannels; ++ch)
                for (uint32_t k = 0; k < kFrame; ++k)
                    mixed[2 * k + ch] += static_cast<int32_t>(static_cast<int32_t>(rt::peek32(samples + (ch * kFrame + k) * 4)) * back);
        }
        for (uint32_t device = kDevices; device-- > 0;) {  // the GamePad's first, so the television's is what's left
            if (!final_mix[device]) continue;
            // The argument (16 bytes), the channel pointers (one used: the
            // channels lie end to end), then the samples, 32-bit.
            const uint32_t samples = g_final_data + 0x20;
            rt::poke32(g_final_data, g_final_data + 0x10);
            rt::poke16(g_final_data + 4, kFinalChannels);
            rt::poke16(g_final_data + 6, kFrame);
            rt::poke16(g_final_data + 8, 1);
            rt::poke16(g_final_data + 10, kFinalChannels);
            for (uint32_t ch = 0; ch < kFinalChannels; ++ch) rt::poke32(g_final_data + 0x10 + 4 * ch, samples + ch * kFrame * 4);
            for (uint32_t ch = 0; ch < kFinalChannels; ++ch)
                for (uint32_t k = 0; k < kFrame; ++k)
                    rt::poke32(samples + (ch * kFrame + k) * 4, static_cast<uint32_t>(mixed[2 * k + ch]));
            c.lr = 0;
            c.r[3] = g_final_data;
            rt::call(c, final_mix[device]);
            if (device == 0) {
                // QILIN_AX_LOG: how loud the mix was before the game's final-mix callback and
                // how much it changed it, over five seconds (whether the game mixes its own sound there).
                static double before = 0, change = 0;
                static uint64_t frames = 0;
                for (uint32_t ch = 0; ch < kFinalChannels; ++ch)
                    for (uint32_t k = 0; k < kFrame; ++k) {
                        const int32_t now = static_cast<int32_t>(rt::peek32(samples + (ch * kFrame + k) * 4));
                        if (ax_log()) {
                            before += double(mixed[2 * k + ch]) * mixed[2 * k + ch];
                            change += double(now - mixed[2 * k + ch]) * (now - mixed[2 * k + ch]);
                        }
                        mixed[2 * k + ch] = now;
                    }
                if (ax_log() && ++frames % (5000 / 3) == 0) {
                    const double n = double(frames) * kFrame * kFinalChannels;
                    rt::log("AX: the final mix, five seconds: %.0f RMS from the voices, %.0f RMS added or changed by the game's callback",
                            std::sqrt(before / n), std::sqrt(change / n));
                    before = change = 0, frames = 0;
                }
            }
        }
        for (size_t k = 0; k < mixed.size(); ++k) pcm[k] = static_cast<int16_t>(std::clamp(mixed[k], -32768, 32767));
        if (g_sink) g_sink(pcm.data(), kFrame, kRate);
    }
}

// ---------------------------------------------------------------- initialisation

void start(rt::Cpu& c, uint32_t renderer) {
    const std::lock_guard g(g_mutex);
    if (g_initialised) return;
    // The renderer (0: 32 kHz, 1: 48 kHz) is the output's rate; the voices
    // and the game's callbacks run at kRate either way (kRate's note).
    g_renderer_rate = renderer == 0 ? 32000 : 48000;
    g_voice_base = kernel::system_alloc(kVoiceSize * kVoices, 8);
    g_final_data = kernel::system_alloc(0x20 + kFinalChannels * kFrame * 4, 32);
    g_aux_data = kernel::system_alloc(0x20 + kFinalChannels * kFrame * 4, 32);
    std::memset(rt::guest_ptr(g_voice_base), 0, kVoiceSize * kVoices);
    for (uint32_t i = 0; i < kVoices; ++i) {
        g_voices[i] = Voice{};
        rt::poke32(voice_address(i) + field::index, i);
    }
    g_initialised = true;
    kernel::create_system_thread("AX", 0, kernel::kAffinityAny, ax_main, nullptr, 64 * 1024);
    rt::log("AX: started (the game's renderer %u Hz; voices and callbacks at %u Hz in 3 ms frames of %u samples)", g_renderer_rate, kRate, kFrame);
    (void)c;
}

void AXInit(rt::Cpu& c) { start(c, 1); }
// void AXInitWithParams(AXInitParams*): renderer 0x00 (32 or 48 kHz), pipeline 0x08.
void AXInitWithParams(rt::Cpu& c) { start(c, c.r[3] ? rt::peek32(c.r[3]) : 1); }
void AXQuit(rt::Cpu&) {}
void AXIsInit(rt::Cpu& c) { c.r[3] = g_initialised ? 1 : 0; }
void AXInitProfile(rt::Cpu&) {}
void AXGetSwapProfile(rt::Cpu& c) { c.r[3] = 0; }
void AXGetInputSamplesPerFrame(rt::Cpu& c) { c.r[3] = kFrame; }
void AXGetInputSamplesPerSec(rt::Cpu& c) { c.r[3] = kRate; }
void AXGetMaxVoices(rt::Cpu& c) { c.r[3] = kVoices; }
void ok(rt::Cpu& c) { c.r[3] = kOk; }

// AXResult AXRegisterAppFrameCallback(AXFrameCallback), and Deregister.
void AXRegisterAppFrameCallback(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    g_frame_callbacks.push_back(c.r[3]);
    c.r[3] = kOk;
}
void AXDeregisterAppFrameCallback(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    std::erase(g_frame_callbacks, c.r[3]);
    c.r[3] = kOk;
}

// AXUserBegin/End: the program's changes to voices are made whole between
// them; here every change is made under the mixer's lock, so they only count.
void AXUserBegin(rt::Cpu& c) { c.r[3] = static_cast<uint32_t>(++g_user_protect); }
void AXUserEnd(rt::Cpu& c) { c.r[3] = static_cast<uint32_t>(--g_user_protect); }
void AXUserIsProtected(rt::Cpu& c) { c.r[3] = g_user_protect > 0 ? 1 : 0; }

// ---------------------------------------------------------------- voices

// AXVoice* AXAcquireVoiceEx(uint32_t priority, AXVoiceCallbackExFn, void* context):
// a free voice, else the lowest-priority one below `priority`, taken from
// its owner (whose callback says so); null if neither.
void AXAcquireVoiceEx(rt::Cpu& c) {
    const uint32_t priority = c.r[3], callback = c.r[4], context = c.r[5];
    std::optional<uint32_t> taken, dropped_callback;
    uint32_t dropped_context = 0, dropped_voice = 0;
    {
        const std::lock_guard g(g_mutex);
        if (!g_initialised) rt::fatal(&c, "AXAcquireVoiceEx before AXInit");
        for (uint32_t i = 0; i < kVoices && !taken; ++i)
            if (!g_voices[i].acquired) taken = i;
        if (!taken) {
            uint32_t lowest = priority;
            for (uint32_t i = 0; i < kVoices; ++i)
                if (g_voices[i].priority < lowest) lowest = g_voices[i].priority, taken = i;
            if (taken) {
                Voice& old = g_voices[*taken];
                if (old.callback_ex) {
                    dropped_callback = old.callback_ex;
                    dropped_context = old.context;
                    dropped_voice = voice_address(*taken);
                }
            }
        }
        if (taken) {
            Voice& v = g_voices[*taken];
            v = Voice{};
            v.acquired = true;
            v.priority = priority, v.callback_ex = callback, v.context = context;
            const uint32_t a = voice_address(*taken);
            rt::poke32(a + field::priority, priority);
            rt::poke32(a + field::callback_ex, callback);
            rt::poke32(a + field::context, context);
            publish(*taken);
        }
    }
    if (dropped_callback) {  // the previous owner hears it lost the voice
        const uint32_t saved_lr = c.lr;
        c.r[3] = dropped_voice, c.r[4] = dropped_context, c.r[5] = 0;
        rt::call(c, *dropped_callback);
        c.lr = saved_lr;
    }
    c.r[3] = taken ? voice_address(*taken) : 0;
}
void AXFreeVoice(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    Voice& v = voice_of(c, c.r[3], "AXFreeVoice");
    v = Voice{};
    publish((c.r[3] - g_voice_base) / kVoiceSize);
}
void AXSetVoicePriority(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    voice_of(c, c.r[3], "AXSetVoicePriority").priority = c.r[4];
    rt::poke32(c.r[3] + field::priority, c.r[4]);
}

// QILIN_AX_LOG=1: each voice started logged (its format, whether it is a
// stream, its rate ratio, and the game's function that started it), the
// first 600: what plays at which rate.
bool ax_log() {
    static const bool on = [] {
        const char* e = std::getenv("QILIN_AX_LOG");
        return e && *e && *e != '0';
    }();
    return on;
}

// void AXSetVoiceState(AXVoice*, AXVoiceState): 0 stopped, 1 playing.
void AXSetVoiceState(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    Voice& v = voice_of(c, c.r[3], "AXSetVoiceState");
    if (ax_log() && c.r[4] != 0 && !v.playing) {
        static int logged = 0;
        if (logged++ < 600)
            rt::log("AX: voice %u starts: format %u%s, ratio %.4f, from %08X", (c.r[3] - g_voice_base) / kVoiceSize, v.format,
                    v.stream ? " (stream)" : "", v.ratio / 65536.0, c.lr);
    }
    v.playing = c.r[4] != 0;
    publish((c.r[3] - g_voice_base) / kVoiceSize);
}
// void AXSetVoiceType(AXVoice*, type): 1 is a stream, whose ADPCM goes on
// across a loop with the history it has (the blocks are one stream), the
// predictor and scale from the frame it jumps to; any other type takes the
// loop's own context (AXSetVoiceAdpcmLoop).
void AXSetVoiceType(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    voice_of(c, c.r[3], "AXSetVoiceType").stream = c.r[4] == 1;
}

// void AXSetVoiceOffsets(AXVoice*, AXVoiceOffsets*)
void AXSetVoiceOffsets(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    Voice& v = voice_of(c, c.r[3], "AXSetVoiceOffsets");
    const uint32_t o = c.r[4];
    v.format = rt::peek16(o);
    if (v.format != kAdpcm && v.format != kPcm16 && v.format != kPcm8)
        rt::fatal(&c, "AXSetVoiceOffsets with sample format %u, which isn't one", v.format);
    v.loop = rt::peek16(o + 2) != 0;
    v.loop_offset = rt::peek32(o + 4), v.end_offset = rt::peek32(o + 8), v.current = rt::peek32(o + 12);
    v.data = rt::peek32(o + 16);
    v.frac = 0;
    v.last[0] = v.last[1] = 0;
    publish((c.r[3] - g_voice_base) / kVoiceSize);
}
void AXGetVoiceOffsets(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    const Voice& v = voice_of(c, c.r[3], "AXGetVoiceOffsets");
    const uint32_t o = c.r[4];
    rt::poke16(o, v.format);
    rt::poke16(o + 2, v.loop ? 1 : 0);
    rt::poke32(o + 4, v.loop_offset);
    rt::poke32(o + 8, v.end_offset);
    rt::poke32(o + 12, v.current);
    rt::poke32(o + 16, v.data);
}
// The ...Ex forms count the offset from `samples`, which may be another
// address than the voice's data: converted to an offset from the data.
uint32_t from_data(rt::Cpu& c, const Voice& v, uint32_t offset, uint32_t samples, const char* call) {
    if (samples == v.data) return offset;
    const uint32_t bytes = samples - v.data;
    switch (v.format) {
    case kPcm16:
        if (bytes % 2) rt::fatal(&c, "%s with samples at %08X, half a sample from the voice's (%08X)", call, samples, v.data);
        return offset + bytes / 2;
    case kPcm8: return offset + bytes;
    default: return offset + bytes * 2;  // ADPCM: nibbles
    }
}
void AXSetVoiceLoop(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    voice_of(c, c.r[3], "AXSetVoiceLoop").loop = c.r[4] != 0;
}
// void AXSetVoiceLoopOffsetEx(AXVoice*, uint32_t offset, const void* samples), and End's.
void AXSetVoiceLoopOffsetEx(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    Voice& v = voice_of(c, c.r[3], "AXSetVoiceLoopOffsetEx");
    v.loop_offset = from_data(c, v, c.r[4], c.r[5], "AXSetVoiceLoopOffsetEx");
}
void AXSetVoiceEndOffsetEx(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    Voice& v = voice_of(c, c.r[3], "AXSetVoiceEndOffsetEx");
    v.end_offset = from_data(c, v, c.r[4], c.r[5], "AXSetVoiceEndOffsetEx");
}
// uint32_t AXGetVoiceCurrentOffsetEx(AXVoice*, const void* samples)
void AXGetVoiceCurrentOffsetEx(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    const Voice& v = voice_of(c, c.r[3], "AXGetVoiceCurrentOffsetEx");
    c.r[3] = v.current - from_data(c, v, 0, c.r[4], "AXGetVoiceCurrentOffsetEx");
}
void AXGetVoiceLoopCount(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    c.r[3] = voice_of(c, c.r[3], "AXGetVoiceLoopCount").loops;
}

// void AXSetVoiceAdpcm(AXVoice*, AXVoiceAdpcm*): coefficients[16] 0x00, gain 0x20, predScale 0x22, prev[2] 0x24.
void AXSetVoiceAdpcm(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    Voice& v = voice_of(c, c.r[3], "AXSetVoiceAdpcm");
    const uint32_t a = c.r[4];
    for (int i = 0; i < 16; ++i) v.coefs[i] = static_cast<int16_t>(rt::peek16(a + 2 * i));
    v.pred_scale = rt::peek16(a + 0x22);
    v.hist[0] = static_cast<int16_t>(rt::peek16(a + 0x24));
    v.hist[1] = static_cast<int16_t>(rt::peek16(a + 0x26));
}
// void AXSetVoiceAdpcmLoop(AXVoice*, AXVoiceAdpcmLoopData*): predScale, prev[2].
void AXSetVoiceAdpcmLoop(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    Voice& v = voice_of(c, c.r[3], "AXSetVoiceAdpcmLoop");
    v.loop_pred_scale = rt::peek16(c.r[4]);
    v.loop_hist[0] = static_cast<int16_t>(rt::peek16(c.r[4] + 2));
    v.loop_hist[1] = static_cast<int16_t>(rt::peek16(c.r[4] + 4));
}

// void AXSetVoiceSrc(AXVoice*, AXVoiceSrc*): ratio (16.16), currentOffsetFrac, lastSample[4].
void AXSetVoiceSrc(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    Voice& v = voice_of(c, c.r[3], "AXSetVoiceSrc");
    v.ratio = rt::peek32(c.r[4]);
    v.frac = rt::peek16(c.r[4] + 4);
}
// AXVoiceSrcRatioResult AXSetVoiceSrcRatio(AXVoice*, float ratio)
void AXSetVoiceSrcRatio(rt::Cpu& c) {
    const double ratio = c.ps0[1];
    if (ratio < 0) {
        c.r[3] = static_cast<uint32_t>(-1);
        return;
    }
    const std::lock_guard g(g_mutex);
    voice_of(c, c.r[3], "AXSetVoiceSrcRatio").ratio = static_cast<uint32_t>(std::lround(std::min(ratio, 8.0) * 65536.0));
    c.r[3] = 0;
}
void AXSetVoiceSrcType(rt::Cpu&) {}  // every voice is resampled linearly here

// void AXSetVoiceVe(AXVoice*, AXVoiceVeData*): volume (1.15), delta per sample.
void AXSetVoiceVe(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    Voice& v = voice_of(c, c.r[3], "AXSetVoiceVe");
    v.volume = rt::peek16(c.r[4]);
    v.delta = static_cast<int16_t>(rt::peek16(c.r[4] + 2));
}

// AXResult AXSetVoiceDeviceMix(AXVoice*, AXDeviceType, uint32_t id, AXVoiceDeviceMixData* mix):
// one AXVoiceDeviceMixData per channel (the television's six: front left,
// front right, surround left and right, centre, sub), each four buses
// (main, aux A, B, C) of a volume (1.15) and a delta. The main bus of the
// front channels goes to the speakers, the surrounds and centre folded into them.
void AXSetVoiceDeviceMix(rt::Cpu& c) {
    const uint32_t device = c.r[4], mix = c.r[6];
    if (device > 2) {
        c.r[3] = static_cast<uint32_t>(kInvalidDevice);
        return;
    }
    if (device != 0) {  // the GamePad's speakers and the Wii Remote's: not heard here
        log_once("the GamePad's own mix isn't played (the television's is)");
        c.r[3] = kOk;
        return;
    }
    const std::lock_guard g(g_mutex);
    Voice& v = voice_of(c, c.r[3], "AXSetVoiceDeviceMix");
    auto bus = [&](uint32_t channel, uint32_t b) { return rt::peek16(mix + 16 * channel + 4 * b) / 32768.0f; };
    const float centre = bus(4, 0) * 0.7071f;
    v.mix[0] = std::min(bus(0, 0) + bus(2, 0) * 0.7071f + centre, 2.0f);
    v.mix[1] = std::min(bus(1, 0) + bus(3, 0) * 0.7071f + centre, 2.0f);
    for (uint32_t b = 0; b < kAuxBuses; ++b) {
        const float c4 = bus(4, b + 1) * 0.7071f;
        v.aux[b][0] = std::min(bus(0, b + 1) + bus(2, b + 1) * 0.7071f + c4, 2.0f);
        v.aux[b][1] = std::min(bus(1, b + 1) + bus(3, b + 1) * 0.7071f + c4, 2.0f);
    }
    c.r[3] = kOk;
}

// ---------------------------------------------------------------- what's not here yet, said once

// void AXSetVoiceLpf(AXVoice*, AXPBLPF*): on 0x0, yn1 0x2, a0 0x4, b0 0x6.
void AXSetVoiceLpf(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    Voice& v = voice_of(c, c.r[3], "AXSetVoiceLpf");
    const uint32_t a = c.r[4];
    const uint16_t on = rt::peek16(a);
    if (on > ax::kLpfOn) rt::fatal(&c, "AXSetVoiceLpf with on = %u, which isn't 0 or 1", on);
    v.lpf.on = on == ax::kLpfOn;
    v.lpf.y1 = static_cast<int16_t>(rt::peek16(a + 2));
    v.lpf.a0 = rt::peek16(a + 4), v.lpf.b0 = rt::peek16(a + 6);
    if (ax_log() && v.lpf.on) {
        static int logged = 0;
        if (logged++ < 40) rt::log("AX: voice %u's low-pass on: a0 %04X b0 %04X", (c.r[3] - g_voice_base) / kVoiceSize, v.lpf.a0, v.lpf.b0);
    }
}
// void AXSetVoiceLpfCoefs(AXVoice*, uint16_t a0, uint16_t b0)
void AXSetVoiceLpfCoefs(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    Voice& v = voice_of(c, c.r[3], "AXSetVoiceLpfCoefs");
    v.lpf.a0 = c.r[4] & 0xFFFF, v.lpf.b0 = c.r[5] & 0xFFFF;
}
// void AXSetVoiceBiquad(AXVoice*, AXPBBIQUAD*): on 0x0, xn1, xn2, yn1, yn2, b0 0xA, b1, b2, a1, a2.
void AXSetVoiceBiquad(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    Voice& v = voice_of(c, c.r[3], "AXSetVoiceBiquad");
    const uint32_t a = c.r[4];
    const uint16_t on = rt::peek16(a);
    if (on != 0 && on != ax::kBiquadOn) rt::fatal(&c, "AXSetVoiceBiquad with on = %u, which isn't 0 or 2", on);
    const auto s16 = [&](uint32_t off) { return static_cast<int32_t>(static_cast<int16_t>(rt::peek16(a + off))); };
    v.biquad.on = on == ax::kBiquadOn;
    v.biquad.x1 = s16(2), v.biquad.x2 = s16(4), v.biquad.y1 = s16(6), v.biquad.y2 = s16(8);
    v.biquad.b0 = s16(10), v.biquad.b1 = s16(12), v.biquad.b2 = s16(14), v.biquad.a1 = s16(16), v.biquad.a2 = s16(18);
    if (ax_log() && v.biquad.on) {
        static int logged = 0;
        if (logged++ < 40)
            rt::log("AX: voice %u's biquad on: b %d %d %d, a %d %d", (c.r[3] - g_voice_base) / kVoiceSize, v.biquad.b0, v.biquad.b1,
                    v.biquad.b2, v.biquad.a1, v.biquad.a2);
    }
}
// void AXSetVoiceBiquadCoefs(AXVoice*, uint16_t b0, b1, b2, a1, a2)
void AXSetVoiceBiquadCoefs(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    Voice& v = voice_of(c, c.r[3], "AXSetVoiceBiquadCoefs");
    const auto s16 = [](uint32_t r) { return static_cast<int32_t>(static_cast<int16_t>(r & 0xFFFF)); };
    v.biquad.b0 = s16(c.r[4]), v.biquad.b1 = s16(c.r[5]), v.biquad.b2 = s16(c.r[6]), v.biquad.a1 = s16(c.r[7]), v.biquad.a2 = s16(c.r[8]);
}
// void AXDecodeAdpcmData(const void* data, state*, int32_t samples, int16_t* out):
// DSP ADPCM decoded by the CPU (the game decodes its streams' first frames
// this way). The state's layout is read from the game's call, which builds
// it on its stack: the offsets in nibbles from `data` as 32-bit words
// (current 0x18), then the console's ADPCM block: coefficients[16] 0x1C,
// gain 0x3C, predictor and scale 0x3E, yn1 0x40, yn2 0x42. Frame headers met
// on the way (every 16 nibbles) set the predictor and scale; the state isn't
// written back (the game advances it itself, from the samples).
void AXDecodeAdpcmData(rt::Cpu& c) {
    const uint32_t data = c.r[3], st = c.r[4], out = c.r[6];
    const int32_t count = static_cast<int32_t>(c.r[5]);
    if (count < 0 || count > 0x100000) rt::fatal(&c, "AXDecodeAdpcmData for %d samples", count);
    int16_t coefs[16];
    for (int i = 0; i < 16; ++i) coefs[i] = static_cast<int16_t>(rt::peek16(st + 0x1C + 2 * i));
    uint16_t pred_scale = rt::peek16(st + 0x3E);
    int32_t h1 = static_cast<int16_t>(rt::peek16(st + 0x40)), h2 = static_cast<int16_t>(rt::peek16(st + 0x42));
    uint32_t n = rt::peek32(st + 0x18);
    for (int32_t k = 0; k < count; ++k) {
        if (n % 16 < 2) {  // a frame's header
            pred_scale = rt::peek8(data + (n & ~15u) / 2);
            n = (n & ~15u) + 2;
        }
        const uint8_t byte = rt::peek8(data + n / 2);
        int32_t nibble = (n & 1) ? (byte & 15) : (byte >> 4);
        if (nibble >= 8) nibble -= 16;
        const unsigned pred = (pred_scale >> 4) & 7, scale = pred_scale & 15;
        int32_t v = ((nibble << scale) << 11) + coefs[2 * pred] * h1 + coefs[2 * pred + 1] * h2;
        v = std::clamp((v + 1024) >> 11, -32768, 32767);
        h2 = h1, h1 = v;
        rt::poke16(out + 2 * static_cast<uint32_t>(k), static_cast<uint16_t>(v));
        ++n;
    }
}
// The Wii Remote speaker's filter: there's no remote here.
void remote_filter(rt::Cpu& c) { c.r[3] = kOk; }
// void AXComputeLpfCoefs(uint16_t freq, uint16_t* a0, uint16_t* b0): a one-pole
// low-pass at `freq` Hz, as the Wii's AX computes it (b0 = 1 - a0).
void AXComputeLpfCoefs(rt::Cpu& c) {
    const double x = std::exp(-2.0 * 3.14159265358979 * std::max<uint32_t>(c.r[3], 1) / 32000.0);
    const uint16_t a0 = static_cast<uint16_t>(std::lround(std::clamp(1.0 - x, 0.0, 1.0) * 32767));
    if (c.r[4]) rt::poke16(c.r[4], a0);
    if (c.r[5]) rt::poke16(c.r[5], static_cast<uint16_t>(32767 - a0));
}
// AXResult AXRegisterAuxCallback(AXDeviceType, uint32_t id, uint32_t bus, AXAuxCallback, void* context):
// bus 0-2 for aux A-C (read from the game's calls; wut leaves the middle two
// unnamed). A callback of 0 removes it.
void AXRegisterAuxCallback(rt::Cpu& c) {
    const uint32_t device = c.r[3], id = c.r[4], bus = c.r[5];
    if (device >= kDevices || bus >= kAuxBuses) {
        c.r[3] = static_cast<uint32_t>(kInvalidDevice);
        return;
    }
    if (id != 0) rt::fatal(&c, "AXRegisterAuxCallback for device %u's output %u: only output 0 is known", device, id);
    if (device != 0 && c.r[6]) log_once("the GamePad's aux buses aren't run (its own mix isn't played)");
    const std::lock_guard g(g_mutex);
    g_aux[device][bus].callback = c.r[6];
    g_aux[device][bus].context = c.r[7];
    if (ax_log()) rt::log("AX: device %u's aux bus %u: callback %08X, context %08X", device, bus, c.r[6], c.r[7]);
    c.r[3] = kOk;
}
// AXResult AXSetAuxReturnVolume(AXDeviceType, uint32_t id, uint32_t bus, uint16_t volume): 1.15.
void AXSetAuxReturnVolume(rt::Cpu& c) {
    const uint32_t device = c.r[3], bus = c.r[5];
    if (device >= kDevices || bus >= kAuxBuses) {
        c.r[3] = static_cast<uint32_t>(kInvalidDevice);
        return;
    }
    const std::lock_guard g(g_mutex);
    g_aux[device][bus].return_volume = static_cast<float>(c.r[6] & 0xFFFF) / 32768.0f;
    if (ax_log()) rt::log("AX: device %u's aux bus %u: return volume %04X", device, bus, c.r[6] & 0xFFFF);
    c.r[3] = kOk;
}
// AXResult AXRegisterDeviceFinalMixCallback(AXDeviceType, AXDeviceFinalMixCallback): 0 removes it.
void AXRegisterDeviceFinalMixCallback(rt::Cpu& c) {
    if (c.r[3] >= kDevices) {
        c.r[3] = static_cast<uint32_t>(kInvalidDevice);
        return;
    }
    const std::lock_guard g(g_mutex);
    g_final_mix[c.r[3]] = c.r[4];
    c.r[3] = kOk;
}
// AXResult AXGetDeviceFinalMixCallback(AXDeviceType, AXDeviceFinalMixCallback*)
void AXGetDeviceFinalMixCallback(rt::Cpu& c) {
    if (c.r[3] >= kDevices) {
        c.r[3] = static_cast<uint32_t>(kInvalidDevice);
        return;
    }
    const std::lock_guard g(g_mutex);
    if (c.r[4]) rt::poke32(c.r[4], g_final_mix[c.r[3]]);
    c.r[3] = kOk;
}
// AXResult AXGetDeviceMode(AXDeviceType, AXDeviceMode*): stereo for the television.
void AXGetDeviceMode(rt::Cpu& c) {
    if (c.r[4]) rt::poke32(c.r[4], 0);
    c.r[3] = kOk;
}
void drc_surround(rt::Cpu& c) { c.r[3] = kOk; }  // the GamePad's virtual surround: its speakers aren't heard
// The Wii Remote's speaker: there's no remote here.
void AXRmtGetSamplesLeft(rt::Cpu& c) { c.r[3] = 0; }
void AXRmtGetSamples(rt::Cpu& c) { c.r[3] = 0; }
void AXRmtAdvancePtr(rt::Cpu& c) { c.r[3] = 0; }
void nothing(rt::Cpu&) {}

const rt::NativeEntry kAx[] = {
    {"snd_core", "AXInit", AXInit},
    {"snd_core", "AXInitWithParams", AXInitWithParams},
    {"snd_core", "AXQuit", AXQuit},
    {"snd_core", "AXIsInit", AXIsInit},
    {"snd_core", "AXInitProfile", AXInitProfile},
    {"snd_core", "AXGetSwapProfile", AXGetSwapProfile},
    {"snd_core", "AXGetInputSamplesPerFrame", AXGetInputSamplesPerFrame},
    {"snd_core", "AXGetInputSamplesPerSec", AXGetInputSamplesPerSec},
    {"snd_core", "AXGetMaxVoices", AXGetMaxVoices},
    {"snd_core", "AXRegisterAppFrameCallback", AXRegisterAppFrameCallback},
    {"snd_core", "AXDeregisterAppFrameCallback", AXDeregisterAppFrameCallback},
    {"snd_core", "AXUserBegin", AXUserBegin},
    {"snd_core", "AXUserEnd", AXUserEnd},
    {"snd_core", "AXUserIsProtected", AXUserIsProtected},
    {"snd_core", "AXAcquireVoiceEx", AXAcquireVoiceEx},
    {"snd_core", "AXFreeVoice", AXFreeVoice},
    {"snd_core", "AXSetVoicePriority", AXSetVoicePriority},
    {"snd_core", "AXSetVoiceState", AXSetVoiceState},
    {"snd_core", "AXSetVoiceType", AXSetVoiceType},
    {"snd_core", "AXSetVoiceOffsets", AXSetVoiceOffsets},
    {"snd_core", "AXGetVoiceOffsets", AXGetVoiceOffsets},
    {"snd_core", "AXSetVoiceLoop", AXSetVoiceLoop},
    {"snd_core", "AXSetVoiceLoopOffsetEx", AXSetVoiceLoopOffsetEx},
    {"snd_core", "AXSetVoiceEndOffsetEx", AXSetVoiceEndOffsetEx},
    {"snd_core", "AXGetVoiceCurrentOffsetEx", AXGetVoiceCurrentOffsetEx},
    {"snd_core", "AXGetVoiceLoopCount", AXGetVoiceLoopCount},
    {"snd_core", "AXSetVoiceAdpcm", AXSetVoiceAdpcm},
    {"snd_core", "AXSetVoiceAdpcmLoop", AXSetVoiceAdpcmLoop},
    {"snd_core", "AXSetVoiceSrc", AXSetVoiceSrc},
    {"snd_core", "AXSetVoiceSrcRatio", AXSetVoiceSrcRatio},
    {"snd_core", "AXSetVoiceSrcType", AXSetVoiceSrcType},
    {"snd_core", "AXSetVoiceVe", AXSetVoiceVe},
    {"snd_core", "AXSetVoiceDeviceMix", AXSetVoiceDeviceMix},
    {"snd_core", "AXSetVoiceLpf", AXSetVoiceLpf},
    {"snd_core", "AXSetVoiceLpfCoefs", AXSetVoiceLpfCoefs},
    {"snd_core", "AXSetVoiceBiquad", AXSetVoiceBiquad},
    {"snd_core", "AXSetVoiceBiquadCoefs", AXSetVoiceBiquadCoefs},
    {"snd_core", "AXSetVoiceRmtIIR", remote_filter},
    {"snd_core", "AXSetVoiceRmtIIRCoefs", remote_filter},
    {"snd_core", "AXSetVoiceRmtOn", nothing},
    {"snd_core", "AXSetVoiceMixerSelect", nothing},
    {"snd_core", "AXSetDefaultMixerSelect", ok},
    {"snd_core", "AXComputeLpfCoefs", AXComputeLpfCoefs},
    {"snd_core", "AXDecodeAdpcmData", AXDecodeAdpcmData},
    {"snd_core", "AXRegisterAuxCallback", AXRegisterAuxCallback},
    {"snd_core", "AXSetAuxReturnVolume", AXSetAuxReturnVolume},
    {"snd_core", "AXRegisterDeviceFinalMixCallback", AXRegisterDeviceFinalMixCallback},
    {"snd_core", "AXGetDeviceFinalMixCallback", AXGetDeviceFinalMixCallback},
    {"snd_core", "AXGetDeviceMode", AXGetDeviceMode},
    {"snd_core", "AXSetDeviceCompressor", ok},
    {"snd_core", "AXSetDeviceLinearUpsampler", ok},
    {"snd_core", "AXSetDeviceUpsampleStage", ok},
    {"snd_core", "AXSetDRCVSMode", drc_surround},
    {"snd_core", "AXSetDRCVSDownmixBalance", drc_surround},
    {"snd_core", "AXSetDRCVSLC", drc_surround},
    {"snd_core", "AXSetDRCVSOutputGain", drc_surround},
    {"snd_core", "AXSetDRCVSSpeakerPosition", drc_surround},
    {"snd_core", "AXSetDRCVSSurroundDepth", drc_surround},
    {"snd_core", "AXSetDRCVSSurroundLevelGain", drc_surround},
    {"snd_core", "DRCVS_Process", drc_surround},
    {"snd_core", "DRCVS_SetOutputMode", drc_surround},
    {"snd_core", "AXRmtGetSamplesLeft", AXRmtGetSamplesLeft},
    {"snd_core", "AXRmtGetSamples", AXRmtGetSamples},
    {"snd_core", "AXRmtAdvancePtr", AXRmtAdvancePtr},
};

}  // namespace

void set_audio_sink(void (*sink)(const int16_t*, size_t, unsigned)) { g_sink = sink; }

void provide_ax() { rt::provide(kAx); }

}  // namespace windwaker
