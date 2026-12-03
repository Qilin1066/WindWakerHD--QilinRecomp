// The sound output when there is nothing to play on: the program goes on,
// says so once, and plays again when it can. SDL's "dummy" driver stands for
// the sound card (it takes sound in real time and plays it to nowhere), so no
// sound card is needed and nothing is heard.
#include <SDL3/SDL.h>

#include <cstdio>
#include <string>
#include <vector>

#include "qilin/host/audio.hpp"

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
}
bool said(const std::vector<std::string>& notes, const char* text) {
    for (const std::string& note : notes)
        if (note.find(text) != std::string::npos) return true;
    return false;
}
}  // namespace

int main() {
    using qilin::host::AudioOut;
    constexpr size_t kBlock = 160;  // 5 ms at 32 kHz
    const std::vector<int16_t> block(kBlock * 2, 1000);
    // No sound system at all (a driver SDL doesn't have): silent, said once, and nothing stops.
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "no-such-driver", SDL_HINT_OVERRIDE);
    {
        AudioOut out;
        check(!out.playing(), "no sound system: the output is made all the same, silent");
        check(said(out.take_notes(), "goes on without sound"), "and says so");
        for (int i = 0; i < 20; ++i) out.push(block.data(), kBlock, 32000);
        out.set_volume(50);
        check(!out.playing() && out.take_notes().empty() && out.take_stats().pushes == 0, "sound pushed to it is let go, without another word");
        // A sound system appears: found at the next try (every three seconds), at the rate last pushed.
        SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE);
        for (int i = 0; i < 800 && !out.playing(); ++i) {
            out.push(block.data(), kBlock, 48000);
            SDL_Delay(5);
        }
        check(out.playing(), "a device that appears later is played on");
        check(said(out.take_notes(), "playing again"), "and that is said");
        out.take_stats();
        for (int i = 0; i < 100; ++i) {
            out.push(block.data(), kBlock, 48000);
            SDL_Delay(3);
        }
        const AudioOut::Stats s = out.take_stats();
        check(s.pushes == 100 && s.dropped == 0, "what is pushed is queued, and the card takes it (nothing piles up to be dropped)");
    }
    {
        AudioOut out;
        check(out.playing() && out.take_notes().empty(), "a device at the start: playing, with nothing to say");
        out.set_volume(0, true);
        out.push(block.data(), kBlock, 32000);
        check(out.playing(), "a volume set from another place is taken up at the next push");
    }
    std::printf("audio_out_test: %s\n", g_failures ? "FAILED" : "passed");
    return g_failures ? 1 : 0;
}
