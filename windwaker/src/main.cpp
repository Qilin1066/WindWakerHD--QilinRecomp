// windwakerhd: the game, built from the player's own copy.
//
//   windwakerhd <game>     <game>: the .wua, a dump's folder, or the .rpx
//
// The code this executable runs was lifted from one particular RPX when it
// was built; it starts only that one (by its SHA-256), reading the program's
// data from the player's copy.
//
// Built with the window (QILIN_WINDOW, the game's build), this thread keeps
// the window, the settings menu and the picture, and the program runs on a
// thread of its own as the guest's main thread. Without (the runtime's test
// programs), the program runs on this thread and there is no window.
//
// On iPadOS and iOS (QILIN_IOS) there is no command line: main, at the end
// of this file, finds the game in the app's Documents (docs/platforms.md).
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>

#include "boot.hpp"
#include "cafe.hpp"
#include "vecmath.hpp"
#include "widescreen.hpp"
#include "fs.hpp"
#include "procui.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/system.hpp"
#include "title.hpp"

// The lifted code's program (qilin lift's table.cpp), declared here rather
// than through its functions.hpp, so that this file builds without the
// lifted code (the player kit's library, linked with it on the player's
// computer).
namespace qilin::gen {
extern const ::qilin::rt::Program kProgram;
}  // namespace qilin::gen

// The player kit's builds: the translated shaders built into the game
// (qilin shaders --cpp's shaders.cpp), not a file beside it.
#if defined(QILIN_BUILT_IN_SHADERS)
#include <span>
namespace windwaker {
std::span<const uint8_t> built_in_shaders();
}  // namespace windwaker
#endif

#if defined(QILIN_IOS)
// iPadOS and iOS: SDL's own main starts UIKit and calls this file's main
// (renamed SDL_main) on the main thread.
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <cctype>
#include <exception>
#include "qilin/host/ios.hpp"
#include "qilin/rt/memory.hpp"
#endif

#ifndef QILIN_WINDOW
#define QILIN_WINDOW 0
#endif
#if QILIN_WINDOW
#include <atomic>
#include <mutex>
#include <chrono>
#include <thread>
#include <vector>

#include "input.hpp"
#include "kernel.hpp"
#include "menu.hpp"
#include "renderer.hpp"
#include "qilin/host/audio.hpp"
#include "qilin/host/display.hpp"
#include "qilin/host/pad.hpp"
#include "qilin/host/paths.hpp"
#include "qilin/path.hpp"
#include "settings.hpp"

namespace {

// QILIN_INPUT_SCRIPT (automated runs, with QILIN_TEST_WINDOW): keys held at
// set times as if on the keyboard, "start:key:seconds,..." (seconds from the
// program's start; the key as the controls name it: K, Return, W), so a run
// needs no window to have the focus.
struct Scripted {
    double from, to;
    std::string key;
};
const std::vector<Scripted>& input_script() {
    static const std::vector<Scripted> script = [] {
        std::vector<Scripted> v;
        const char* e = std::getenv("QILIN_INPUT_SCRIPT");
        std::string text = e ? e : "";
        size_t at = 0;
        while (at < text.size()) {
            const size_t end = std::min(text.find(',', at), text.size());
            const std::string item = text.substr(at, end - at);
            const size_t a = item.find(':'), b = item.rfind(':');
            if (a != std::string::npos && b != a) {
                const double from = std::strtod(item.substr(0, a).c_str(), nullptr);
                v.push_back({from, from + std::strtod(item.substr(b + 1).c_str(), nullptr), item.substr(a + 1, b - a - 1)});
            }
            at = end + 1;
        }
        return v;
    }();
    return script;
}
bool scripted_down(const std::string& key) {
    static const auto start = std::chrono::steady_clock::now();
    const auto& script = input_script();
    if (script.empty()) return false;
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    for (const Scripted& k : script)
        if (now >= k.from && now < k.to && k.key == key) return true;
    return false;
}

}  // namespace
#endif

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <timeapi.h>
#endif

#ifndef QILIN_GAME_NAME
#define QILIN_GAME_NAME "windwakerhd"
#endif

