#include "qilin/host/audio.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace qilin::host {

AudioOut::AudioOut() { open(); }

// A stream on the system's default playback device, which follows the
// system's changes. False, and said once, if there is none: tried again in
// three seconds.
bool AudioOut::open() {
    using namespace std::chrono;
    retry_at_ = steady_clock::now() + seconds(3);
    if (!audio_up_) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return unavailable("SDL's sound can't start");
        audio_up_ = true;
    }
    const SDL_AudioSpec spec{SDL_AUDIO_S16, 2, static_cast<int>(rate_)};
    stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
    if (!stream_) return unavailable("there is no sound output device");
    applied_gain_ = gain_.load(std::memory_order_relaxed);
    if (!SDL_SetAudioStreamGain(stream_, applied_gain_) || !SDL_ResumeAudioStreamDevice(stream_)) {
        unavailable("the sound output device won't start");
        SDL_DestroyAudioStream(stream_);
        stream_ = nullptr;
        return false;
    }
    smoothed_ms_ = kTargetMs, ratio_ = 1.0;
    ratio_ppm_.store(1000000, std::memory_order_relaxed);
    if (warned_) notes_.push_back("sound: playing again, on the system's default device");
    warned_ = false;
    playing_.store(true, std::memory_order_relaxed);
    return true;
}

bool AudioOut::unavailable(const char* why) {
    if (!warned_)
        notes_.push_back(std::string("sound: ") + why + " (" + SDL_GetError() +
                         "): the game goes on without sound, and it is tried again every few seconds");
    warned_ = true;
    return false;
}

// The stream is no use any more (a call of SDL's failed on it): closed, and
// another is opened at a later push.
void AudioOut::lost(const char* why) {
    notes_.push_back(std::string("sound: the output ") + why + " (" + SDL_GetError() + "): opening the system's default device again");
    if (stream_) SDL_DestroyAudioStream(stream_);
    stream_ = nullptr;
    playing_.store(false, std::memory_order_relaxed);
    warned_ = true;  // (so that playing again is said too)
    retry_at_ = {};
}

// Whether there is a stream to play on; with none, one is opened when it is
// time to try again. Nothing here stops the game.
bool AudioOut::ready() {
    if (!stream_ && std::chrono::steady_clock::now() >= retry_at_) open();
    return stream_ != nullptr;
}

std::vector<std::string> AudioOut::take_notes() { return std::exchange(notes_, {}); }

void AudioOut::set_volume(unsigned percent, bool muted) {
    gain_.store(muted ? 0.0f : static_cast<float>(std::min(percent, 100u)) / 100.0f, std::memory_order_relaxed);
}

AudioOut::~AudioOut() {
    if (stream_) SDL_DestroyAudioStream(stream_);
    if (audio_up_) SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

void AudioOut::push(const int16_t* lr, size_t frames, unsigned rate) {
    if (rate != rate_) {
        rate_ = rate;  // (a stream opened later is opened at it)
        const SDL_AudioSpec spec{SDL_AUDIO_S16, 2, static_cast<int>(rate)};
        if (stream_ && !SDL_SetAudioStreamFormat(stream_, &spec, nullptr)) lost("can't change its rate");
    }
    if (!ready()) return;
    if (const float gain = gain_.load(std::memory_order_relaxed); gain != applied_gain_) {
        if (!SDL_SetAudioStreamGain(stream_, gain)) return lost("can't be set a volume");
        applied_gain_ = gain;
    }
    const int queued = SDL_GetAudioStreamQueued(stream_);
    if (queued < 0) return lost("can't say what it has queued");
    double ms = double(queued) / 4.0 * 1000.0 / double(rate);
    if (ms > kDropMs) {
        SDL_ClearAudioStream(stream_);
        dropped_.fetch_add(1, std::memory_order_relaxed);
        ms = 0, smoothed_ms_ = kTargetMs;
    }
    if (queued == 0) {
        // Ran dry (or the start): a cushion of silence first, so the device has
        // the target's worth queued at once rather than gap after small gap.
        empty_.fetch_add(1, std::memory_order_relaxed);
        const double sound_ms = double(frames) * 1000.0 / double(rate);
        if (sound_ms < kTargetMs) {
            silence_.assign(static_cast<size_t>((kTargetMs - sound_ms) * double(rate) / 1000.0) * 2, 0);
            if (!SDL_PutAudioStreamData(stream_, silence_.data(), static_cast<int>(silence_.size() * 2))) return lost("can't be given sound");
            ms = kTargetMs - sound_ms, smoothed_ms_ = kTargetMs;
        }
    }
    // Smoothed over about 50 pushes (a quarter second at 5 ms each): the drift is slow.
    smoothed_ms_ += (ms - smoothed_ms_) * 0.02;
    const double ratio = audio_rate_ratio(smoothed_ms_, kTargetMs);
    if (std::fabs(ratio - ratio_) >= 0.0001) {  // SDL rebuilds its resampler: not for every push
        if (!SDL_SetAudioStreamFrequencyRatio(stream_, static_cast<float>(ratio))) return lost("can't change its speed");
        ratio_ = ratio;
        ratio_ppm_.store(static_cast<uint32_t>(std::lround(ratio * 1e6)), std::memory_order_relaxed);
    }
    const auto us = static_cast<uint32_t>(ms * 1000.0);
    sum_us_.fetch_add(us, std::memory_order_relaxed);
    pushes_.fetch_add(1, std::memory_order_relaxed);
    uint32_t m = max_us_.load(std::memory_order_relaxed);
    while (us > m && !max_us_.compare_exchange_weak(m, us, std::memory_order_relaxed)) {}
    if (!SDL_PutAudioStreamData(stream_, lr, static_cast<int>(frames * 4))) lost("can't be given sound");
}

AudioOut::Stats AudioOut::take_stats() {
    Stats s;
    s.pushes = pushes_.exchange(0, std::memory_order_relaxed);
    const uint64_t sum = sum_us_.exchange(0, std::memory_order_relaxed);
    s.average_ms = s.pushes ? double(sum) / double(s.pushes) / 1000.0 : 0;
    s.max_ms = max_us_.exchange(0, std::memory_order_relaxed) / 1000.0;
    s.empty = empty_.exchange(0, std::memory_order_relaxed);
    s.dropped = dropped_.exchange(0, std::memory_order_relaxed);
    s.ratio = ratio_ppm_.load(std::memory_order_relaxed) / 1e6;
    return s;
}

}  // namespace qilin::host
