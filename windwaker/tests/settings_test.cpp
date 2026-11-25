// The settings file (settings.hpp): what's written reads back the same, and
// a line that can't be read is refused with its number.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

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
    changed.controls[kCtlA] = {{Binding::kMouse, 0, {}}, {Binding::kKey, 0, "Left Shift"}};
    changed.controls[kCtlZR].clear();
    check(parse_settings(settings_text(changed), back, error), ("changed settings don't read back: " + error).c_str());
    check(settings_text(back) == settings_text(changed), "changed settings read back differently");
    check(back.gamepad_screen == GamePadScreen::window && back.gamepad_size == 42, "the GamePad's screen");
    check(back.language == "german" && back.tv_sound == "surround", "the console's settings");
    check(back.controls[kCtlZR].empty() && back.controls[kCtlA].size() == 2, "the controls");

    // The enhancements: resolution in percent (or the other recomps' multiples), AA, FSR, shadows, LOD, bloom.
    changed.scale = 150, changed.fxaa = true, changed.fsr = true, changed.fsr_sharpness = 35;
    changed.shadow_resolution = 300, changed.light_resolution = 175, changed.lod_bias = -3, changed.bloom = 85;
    changed.controller = Controller::gamepad;
    changed.interpolate = false;
    changed.interpolation_delay = 25;
    check(parse_settings(settings_text(changed), back, error) && settings_text(back) == settings_text(changed),
          "the enhancements read back the same");
    check(d.interpolate && !back.interpolate, "frame interpolation: on by default, and off reads back");
    check(d.interpolation_delay == 50 && back.interpolation_delay == 25, "the interpolation's delay");
    check(refused("[display]\ninterpolation_delay = 120\n", "line 2:"), "a delay over 100%");
    check(back.scale == 150 && back.fxaa && back.fsr && back.fsr_sharpness == 35, "resolution, AA and FSR");
    check(back.shadow_resolution == 300 && back.light_resolution == 175 && back.lod_bias == -3 && back.bloom == 85,
          "shadows, lights, LOD bias and bloom");
    check(back.controller == Controller::gamepad, "the controller");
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
    check(refused("[controls]\nhome = pad:Guide\n", "line 2:"), "a control the GamePad's settings don't have");
    check(refused("vsync = true\n", "line 1:"), "a key before any section");
    check(refused("[controls]\na = pad:A\na = pad:B\n", "line 3:"), "a control set twice");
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