#if QILIN_WINDOW
namespace {

struct Running {
    const windwaker::Loaded* loaded;
    std::atomic<bool> done{false};
    std::atomic<uint32_t> result{0};
};

void program_thread(void* arg) {
    auto* r = static_cast<Running*>(arg);
    r->result = windwaker::run_program(*r->loaded);
    r->done = true;
}

#if !defined(QILIN_IOS)  // (iPadOS: ios::start moves stderr into the same file)
// The log in the data folder, as the other recomps keep it: windwakerhd.log,
// and the run before's as windwakerhd.old.log.
void open_log(const std::filesystem::path& folder) {
    const std::filesystem::path log = folder / "windwakerhd.log", old = folder / "windwakerhd.old.log";
    std::error_code ec;
    std::filesystem::rename(log, old, ec);
    // (By its wide name on Windows: a narrow one is read in the code page, and a user's folder may be outside it.)
    if (std::FILE* f = qilin::open_file(log, "w")) {
        qilin::rt::set_log_file(f);
        qilin::rt::set_log_path(qilin::utf8_path(log).c_str());
    } else {
        std::fprintf(stderr, "windwakerhd: the log %s can't be written: only here\n", qilin::utf8_path(log).c_str());
    }
}
#endif

#if defined(QILIN_IOS)
// iPadOS: the app in the background (the display saw it at its last poll).
// The game is paused as the settings menu pauses it (its threads stop at
// their next switch point, the sound's with them), nothing is drawn, and it
// goes on once the app is in front again; a pause the menu holds is left to
// the menu. The system allows no GPU work in the background, and the
// renderer's thread may be in the middle of a frame: the GPU's queue is held
// here meanwhile (after what was submitted is let finish), so whatever it
// would still submit waits until the app is in front. False: the window was
// closed meanwhile.
bool park_in_background(qilin::host::Display& display, const windwaker::Menu& menu) {
    const bool ours = !menu.holds_pause();
    if (ours) windwaker::kernel::request_pause(true);
    bool open = true;
    {
        const std::lock_guard held(qilin::host::queue_mutex());
        vkDeviceWaitIdle(display.gpu().device);
        while (open && display.in_background()) {
            open = display.poll();
            SDL_Delay(50);  // the system suspends the app meanwhile: this runs only on the way out and back
        }
    }
    if (ours) windwaker::kernel::request_pause(false);
    return open;
}
#endif

// The window until the program ends or the player closes it or quits.
uint32_t run_windowed(const windwaker::Loaded& loaded, const std::filesystem::path& folder, windwaker::Settings& settings,
                      const std::vector<std::string>& settings_problems) {
    namespace host = qilin::host;
    host::Display::Options o;
    o.title = "The Wind Waker HD";
    o.fullscreen = settings.fullscreen;
    o.monitor = settings.monitor;
    o.picture = windwaker::picture_of(settings);
    o.stick_as_dpad = false;  // the GamePad's left stick is a stick of its own
    host::Display display(o);
    qilin::rt::log("graphics device: %s", display.device_name().c_str());
    windwaker::Menu menu(display, settings, folder);
    if (!settings_problems.empty()) {  // lines of the settings file that didn't read
        std::string text;
        for (const std::string& line : settings_problems) text += (text.empty() ? "" : "\n") + line;
        menu.notify(text);
    }
    // The renderer, called at each of the program's swaps; detached (under
    // the lock, so no frame is half done) before it goes.
    static std::mutex renderer_mutex;
    static windwaker::Renderer* renderer_now = nullptr;
    // The shaders the build translated, beside the executable (QILIN_SHADERS: elsewhere).
    const std::filesystem::path shader_env = qilin::env_path("QILIN_SHADERS");
    const std::filesystem::path shader_file = !shader_env.empty() ? shader_env : host::program_folder() / "windwakerhd.shaders";
#if defined(QILIN_BUILT_IN_SHADERS)
    windwaker::Renderer renderer(display.gpu(), shader_file, folder / "pipelines.bin",
                                 shader_env.empty() ? windwaker::built_in_shaders() : std::span<const uint8_t>{});
#else
    windwaker::Renderer renderer(display.gpu(), shader_file, folder / "pipelines.bin");
#endif
    {
        const std::lock_guard g(renderer_mutex);
        renderer_now = &renderer;
    }
    windwaker::gx2::set_renderer(
        [](const windwaker::gx2::Frame& f) {
            const std::lock_guard g(renderer_mutex);
            if (renderer_now) renderer_now->render(f);
        },
        [](const windwaker::gx2::Frame& f) {
            const std::lock_guard g(renderer_mutex);
            return renderer_now ? renderer_now->capture(f) : true;
        },
        [](windwaker::gx2::Frame& part) {
            const std::lock_guard g(renderer_mutex);
            if (renderer_now) renderer_now->part(part);
        });
    struct Detach {
        ~Detach() {
            const std::lock_guard g(renderer_mutex);
            renderer_now = nullptr;
        }
    } detach;
    // The game's sound (AX's mix), to the default playback device; mono if
    // the settings' TV sound says so.
    static host::AudioOut audio;
    static const windwaker::Settings* sound_settings = &settings;
    windwaker::set_audio_sink([](const int16_t* lr, size_t frames, unsigned rate) {
        if (sound_settings->tv_sound == "mono") {
            static std::vector<int16_t> mono;
            mono.assign(lr, lr + 2 * frames);
            for (size_t k = 0; k < frames; ++k)
                mono[2 * k] = mono[2 * k + 1] = static_cast<int16_t>((int32_t{lr[2 * k]} + lr[2 * k + 1]) / 2);
            audio.push(mono.data(), frames, rate);
        } else {
            audio.push(lr, frames, rate);
        }
        // What the output has to say (no device, one lost, one playing again), in the log; the game goes on in any case.
        for (const std::string& note : audio.take_notes()) qilin::rt::log("%s", note.c_str());
    });
    // The two pictures: the television's, and the GamePad's in a corner, in
    // a window of its own, swapped in by Tab, or hidden (the settings' "The
    // GamePad's screen").
    // What the game's swaps show (for now, the colours its pictures were
    // cleared to: gx2.cpp); until its first swap, black, and the GamePad's
    // dark grey so its place shows.
    static std::atomic<uint32_t> tv_colour{0x000000FF}, drc_colour{0x1C1C1CFF};
    static std::atomic<uint64_t> swaps{0};
    windwaker::set_present_sink([](uint32_t tv, uint32_t drc, uint64_t frame) {
        tv_colour = tv;
        drc_colour = drc;
        swaps = frame;
    });
    uint8_t tv_pixel[4] = {}, pad_pixel[4] = {};
    auto pixel = [](uint8_t* p, uint32_t c) {
        p[0] = uint8_t(c >> 24), p[1] = uint8_t(c >> 16), p[2] = uint8_t(c >> 8), p[3] = 255;
    };
    // Widescreen (the settings', or QILIN_ASPECT's width over height, for
    // tests): the game told its television is that wide, before it starts.
    float tv_aspect = 16.0f / 9.0f;
    {
        uint32_t w = 0, h = 0;
        display.window_pixels(w, h);
        float want = windwaker::widescreen_aspect(settings, w, h);
        if (const char* a = std::getenv("QILIN_ASPECT"); a && *a) want = static_cast<float>(std::atof(a));
        tv_aspect = windwaker::install_widescreen(qilin::gen::kProgram.sha256, want);
    }
    const host::Display::Frame tv{1, 1, tv_pixel, tv_aspect, 1080}, pad{1, 1, pad_pixel, 854.0f / 480.0f, 480};
    uint64_t shown_swap = ~uint64_t{0};
    uint64_t shown_picture = ~uint64_t{0};
    // F9's pictures: the renderer's picture last shown as the window's main
    // one (the GamePad's, swapped in front), read back on this thread while
    // it is still on the screen (Renderer::read_back).
    host::Display::Drawn captured{};
    menu.set_frame_source([&renderer, &captured](std::vector<uint8_t>& rgba, uint32_t& width, uint32_t& height) {
        if (!captured.image || !renderer.read_back(captured, rgba)) return false;
        width = captured.width, height = captured.height;
        return rgba.size() == size_t{width} * height * 4;
    });
    // The display's refreshes, for frame interpolation's timing: a present
    // returns just after one (it waits for the picture before to be shown).
    auto presented_at = std::chrono::steady_clock::now();
    std::deque<double> refresh_intervals;
    using windwaker::GamePadScreen;
    bool pad_in_front = false;  // swapped: the GamePad's picture fills the window
    bool tab_was_down = false;
    int shown = -1;  // what was last presented: the mode, and whether swapped
    const int tab = display.key_code("Tab");
    windwaker::MotionSensors motion;  // the GamePad's turning, from the gyroscope or the mouse
    auto last_frame = std::chrono::steady_clock::now();
    Running running{&loaded};
    windwaker::kernel::start_host(program_thread, &running);
    // QILIN_EXIT_AFTER_MS=n: as if the player closed the window after n ms
    // (for tests and timed runs).
    const char* exit_ms = std::getenv("QILIN_EXIT_AFTER_MS");
    const long exit_after = exit_ms && *exit_ms ? std::strtol(exit_ms, nullptr, 10) : 0;
    const auto window_opened = std::chrono::steady_clock::now();
    // QILIN_DUMP_SECONDS=t,t,... (with QILIN_DUMP_DIR): the frame at each of
    // those seconds dumped (as QILIN_DUMP_FRAME does one), into the folder's
    // "at-<t>": for looking at a run nobody watches.
    std::vector<double> dump_seconds;
    if (const char* e = std::getenv("QILIN_DUMP_SECONDS"))
        for (const char* at = e; *at;) {
            char* end = nullptr;
            const double t = std::strtod(at, &end);
            if (end == at) break;
            dump_seconds.push_back(t);
            at = *end == ',' ? end + 1 : end;
        }
    size_t dumps_made = 0;
    // A thread that only watches, as the other recomps have: it says in the log when the game shows no new frame for
    // 10 s while the menu isn't open (stuck, or a long load), when this loop (input, the menu, presenting) stops for
    // 5 s, and when each goes again. It changes nothing: the log is for working out what happened.
    static std::atomic<uint64_t> main_passes{0};
    static std::atomic<bool> menu_shown{false}, watching{true};
    watching = true;
    std::thread([] {
        uint64_t seen_swaps = swaps.load(), seen_passes = main_passes.load();
        unsigned game_still = 0, main_still = 0;
        while (watching.load()) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (const uint64_t f = swaps.load(); f != seen_swaps || menu_shown.load()) {
                if (game_still >= 10) qilin::rt::log("watchdog: the game shows frames again, after %u s without a new one", game_still);
                seen_swaps = f, game_still = 0;
            } else if (++game_still == 10) {
                qilin::rt::log("watchdog: the game has shown no new frame for 10 s (stuck, or a long load), at swap %llu", static_cast<unsigned long long>(f));
            }
            if (const uint64_t p = main_passes.load(); p != seen_passes) {
                if (main_still >= 5) qilin::rt::log("watchdog: the main loop runs again, after %u s stopped", main_still);
                seen_passes = p, main_still = 0;
            } else if (++main_still == 5) {
                qilin::rt::log("watchdog: the main loop (input, the menu, presenting) has been stopped for 5 s");
            }
        }
    }).detach();
    struct StopWatching {
        ~StopWatching() { watching = false; }
    } stop_watching;
    while (!running.done && display.poll()) {
        main_passes.fetch_add(1, std::memory_order_relaxed);
#if defined(QILIN_IOS)
        if (display.in_background()) {
            if (!park_in_background(display, menu)) break;
            continue;
        }
#endif
        menu.tick();
        menu_shown = menu.is_open();
        if (menu.quit_requested()) break;
        if (exit_after > 0 && std::chrono::steady_clock::now() - window_opened > std::chrono::milliseconds(exit_after)) break;
        if (menu.take_dump_request()) renderer.dump_next(menu.dump_folder());
        // Full screen as last left (F11, Alt+Enter), kept for the next start.
        if (display.take_fullscreen_changed() && display.fullscreen() != settings.fullscreen) {
            settings.fullscreen = display.fullscreen();
            if (!windwaker::save_settings(folder, settings)) qilin::rt::log("the settings can't be saved");
        }
        if (dumps_made < dump_seconds.size() &&
            std::chrono::steady_clock::now() - window_opened > std::chrono::duration<double>(dump_seconds[dumps_made])) {
            const char* dir = std::getenv("QILIN_DUMP_DIR");
            renderer.dump_next(std::filesystem::path(dir && *dir ? dir : "qilin-dump") / ("at-" + std::to_string(static_cast<int>(dump_seconds[dumps_made]))));
            ++dumps_made;
        }
        // The controller the game is given. With the Pro Controller, the game
        // plays on the television alone: the GamePad's screen isn't shown, and
        // it isn't touched or turned.
        windwaker::set_controller(settings.controller);
        const bool pro = settings.controller == windwaker::Controller::pro;
#if defined(QILIN_IOS)
        // iPadOS: one window (the GamePad's picture in a corner, or swapped
        // in), and no mouse to turn the GamePad with: the iPad's own
        // gyroscope, or a controller's, turns it.
        if (settings.gamepad_screen == GamePadScreen::window) settings.gamepad_screen = GamePadScreen::inset;
        if (settings.motion == windwaker::Motion::mouse) settings.motion = windwaker::Motion::gyro;
#endif
        // The GamePad's own window, open while it's chosen; closing it by hand
        // puts the GamePad's picture back in the corner.
        if (display.second_window_close_requested() && settings.gamepad_screen == GamePadScreen::window)
            settings.gamepad_screen = GamePadScreen::inset;
        if (!pro && settings.gamepad_screen == GamePadScreen::window)
            display.open_second_window("The Wind Waker HD: the GamePad", 854, 480);
        else if (display.second_window_open()) display.close_second_window();
        const GamePadScreen screen = pro ? GamePadScreen::hidden : settings.gamepad_screen;
#if defined(QILIN_IOS)
        // Most iPads have no Tab: Back and the right stick pressed in together
        // swap the pictures too (and aren't the GamePad's buttons meanwhile).
        const bool swap_combo = (display.buttons() & (host::kPadBack | host::kPadR3)) == (host::kPadBack | host::kPadR3);
        const bool tab_down = display.key_down(tab) || swap_combo;
#else
        const bool tab_down = display.key_down(tab);
#endif
        if (screen == GamePadScreen::swap && tab_down && !tab_was_down && !menu.is_open()) pad_in_front = !pad_in_front;
        tab_was_down = tab_down;
        if (screen != GamePadScreen::swap) pad_in_front = false;
        // The touch screen: the mouse on the GamePad's picture, pressed. A
        // click there is a touch, not also the button bound to the mouse.
        float u = 0, v = 0;
#if defined(QILIN_IOS)
        const bool on_pad = false;  // iPadOS: touch is the settings menu's only
#else
        const bool on_pad = screen == GamePadScreen::inset    ? display.mouse_on_inset(u, v)
                            : screen == GamePadScreen::window ? display.mouse_on_second(u, v)
                            : pad_in_front                    ? display.mouse_on_picture(u, v)
                                                              : false;
#endif
        // Its motion: a controller's gyroscope, or the mouse moved with its
        // right button held (0.1 degrees a pixel at 100%; right turns it
        // right, up tilts it up). Still while the menu is open.
        const auto now_time = std::chrono::steady_clock::now();
        const float dt = std::clamp(std::chrono::duration<float>(now_time - last_frame).count(), 0.0005f, 0.1f);
        last_frame = now_time;
        const float speed = float(settings.motion_speed) / 100.0f;
        float turn_x = 0, turn_y = 0, turn_z = 0;  // radians a second about the GamePad's axes
        if (pro) {
            // No motion: the Pro Controller has none.
        } else if (!menu.is_open() && settings.motion == windwaker::Motion::gyro) {
            display.gyro(turn_x, turn_y, turn_z);
            turn_x *= speed, turn_y *= speed, turn_z *= speed;
        } else if (!menu.is_open() && settings.motion == windwaker::Motion::mouse && display.mouse_right()) {
            float dx, dy;
            display.mouse_delta(dx, dy);
            constexpr float kRadiansPerPixel = 0.1f * 3.14159265f / 180.0f;
            turn_y = -dx * kRadiansPerPixel * speed / dt;
            turn_x = -dy * kRadiansPerPixel * speed / dt;
        }
        display.capture_mouse(!pro && !menu.is_open() && settings.motion == windwaker::Motion::mouse && display.mouse_right());
        if (settings.motion == windwaker::Motion::off) windwaker::recentre(motion);
        else windwaker::turn(motion, turn_x, turn_y, turn_z, dt);
        // The GamePad, from the controller and the keyboard; nothing while the
        // menu or the game's own keyboard has them.
        if (menu.is_open() || menu.keyboard_active()) {
            windwaker::GamePadInput still;
            still.motion = motion;
            still.motion.gyro[0] = still.motion.gyro[1] = still.motion.gyro[2] = 0;
            windwaker::set_gamepad(still);
        } else {
            uint32_t buttons = display.buttons();
            const bool touching = on_pad && (buttons & host::kPadClick);
            if (on_pad) buttons &= ~host::kPadClick;
#if defined(QILIN_IOS)
            buttons &= ~host::kPadClick;  // (a touch, as SDL's mouse: the menu's, not the game's)
            if (swap_combo) buttons &= ~(host::kPadBack | host::kPadR3);
#endif
            float lx, ly, rx, ry;
            display.left_stick(lx, ly);
            display.right_stick(rx, ry);
            windwaker::GamePadInput in = windwaker::compose(
                settings, buttons, [&](const std::string& key) { return display.key_down(display.key_code(key.c_str())) || scripted_down(key); }, lx, ly,
                rx, ry);
            in.touched = touching;
            in.touch_x = u;
            in.touch_y = v;
            in.motion = motion;
            windwaker::set_gamepad(in);
        }
        // The enhancements, as the settings have them now (the renderer takes
        // them up as its next frame starts). Auto: the screen's height in the
        // game's 1080 lines.
        {
            windwaker::Renderer::Options opts;
            uint32_t ww = 0, wh = 0;
            display.window_pixels(ww, wh);
            opts.scale = settings.scale ? float(settings.scale) / 100.0f : std::clamp(float(wh) / 1080.0f, 0.5f, 4.0f);
            opts.anisotropy = settings.anisotropy;
            opts.shadow = float(settings.shadow_resolution) / 100.0f;
            opts.light = float(settings.light_resolution) / 100.0f;
            opts.lod_bias = float(settings.lod_bias) / 4.0f;
            opts.bloom = float(settings.bloom) / 100.0f;
            opts.interpolate = settings.interpolate && settings.vsync;  // its pictures are timed to the refreshes
            opts.interpolate_delay = float(settings.interpolation_delay) / 100.0f;
            renderer.set_options(opts);
            menu.set_running_scale(unsigned(std::lround(opts.scale * 100.0f)));
            // FSR's sharpness: 100% is RCAS's most (0 stops off), 0% two stops off.
            display.set_post({settings.fxaa, settings.fsr, 2.0f * (1.0f - float(settings.fsr_sharpness) / 100.0f)});
        }
        const bool rumble = settings.rumble && windwaker::rumble_on() && !menu.is_open();
        // The sound's volume as the settings have it, silent while another window has the keyboard if they ask.
        audio.set_volume(settings.volume, settings.mute_unfocused && !display.focused());
        display.rumble(rumble);  // (each turn: it is renewed a quarter of a second at a time)
        display.set_inset(screen == GamePadScreen::inset ? float(settings.gamepad_size) / 100.0f : 0.0f);
        const int now = int(screen) * 2 + (pad_in_front ? 1 : 0);
        // The picture for the next refresh: with interpolation, the one due
        // then (a present now is shown at the next refresh); without, the latest.
        // A refresh's length: as the presents come (with vsync each loop is one
        // refresh), the median of the last 31; the screen's mode's until then.
        double period_ms;
        {
            const double refresh_hz = display.refresh_hz();
            period_ms = refresh_hz > 20 ? 1000.0 / refresh_hz : 1000.0 / 60.0;
            if (refresh_intervals.size() >= 15) {
                std::vector<double> sorted(refresh_intervals.begin(), refresh_intervals.end());
                std::nth_element(sorted.begin(), sorted.begin() + std::ptrdiff_t(sorted.size() / 2), sorted.end());
                period_ms = sorted[sorted.size() / 2];
            }
        }
        const windwaker::Renderer::Pictures pics =
            renderer.due(presented_at + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::milli>(1.5 * period_ms)));
        if (pics.tv.image && (now != shown || pics.picture != shown_picture)) {
            // The pictures the renderer made (the GamePad's, once it has one).
            shown_swap = pics.frame;
            shown_picture = pics.picture;
            if (pad_in_front && pics.drc.image) display.present_image(pics.drc.image, pics.drc.view, pics.drc.width, pics.drc.height, pics.drc.aspect, pics.drc.lines);
            else if (screen == GamePadScreen::inset && pics.drc.image) display.present_images(pics.tv, pics.drc);
            else display.present_image(pics.tv.image, pics.tv.view, pics.tv.width, pics.tv.height, pics.tv.aspect, pics.tv.lines);
            if (screen == GamePadScreen::window) display.present_second(&pics.drc);
            shown = now;
            captured = pad_in_front && pics.drc.image ? pics.drc : pics.tv;
            menu.frame_shown();  // (F9: a capture takes it)
        } else if (!pics.tv.image && (now != shown || swaps != shown_swap)) {
            shown_swap = swaps;
            pixel(tv_pixel, tv_colour);
            pixel(pad_pixel, drc_colour);
            if (screen == GamePadScreen::inset) display.present_pair(tv, pad);
            else if (pad_in_front) display.present(1, 1, pad_pixel, 854.0f / 480.0f, 480);
            else display.present(1, 1, tv_pixel, tv_aspect, 1080);
            shown = now;
        } else {
            if (menu.is_open()) display.pause_frame_times();  // the game is paused under it
            display.present_again();
        }
        {
            const auto t = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(t - presented_at).count();
            if (settings.vsync && ms > 2 && ms < 60) {
                refresh_intervals.push_back(ms);
                if (refresh_intervals.size() > 31) refresh_intervals.pop_front();
            }
            presented_at = t;
        }
        renderer.set_refresh(presented_at, period_ms);
        if (!settings.vsync) std::this_thread::sleep_for(std::chrono::milliseconds(4));
        {  // every 5 seconds: the pictures shown a second, as F3 has them
            static auto last_log = std::chrono::steady_clock::now();
            if (std::chrono::steady_clock::now() - last_log > std::chrono::seconds(5)) {
                last_log = std::chrono::steady_clock::now();
                const auto s = display.frame_times().summary();
                qilin::rt::log("display: %.1f pictures a second shown (1%% low %.1f, worst %.1f ms)", s.fps, s.low1_fps, s.worst_ms);
            }
        }
    }
    // Closed by the player: a program that uses ProcUI is told it is exiting
    // and given a few seconds to finish (a save being written, say).
    if (!running.done) {
        windwaker::request_exit();
        using clock = std::chrono::steady_clock;
        const auto start = clock::now();
        while (!running.done && clock::now() - start < std::chrono::seconds(5)) {
            if (!windwaker::program_told_to_exit() && clock::now() - start > std::chrono::milliseconds(500)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!running.done) qilin::rt::log(windwaker::program_told_to_exit() ? "the program hadn't finished exiting: stopped"
                                                                              : "the program doesn't ask to be told to exit: stopped");
    }
    if (running.done) qilin::rt::log("the program returned %u", running.result.load());
    return running.done ? running.result.load() : 0;
}

}  // namespace
#endif

