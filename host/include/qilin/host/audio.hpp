// Sound out: interleaved 16-bit stereo through an SDL audio stream on the
// default playback device.
//
// The guest makes sound by the host's clock and the sound card plays it by its
// own crystal; the two differ by up to a few hundred parts per million, so a
// plain queue slowly fills (latency creeps up) or drains (gaps). push() keeps
// the queue near kTargetMs by playing up to 0.5% faster or slower (a pitch
// change far below hearing), steered by the queue's smoothed length. Only a
// stall that leaves more than kDropMs queued drops sound.
//
// Nothing here stops the game: with no playback device at the start, or one
// that fails later, the sound pushed is let go, the output says so
// (take_notes) and opens a device again when it can. push() and take_notes()
// are one thread's at a time (the mixer's); set_volume, playing() and
// take_stats() may be called from any.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct SDL_AudioStream;

namespace qilin::host {

class AudioOut {
public:
    static constexpr double kTargetMs = 40.0;  // queued sound aimed for: the latency it adds
    static constexpr double kDropMs = 200.0;   // more than this queued (a stall): drop it

    // On the system's default playback device. With no playback device at all
    // it is silent (playing() is false) and tries again every three seconds.
    AudioOut();
    // Whether there is a device playing what is pushed.
    bool playing() const { return playing_.load(std::memory_order_relaxed); }
    // What happened to the output since the last call, for the log: no
    // device, one lost, one found again.
    std::vector<std::string> take_notes();
    // Loudness, 0 to 100% of the sound as made, or silent (`muted`); from the next push.
    void set_volume(unsigned percent, bool muted = false);
    ~AudioOut();
    AudioOut(const AudioOut&) = delete;
    AudioOut& operator=(const AudioOut&) = delete;

    // Queue `frames` left/right pairs at `rate` Hz.
    void push(const int16_t* left_right, size_t frames, unsigned rate);

    // Since the last call (any thread): how much was queued on average and at
    // most, the playback speed, and how often the queue ran dry or was dropped.
    struct Stats {
        double average_ms = 0, max_ms = 0, ratio = 1;
        uint32_t pushes = 0, empty = 0, dropped = 0;
    };
    Stats take_stats();

private:
    bool open();
    bool unavailable(const char* why);
    void lost(const char* why);
    bool ready();

    SDL_AudioStream* stream_ = nullptr;  // null while there is no device to play on
    std::atomic<bool> playing_{false};   // (stream_ isn't null, for other threads)
    bool audio_up_ = false;              // SDL's audio subsystem is started (and is this object's to stop)
    bool warned_ = false;                // having no device was said (once, until one plays again)
    std::atomic<float> gain_{1.0f};      // set_volume's
    float applied_gain_ = 1.0f;          // what the stream has
    std::chrono::steady_clock::time_point retry_at_{};
    std::vector<std::string> notes_;
    unsigned rate_ = 32000;
    double smoothed_ms_ = kTargetMs, ratio_ = 1.0;  // the guest thread's own
    std::vector<int16_t> silence_;
    std::atomic<uint64_t> sum_us_{0};
    std::atomic<uint32_t> max_us_{0}, pushes_{0}, empty_{0}, dropped_{0}, ratio_ppm_{1000000};
};

// The playback speed for a queue of `smoothed_ms` against `target_ms`: up to
// 0.5% faster when over, slower when under; 0.4% per target's worth of error,
// so 40 ms too much drains in about 10 s.
inline double audio_rate_ratio(double smoothed_ms, double target_ms) {
    const double err = (smoothed_ms - target_ms) / target_ms;
    return 1.0 + std::clamp(0.004 * err, -0.005, 0.005);
}

}  // namespace qilin::host
