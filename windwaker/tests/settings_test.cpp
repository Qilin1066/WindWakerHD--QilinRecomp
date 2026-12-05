// The settings file (settings.hpp): what's written reads back the same, and
// a line that can't be read is refused with its number (and, loading the
// file, left at its default with the rest kept).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "input.hpp"
#include "qilin/host/pad.hpp"
#include "settings.hpp"

using namespace windwaker;

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "settings_test: %s\n", what);
    ++failures;
}

bool refused(const std::string& text, const char* line) {
    Settings s;
    std::string error;
    return !parse_settings(text, s, error) && error.starts_with(line);
}

}  // namespace

int main() {
    const Settings d = default_settings();
    const std::string text = settings_text(d);
    Settings back;
    std::string error;
    check(parse_settings(text, back, error), ("the defaults don't read back: " + error).c_str());
    check(settings_text(back) == text, "the defaults read back differently");
    for (unsigned c = 0; c < kControlCount; ++c) check(!d.controls[c].empty(), "a control with no default");

    Settings changed = d;
    changed.preset = "desktop";
    changed.scale = 0;
    changed.anisotropy = 16;
    changed.gamepad_screen = GamePadScreen::window;
    changed.gamepad_size = 42;
    changed.language = "german";
    changed.tv_sound = "surround";
    changed.volume = 35, changed.mute_unfocused = true;
    changed.controls[kCtlA] = {{Binding::kMouse, 0, {}}, {Binding::kKey, 0, "Left Shift"}};
    changed.controls[kCtlZR].clear();
    check(parse_settings(settings_text(changed), back, error), ("changed settings don't read back: " + error).c_str());
    check(settings_text(back) == settings_text(changed), "changed settings read back differently");
    check(back.gamepad_screen == GamePadScreen::window && back.gamepad_size == 42, "the GamePad's screen");
    check(back.language == "german" && back.tv_sound == "surround", "the console's settings");
    check(d.volume == 100 && !d.mute_unfocused && back.volume == 35 && back.mute_unfocused, "the sound's volume, and silence in the background");
    check(refused("[sound]\nvolume = 101\n", "line 2:"), "a volume over 100");
    check(refused("[sound]\ndevice = Speakers\n", "line 2:"), "a sound setting there isn't");
    check(back.controls[kCtlZR].empty() && back.controls[kCtlA].size() == 2, "the controls");

    // The enhancements: resolution in percent (or the other recomps' multiples), AA, FSR, shadows, LOD, bloom.
    changed.scale = 150, changed.fxaa = true, changed.fsr = true, changed.fsr_sharpness = 35;
    changed.shadow_resolution = 300, changed.light_resolution = 175, changed.lod_bias = -3, changed.bloom = 85;
    changed.controller = Controller::gamepad;
    changed.interpolate = false;
    changed.interpolation_delay = 60;
    check(parse_settings(settings_text(changed), back, error) && settings_text(back) == settings_text(changed),
          "the enhancements read back the same");
    check(d.interpolate && !back.interpolate, "frame interpolation: on by default, and off reads back");
    check(d.interpolation_delay == 25 && back.interpolation_delay == 60, "the interpolation's delay");
    check(refused("[display]\ninterpolation_delay = 120\n", "line 2:"), "a delay over 100%");
    check(back.scale == 150 && back.fxaa && back.fsr && back.fsr_sharpness == 35, "resolution, AA and FSR");
    check(back.shadow_resolution == 300 && back.light_resolution == 175 && back.lod_bias == -3 && back.bloom == 85,
          "shadows, lights, LOD bias and bloom");
    check(back.controller == Controller::gamepad, "the controller");
    {
        // Aiming: the mouse by default; an older file's motion = gyro is read, and left at the default.
        Settings t;
        check(d.motion == Motion::mouse, "the mouse turns the GamePad by default");
        check(parse_settings("[controls]\nmotion = off\n", t, error) && t.motion == Motion::off, "motion = off");
        check(parse_settings("[controls]\nmotion = gyro\nmotion_speed = 150\n", t, error) && t.motion == Motion::mouse &&
                  t.motion_speed == 150 && settings_text(t).find("gyro") == std::string::npos,
              "an older file's motion = gyro");
        check(refused("[controls]\nmotion = tilt\n", "line 2:"), "a motion there isn't");
    }
    {
        Settings t;
        check(parse_settings("[display]\ninternal_scale = 2\n", t, error) && t.scale == 200, "a multiple, as the other recomps write it");
        check(parse_settings("[display]\ninternal_scale = 75%\n", t, error) && t.scale == 75, "a percentage");
        check(parse_settings("[display]\ntexture_lod_bias = -0.5\n", t, error) && t.lod_bias == -2, "a LOD bias in quarters");
        check(parse_settings("[display]\nwidescreen = 21:9\n", t, error) && t.widescreen == "21:9" &&
                  settings_text(t).find("widescreen = 21:9") != std::string::npos && widescreen_aspect(t, 1920, 1080) == 21.0f / 9.0f,
              "a widescreen shape");
        check(parse_settings("[display]\nwidescreen = auto\n", t, error) && widescreen_aspect(t, 3440, 1440) == 3440.0f / 1440.0f &&
                  widescreen_aspect(t, 1600, 1200) == 16.0f / 9.0f,
              "widescreen the screen's shape, and never narrower than 16:9");
        check(widescreen_aspect(Settings{}, 3440, 1440) == 16.0f / 9.0f, "widescreen off by default");
        check(parse_settings("[display]\nmsaa = 4\n", t, error) && settings_text(t).find("msaa") == std::string::npos,
              "a file from before MSAA was taken off reads, and loses the line");
        check(parse_settings("[display]\nambient_occlusion = 40\n", t, error) &&
                  settings_text(t).find("ambient_occlusion") == std::string::npos,
              "a file with the ambient occlusion's line, briefly a setting, reads, and loses it");
    }
    check(refused("[display]\ninternal_scale = 450%\n", "line 2:"), "a scale over 400%");
    check(refused("[display]\ntexture_lod_bias = 0.3\n", "line 2:"), "a LOD bias that isn't in quarters");
    check(refused("[display]\nbloom = 200\n", "line 2:"), "bloom over 150");
    check(refused("[display]\nwidescreen = 4:1\n", "line 2:"), "a widescreen shape narrower than 16:9 or wider than 32:9");
    check(refused("[display]\nwidescreen = wide\n", "line 2:"), "a widescreen that isn't a shape");
    check(refused("[controls]\ncontroller = remote\n", "line 2:"), "a controller that isn't one");
    check(refused("[display]\ninternal_scale = 9\n", "line 2:"), "a scale of 9");
    check(refused("[display]\ngamepad_screen = beside\n", "line 2:"), "an unknown GamePad screen");
    check(refused("[console]\nlanguage = japanese\n", "line 2:"), "a language the release doesn't have");
    check(refused("[controls]\n\na = key:Escape\n", "line 3:"), "a key the program keeps");
    check(refused("[controls]\na = key:F9\n", "line 2:"), "nor F9 (a capture for a report)");
    check(refused("[controls]\nhome = pad:Guide\n", "line 2:"), "a control the GamePad's settings don't have");
    check(refused("vsync = true\n", "line 1:"), "a key before any section");
    check(refused("[controls]\na = pad:A\na = pad:B\n", "line 3:"), "a control set twice");
    // ---- Values in quotes, a byte-order mark ----
    {
        Settings t;
        check(parse_settings("\xEF\xBB\xBF[display]\nvsync = false\n", t, error) && !t.vsync, "a file saved with a byte-order mark");
        check(parse_settings("[display]\ngpu = Radeon (card #2)\n", t, error) && t.gpu == "Radeon (card", "a # outside quotes starts a comment");
        check(parse_settings("[display]\ngpu = \"Radeon (card #2)\"   # the second one\nmonitor = \"  LG \"\"27\"\" #1 \"\n", t, error) &&
                  t.gpu == "Radeon (card #2)" && t.monitor == "  LG \"27\" #1 ",
              "a value in quotes keeps its #, its quotes and its spaces");
        check(refused("[display]\ngpu = \"Radeon #2\n", "line 2: a value that opens with a quote needs its closing quote"), "a quote left open");
        check(refused("[display]\ngpu = \"Radeon\" 2\n", "line 2: unexpected text after the closing quote"), "text after a closing quote");
        Settings named = d;
        named.monitor = " DELL #1", named.gpu = "\"Quoted\" GPU";
        check(parse_settings(settings_text(named), t, error) && t.monitor == named.monitor && t.gpu == named.gpu,
              "names with a #, a quote or a space at an end read back as they were");
        check(!parse_settings("[display]\nanisotropy = 3\n", t, error) && t.gpu == named.gpu, "a file that doesn't read leaves the settings given untouched");
    }
    // ---- The file in the data folder ----
    {
        // (Named outside the code page, as a Japanese or accented user name makes the data folder's.)
        const std::filesystem::path dir = std::filesystem::temp_directory_path() / u8"windwakerhd_settings_test_設定_Ærø";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        const auto file_text = [&](const char* name) {
            std::ifstream in(dir / name, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        const Settings s = load_settings(dir);
        check(settings_text(s) == text && std::filesystem::exists(dir / "windwakerhd.ini"), "a missing windwakerhd.ini is written with the defaults");
        Settings edited = s;
        edited.look = qilin::host::Look::crt;
        edited.controls[kCtlA] = {{Binding::kKey, 0, "Q"}};
        const Settings again = save_settings(dir, edited) ? load_settings(dir) : s;
        check(again.look == qilin::host::Look::crt && settings_text(again) == settings_text(edited), "saving, then loading, keeps a change");
        check(!std::filesystem::exists(dir / "windwakerhd.ini.tmp"), "the temporary file is gone");
        // A folder nothing can be written in (here: "inside" a file): the defaults, and the game goes on.
        { std::ofstream(dir / "not-a-folder") << "x"; }
        const Settings unwritable = load_settings(dir / "not-a-folder");
        check(settings_text(unwritable) == text, "a folder that can't be written: the defaults, without stopping");
        check(!save_settings(dir / "not-a-folder", edited), "and saving there says it failed");
        // A file with mistakes: the game starts, the good lines kept, the bad ones at their defaults.
        const std::string broken = "[display]\nlook = crt\nvsync = maybe\nanisotropy = 3\n[nonsense]\nbloom = 3\n[display]\nbloom = 40\n"
                                   "[controls]\na = key:Q, pad:Nope\nb = key:W\nwarp = key:E\n";
        { std::ofstream(dir / "windwakerhd.ini", std::ios::binary) << broken; }
        std::vector<std::string> problems;
        const Settings kept = load_settings(dir, &problems);
        check(kept.look == qilin::host::Look::crt && kept.vsync == d.vsync && kept.anisotropy == d.anisotropy && kept.bloom == 40 &&
                  kept.controls[kCtlA] == d.controls[kCtlA] && kept.controls[kCtlB] == std::vector<Binding>{{Binding::kKey, 0, "W"}},
              "a file with mistakes keeps every line that reads; the others (and a whole unknown section) are the defaults");
        check(!problems.empty() && problems[0].find("5 lines") != std::string::npos && problems[0].find("windwakerhd.ini.bad") != std::string::npos,
              "and the problems are told: five of them");
        check(problems.size() == 5 && problems[1].find("line 3:") != std::string::npos, "the first three by their lines, and that the log has the rest");
        check(file_text("windwakerhd.ini.bad") == broken, "the file as it was is kept as windwakerhd.ini.bad");
        Settings reread;
        check(parse_settings(file_text("windwakerhd.ini"), reread, error) && settings_text(reread) == settings_text(kept), "and windwakerhd.ini is written back clean");
        std::vector<std::string> errors;
        const Settings going = parse_settings_keeping_going(broken, errors);
        check(errors.size() == 5 && settings_text(going) == settings_text(kept), "reading on past mistakes gives the same, with each mistake said");
        std::filesystem::remove_all(dir);
    }
    // The GamePad's state from the bindings (input.hpp).
    {
        const auto keys = [](std::initializer_list<const char*> held) {
            return [held](const std::string& k) {
                for (const char* h : held)
                    if (k == h) return true;
                return false;
            };
        };
        GamePadInput in = compose(d, qilin::host::kPadB | qilin::host::kPadLT, keys({"Q", "W"}), 0.0f, 0.0f, 0.5f, 0.25f);
        check(in.hold == (vpad::kA | vpad::kZL | vpad::kL), "buttons: pad B is A, pad LT is ZL, Q is L");
        check(in.ly == 1.0f && in.lx == 0.0f, "W pushes the left stick up");
        check(in.rx == 0.5f && in.ry == 0.25f, "the controller's right stick as it is");
        in = compose(d, 0, keys({"W", "D"}), 0.0f, 0.0f, 0.0f, 0.0f);
        check(in.lx > 0.70f && in.lx < 0.71f && in.ly > 0.70f && in.ly < 0.71f, "two directions: clamped to the circle");
        in = compose(d, qilin::host::kPadLeft | qilin::host::kPadClick, keys({}), 0.0f, 0.0f, 0.0f, 0.0f);
        check(in.hold == vpad::kLeft, "the D-pad; the mouse is bound to nothing by default");
        check(vpad_bit(kCtlStickL) == vpad::kStickL && vpad_bit(kCtlLeftUp) == 0, "bits");
    }

    // The GamePad's motion. A quarter turn left (about its y axis, a second
    // in 100 steps): its x axis points away from the player (-z), a quarter
    // revolution counted, gravity still straight down its y.
    {
        const auto near = [](float a, float b) { return std::fabs(a - b) < 1e-3f; };
        MotionSensors m;
        check(near(m.acc[1], -1) && near(m.dir[0][0], 1), "held upright at first");
        for (int i = 0; i < 100; ++i) turn(m, 0, 1.5707963f, 0, 0.01f);
        check(near(m.dir[0][0], 0) && near(m.dir[0][2], -1) && near(m.dir[2][0], 1), "a quarter turn left");
        check(near(m.angle[1], 0.25f) && near(m.gyro[1], 0.25f) && near(m.angle[0], 0), "its angle and rate, in revolutions");
        check(near(m.acc[0], 0) && near(m.acc[1], -1) && near(m.acc[2], 0), "turning about the vertical leaves gravity as it was");
        // A quarter turn about its x the other way round: its top tips towards
        // the player and its back points up, so its screen faces down and
        // gravity runs out through it (along its +z).
        recentre(m);
        for (int i = 0; i < 100; ++i) turn(m, 1.5707963f, 0, 0, 0.01f);
        check(near(m.dir[1][2], 1) && near(m.dir[2][1], -1), "tilted a quarter turn about x");
        check(near(m.acc[0], 0) && near(m.acc[1], 0) && near(m.acc[2], 1), "gravity along its z");
        // Still a rotation after many small mixed steps: unit axes, square to each other.
        for (int i = 0; i < 100000; ++i) turn(m, 0.3f, -0.7f, 1.1f, 0.003f);
        float worst = 0;
        for (int a = 0; a < 3; ++a)
            for (int b = 0; b < 3; ++b) {
                const float dot = m.dir[a][0] * m.dir[b][0] + m.dir[a][1] * m.dir[b][1] + m.dir[a][2] * m.dir[b][2];
                worst = std::max(worst, std::fabs(dot - (a == b ? 1.0f : 0.0f)));
            }
        check(worst < 1e-5f, "the axes stay a rotation");
        turn(m, 0, 0, 0, 0.01f);
        check(m.gyro[0] == 0 && m.gyro[1] == 0 && m.gyro[2] == 0, "not turning: no rate");
    }
    if (failures) return 1;
    std::puts("settings_test: all passed");
    return 0;
}