#if defined(QILIN_IOS)
static std::filesystem::path g_ios_log;  // windwakerhd.log, where ios::start put stderr (empty: kept on stderr)
// (On iPadOS main is at the end: the game from Documents, on a big stack.)
static int run(int argc, char** argv) {
#else
int main(int argc, char** argv) {
#endif
    using namespace qilin;
    rt::set_program_name(QILIN_GAME_NAME);
#if defined(QILIN_FAST_FP)
    rt::set_fast_fp(true);
#endif
#if defined(_WIN32)
    // Windows wakes timed waits on a 15.6 ms tick unless asked for 1 ms: the
    // console's alarms and sleeps are finer than that.
    timeBeginPeriod(1);
#endif
    rt::install_crash_handler();
#if QILIN_WINDOW
    // The host layer's fatal errors (Vulkan, SDL, the sound device) go through rt::fatal: into the log too.
    qilin::host::set_fatal_handler([](const char* message) { qilin::rt::fatal(nullptr, "%s", message); });
    const std::filesystem::path folder = qilin::host::user_folder();
#if defined(QILIN_IOS)
    // iPadOS: stderr is the log already (ios::start: windwakerhd.log in the
    // data folder, the one before kept as windwakerhd.old.log).
    static const std::string ios_log_path = qilin::utf8_path(g_ios_log);
    if (!ios_log_path.empty()) rt::set_log_path(ios_log_path.c_str());
#else
    open_log(folder);
#endif
#endif
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <game>\n  <game>: your copy: the .wua, a dump's folder, or the .rpx\n", QILIN_GAME_NAME);
        return 2;
    }
    const auto rpx = load_game_rpx(argv[1]);
    if (!rpx) rt::fatal(nullptr, "%s: %s", argv[1], rpx.error().c_str());
    if (rpx->sha256 != gen::kProgram.sha256)
        rt::fatal(nullptr,
                  "%s is not the executable this build was made from (its SHA-256 is %s, this build's is %s): build again from it",
                  argv[1], rpx->sha256.c_str(), gen::kProgram.sha256);

    // Where the game's files are, and where it saves: the data folder's save/
    // (with the window), or WINDWAKERHD_SAVE_DIR's, else one in the temporary
    // folder (the test programs).
    const auto files = open_game_files(argv[1]);
    if (!files) rt::fatal(nullptr, "%s: %s", argv[1], files.error().c_str());
#if QILIN_WINDOW
    const std::filesystem::path saves = folder / "save";
#else
    const char* env = std::getenv("WINDWAKERHD_SAVE_DIR");
    const std::filesystem::path saves =
        env && *env ? std::filesystem::path(env) / "save" : std::filesystem::temp_directory_path() / "qilin-runtime-tests" / "save";
#endif
    windwaker::init_fs(*files, saves);

    rt::init(gen::kProgram);
    const windwaker::Loaded loaded = windwaker::load_program(*rpx, windwaker::mem1_size(gen::kProgram.sha256));
    windwaker::provide_cafe();
#if defined(QILIN_FAST_FP)
    windwaker::install_native_math(gen::kProgram.sha256, true);
#else
    windwaker::install_native_math(gen::kProgram.sha256, false);
#endif
    if (const char* list = std::getenv("QILIN_LIST_UNPROVIDED"); list && *list && *list != '0') {
        const unsigned n = rt::unprovided([](const rt::ImportEntry& e) { rt::log("  not provided yet: %s (%s)", e.name, e.library); });
        rt::log("%u imported functions have no native code yet", n);
    }
    // Data the program imports is read where it stands, with no call to stop
    // at: every value must be there before the program starts.
    if (const unsigned n = rt::unprovided_data([](const rt::ImportEntry& e) { rt::log("  no value yet for data %s (%s)", e.name, e.library); }))
        rt::fatal(nullptr, "the program imports %u variables the runtime has no value for (above)", n);
#if QILIN_WINDOW
    std::vector<std::string> settings_problems;  // lines of the file that didn't read (shown once the window is up)
    windwaker::Settings settings = windwaker::load_settings(folder, &settings_problems);
    windwaker::set_console_language(settings.language);
    const uint32_t result = run_windowed(loaded, folder, settings, settings_problems);
#else
    // QILIN_EXIT_AFTER_MS=n: as if the player closed the game after n ms (for
    // tests and scripts).
    if (const char* ms = std::getenv("QILIN_EXIT_AFTER_MS"); ms && *ms) {
        const long n = std::strtol(ms, nullptr, 10);
        std::thread([n] {
            std::this_thread::sleep_for(std::chrono::milliseconds(n));
            windwaker::request_exit();
        }).detach();
    }
    // Without a window, the first swaps' pictures go to the log (the tests read them).
    windwaker::set_present_sink([](uint32_t tv, uint32_t drc, uint64_t frame) {
        if (frame <= 3) rt::log("GX2: swap %llu: television %08X, GamePad %08X", static_cast<unsigned long long>(frame), tv, drc);
    });
    const uint32_t result = windwaker::run_program(loaded);
    rt::log("the program returned %u", result);
#endif
    std::fflush(nullptr);
    std::_Exit(static_cast<int>(result & 0xFF));  // other guest threads may still run: no static destructors
}

