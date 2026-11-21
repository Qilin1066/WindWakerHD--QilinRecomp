// The settings file (settings.hpp): what's written reads back the same, and
// a line that can't be read is refused with its number.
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
    if (failures) return 1;
    std::puts("settings_test: all passed");
    return 0;
}