#if defined(QILIN_IOS)
namespace {

namespace ios = qilin::host::ios;
namespace fs = std::filesystem;

// The guest's memory is 4 GB of address space reserved in one piece
// (runtime/include/qilin/rt/memory.hpp), of which the game backs about a
// gigabyte and a half (MEM2's 1 GB, MEM1, the system's) and touches what it
// uses. Whether an iPad gives an app that much address space without the
// Extended Virtual Addressing entitlement depends on the iPad and the
// system; the kit asks for it (tools/player-kit/ios/QilinGame.entitlements),
// and a free Apple ID may not be able to sign an app with it. Tried first,
// and given back: without it nothing else can work. `backed`: also that
// memory can be had inside it where the game's is (MEM2 from 0x10000000,
// MEM1 at 0xF4000000), written and read back.
bool address_space_granted(bool backed) {
    qilin::rt::GuestMemory probe;
    if (!probe.reserve()) return false;
    if (!backed) return true;
    for (const uint32_t at : {0x10000000u, 0xF4000000u}) {
        constexpr uint32_t kBytes = 16u << 20;
        if (!probe.commit(at, kBytes)) return false;
        volatile uint8_t* p = probe.base() + at;
        p[0] = 0x52;
        p[kBytes - 1] = 0x37;
        if (p[0] != 0x52 || p[kBytes - 1] != 0x37) return false;
    }
    return true;
}
constexpr const char* kNoAddressSpace =
    "This iPad didn't give the game the 4 GB of address space the Wii U's memory needs (it is reserved in one piece, as on "
    "a computer, though only what the game uses is ever filled). iPadOS allows an app more address space with Apple's "
    "Extended Virtual Addressing capability, which the game asks for; Apple may let only a paid Apple Developer Program "
    "team sign an app with it, and the Mac app builds the game without it when the team can't. If it was built without "
    "it, choose a paid team in the Mac app and Play on iPad again. If it was built with it, this iPad can't run the game.";

std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// The game: there's no command line, so it's the one copy of the game in the
// app's Documents, where the Mac app's "Play on iPad" copies it and the Files
// app shows it (On My iPad, The Wind Waker HD): a .wua, or the folder of an
// extracted copy (its code, content and meta folders; title.hpp's
// open_game_files takes either). The data folder (qilin) isn't a candidate.
// None, or more than one: a message saying what to do, with "Check again".
// Empty in the self test.
std::string game_in_documents() {
    const fs::path folder = ios::documents();
    for (;;) {
        std::vector<fs::path> found;
        bool lone_rpx = false;  // an .rpx without the rest of its copy (the Mac app copies only the file chosen)
        std::error_code ec;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string name = qilin::utf8_path(it->path().filename());
            // (Not "._" files and the like: the Mac's resource forks, made by some copies.)
            if (name.empty() || name[0] == '.' || name == "qilin") continue;
            const std::string ext = lower(qilin::utf8_path(it->path().extension()));
            std::error_code e2;
            if (it->is_regular_file(e2) && ext == ".wua") found.push_back(it->path());
            else if (it->is_regular_file(e2) && ext == ".rpx") lone_rpx = true;
            else if (it->is_directory(e2) && fs::is_directory(it->path() / "code", e2) && fs::is_directory(it->path() / "content", e2))
                found.push_back(it->path());
        }
        std::sort(found.begin(), found.end());
        if (found.size() == 1) return qilin::utf8_path(found[0]);
        std::string text;
        if (found.empty() && lone_rpx) {
            text = "Only the game's .rpx is here: the game needs the rest of your copy too (its content folder). Copy the whole "
                   "extracted folder (the one holding code, content and meta) into this app's folder with the Files app or the "
                   "Finder (On My iPad, The Wind Waker HD), or choose the game's .wua in the Mac app and Play on iPad again. "
                   "Then press Check again.";
        } else if (found.empty()) {
            text = "No game here yet. The Wind Waker HD is built from your own copy: put its .wua, or the folder of an extracted "
                   "copy (the one holding code, content and meta), in this app's folder. The Mac app's \"Play on iPad\" copies "
                   "it there; or use the Files app or the Finder (On My iPad, The Wind Waker HD). Then press Check again.";
        } else {
            text = "There's more than one copy of the game in this app's folder:";
            for (const fs::path& f : found) text += " " + qilin::utf8_path(f.filename()) + ",";
            text.back() = '.';
            text += " Leave only one there (the Files app: On My iPad, The Wind Waker HD), then press Check again.";
        }
        if (ios::self_test()) {
            std::fprintf(stderr, "QILIN_IOS_SELFTEST: no game: %s\n", text.c_str());
            return {};
        }
        if (!ios::ask(found.empty() ? "No game" : "More than one copy", text.c_str(), "Check again", "Quit")) {
            std::fflush(nullptr);
            std::_Exit(0);
        }
    }
}

std::string g_program, g_game;
char* g_args[3];

}  // namespace

int main(int argc, char** argv) {
    g_ios_log = ios::start();
    qilin::rt::on_fatal(ios::show_fatal);  // nobody sees the log: the message is shown too
    // (Before run() sets the same: a stop on the way to it is shown too.)
    qilin::host::set_fatal_handler([](const char* message) { qilin::rt::fatal(nullptr, "%s", message); });
    const bool space = address_space_granted(ios::self_test());
    if (ios::self_test()) {
        std::fprintf(stderr, "QILIN_IOS_SELFTEST: the guest's 4 GB of address space: %s\n",
                     space ? "reserved, memory backed in it" : "refused");
    } else if (!space) {
        ios::tell("Not enough address space", kNoAddressSpace);
        std::fflush(nullptr);
        std::_Exit(1);
    }
    g_game = game_in_documents();
    // The window's thread on a stack as large as Windows gives the desktop
    // game's (iOS gives the main thread 1 MB). The self test's window and
    // drawing run there too, as the game's would.
    constexpr size_t kStack = 16u << 20;
    if (ios::self_test()) return ios::run_on_big_stack([](void*) -> int { ios::self_test_display(); }, nullptr, kStack);
    g_program = argc > 0 && argv[0] ? argv[0] : "windwakerhd";
    g_args[0] = g_program.data(), g_args[1] = g_game.data(), g_args[2] = nullptr;
    return ios::run_on_big_stack(
        [](void*) {
            try {
                return run(2, g_args);
            } catch (const std::exception& e) {  // nothing may be thrown past the stack's switch
                qilin::rt::fatal(nullptr, "%s", e.what());
            } catch (...) {
                qilin::rt::fatal(nullptr, "an exception nobody caught");
            }
        },
        nullptr, kStack);
}
#endif
