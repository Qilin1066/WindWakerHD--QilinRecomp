#include "settings.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <system_error>

#include "qilin/host/pad.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/system.hpp"

namespace windwaker {
namespace host = qilin::host;

namespace {

constexpr const char* kControlNames[kControlCount] = {
    "a", "b", "x", "y", "l", "r", "zl", "zr", "plus", "minus", "up", "down", "left", "right", "stick_l", "stick_r",
    "left_stick_up", "left_stick_down", "left_stick_left", "left_stick_right",
    "right_stick_up", "right_stick_down", "right_stick_left", "right_stick_right"};
constexpr const char* kControlLabels[kControlCount] = {
    "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "+ (START)", "- (SELECT)", "D-pad up", "D-pad down", "D-pad left",
    "D-pad right", "Left stick, pressed", "Right stick, pressed", "Left stick up", "Left stick down", "Left stick left",
    "Left stick right", "Right stick up", "Right stick down", "Right stick left", "Right stick right"};
constexpr const char* kLanguages[] = {"english", "french", "german", "spanish", "italian"};
constexpr const char* kTvSound[] = {"mono", "stereo", "surround"};
struct PadName {
    const char* name;   // in the file
    const char* label;  // in the menu
    uint32_t bit;
};
constexpr PadName kPadNames[] = {
    {"Up", "Pad Up", host::kPadUp},       {"Down", "Pad Down", host::kPadDown},  {"Left", "Pad Left", host::kPadLeft},
    {"Right", "Pad Right", host::kPadRight}, {"A", "Pad A", host::kPadA},           {"B", "Pad B", host::kPadB},
    {"X", "Pad X", host::kPadX},          {"Y", "Pad Y", host::kPadY},           {"Start", "Pad Start", host::kPadStart},
    {"Back", "Pad Back", host::kPadBack}, {"Guide", "Pad Guide", host::kPadGuide},
    {"LB", "Pad LB", host::kPadLB},       {"RB", "Pad RB", host::kPadRB},        {"LT", "Pad LT", host::kPadLT},
    {"RT", "Pad RT", host::kPadRT},       {"L3", "Pad L3", host::kPadL3},        {"R3", "Pad R3", host::kPadR3},
};

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}
std::string lower(std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

bool parse_binding(const std::string& text, Binding& b, std::string& why) {
    const std::string t = trim(text);
    const std::string l = lower(t);
    if (l == "mouse") {
        b = {Binding::kMouse, 0, {}};
        return true;
    }
    const size_t colon = t.find(':');
    if (colon == std::string::npos) {
        why = "'" + t + "' isn't an input: write pad:<button>, key:<key> or mouse";
        return false;
    }
    const std::string kind = lower(trim(t.substr(0, colon))), name = trim(t.substr(colon + 1));
    if (kind == "pad") {
        for (const PadName& p : kPadNames)
            if (lower(name) == lower(p.name)) {
                b = {Binding::kPad, p.bit, {}};
                return true;
            }
        why = "'" + name + "' isn't a pad button (Up Down Left Right A B X Y Start Back Guide LB RB LT RT L3 R3)";
        return false;
    }
    if (kind == "key") {
        if (name.empty()) {
            why = "key: needs a key's name";
            return false;
        }
        if (key_reserved(name)) {
            why = "key:" + name + " is kept for the program (Escape and F1 open the settings menu, F3 the frame times, F9 a frame and a capture for a report, F11 is full screen)";
            return false;
        }
        b = {Binding::kKey, 0, name};
        return true;
    }
    why = "'" + kind + "' isn't a kind of input (pad, key, mouse)";
    return false;
}

Binding pad(uint32_t bit) { return {Binding::kPad, bit, {}}; }
Binding key(const char* name) { return {Binding::kKey, 0, name}; }

const char* scaling_name(host::Scaling s) {
    switch (s) {
        case host::Scaling::integer: return "integer";
        case host::Scaling::stretch: return "stretch";
        case host::Scaling::fit: break;
    }
    return "fit";
}

}  // namespace

const char* control_name(Control c) { return kControlNames[c]; }
const char* control_label(Control c) { return kControlLabels[c]; }

const char* pad_button_name(uint32_t bit) {
    for (const PadName& p : kPadNames)
        if (p.bit == bit) return p.name;
    return nullptr;
}

bool key_reserved(const std::string& name) {
    const std::string l = lower(trim(name));
    return l == "escape" || l == "f1" || l == "f3" || l == "f9" || l == "f11";
}

std::string binding_text(const Binding& b) {
    switch (b.kind) {
        case Binding::kMouse: return "mouse";
        case Binding::kKey: return "key:" + b.key;
        case Binding::kPad:
            if (const char* n = pad_button_name(b.pad)) return std::string("pad:") + n;
    }
    return "?";
}

std::string binding_label(const Binding& b) {
    switch (b.kind) {
        case Binding::kMouse: return "Mouse";
        case Binding::kKey: return b.key;
        case Binding::kPad:
            for (const PadName& p : kPadNames)
                if (p.bit == b.pad) return p.label;
    }
    return "?";
}

// The GamePad's face buttons where they sit on it: A on the right, B at the
// bottom, X at the top, Y on the left. On an Xbox-style pad those places are
// B, A, Y and X.
float widescreen_aspect(const Settings& s, uint32_t w, uint32_t h) {
    constexpr float kSixteenNine = 16.0f / 9.0f;
    if (s.widescreen == "auto") return w && h ? std::max(kSixteenNine, float(w) / float(h)) : kSixteenNine;
    unsigned a = 0, b = 0;
    if (std::sscanf(s.widescreen.c_str(), "%u:%u", &a, &b) == 2 && a && b) return std::max(kSixteenNine, float(a) / float(b));
    return kSixteenNine;
}

Settings default_settings() {
    Settings s;
    s.controls[kCtlA] = {pad(host::kPadB), key("K")};
    s.controls[kCtlB] = {pad(host::kPadA), key("J")};
    s.controls[kCtlX] = {pad(host::kPadY), key("I")};
    s.controls[kCtlY] = {pad(host::kPadX), key("U")};
    s.controls[kCtlL] = {pad(host::kPadLB), key("Q")};
    s.controls[kCtlR] = {pad(host::kPadRB), key("E")};
    s.controls[kCtlZL] = {pad(host::kPadLT), key("1")};
    s.controls[kCtlZR] = {pad(host::kPadRT), key("3")};
    s.controls[kCtlPlus] = {pad(host::kPadStart), key("Return")};
    s.controls[kCtlMinus] = {pad(host::kPadBack), key("Backspace")};
    s.controls[kCtlUp] = {pad(host::kPadUp), key("Up")};
    s.controls[kCtlDown] = {pad(host::kPadDown), key("Down")};
    s.controls[kCtlLeft] = {pad(host::kPadLeft), key("Left")};
    s.controls[kCtlRight] = {pad(host::kPadRight), key("Right")};
    s.controls[kCtlStickL] = {pad(host::kPadL3), key("F")};
    s.controls[kCtlStickR] = {pad(host::kPadR3), key("H")};
    s.controls[kCtlLeftUp] = {key("W")};
    s.controls[kCtlLeftDown] = {key("S")};
    s.controls[kCtlLeftLeft] = {key("A")};
    s.controls[kCtlLeftRight] = {key("D")};
    s.controls[kCtlRightUp] = {key("Keypad 8")};
    s.controls[kCtlRightDown] = {key("Keypad 2")};
    s.controls[kCtlRightLeft] = {key("Keypad 4")};
    s.controls[kCtlRightRight] = {key("Keypad 6")};
    return s;
}

// A LOD bias in quarters as the file writes it: "-0.5", "0", "1.25".
static std::string lod_text(int quarters) {
    char text[16];
    std::snprintf(text, sizeof text, "%g", quarters / 4.0);
    return text;
}

const char* controller_name(Controller c) { return c == Controller::pro ? "pro" : "gamepad"; }

const char* motion_name(Motion m) {
    switch (m) {
        case Motion::gyro: return "gyro";
        case Motion::mouse: return "mouse";
        case Motion::off: return "off";
    }
    return "?";
}

const char* gamepad_screen_name(GamePadScreen g) {
    switch (g) {
        case GamePadScreen::window: return "window";
        case GamePadScreen::swap: return "swap";
        case GamePadScreen::hidden: return "hidden";
        case GamePadScreen::inset: break;
    }
    return "inset";
}

bool apply_preset(Settings& s, const std::string& name) {
    // (The bloom is taste, not performance: no preset changes it.)
    if (name == "original") {  // the console's picture: its resolution, filtering, shadows, no AA
        s.scale = 100, s.anisotropy = 1, s.vsync = true, s.fxaa = false, s.fsr = false;
        s.shadow_resolution = 100, s.light_resolution = 100, s.lod_bias = 0;
    } else if (name == "low-end") {  // a Raspberry Pi 4-class board: 75%, FSR back up to the screen, smaller shadows
        s.scale = 75, s.anisotropy = 1, s.vsync = true, s.fxaa = false, s.fsr = true;
        s.shadow_resolution = 50, s.light_resolution = 100, s.lod_bias = 0;
    } else if (name == "desktop") {  // a desktop GPU: the screen's resolution, 16x anisotropic, sharper shadows
        s.scale = 0, s.anisotropy = 16, s.vsync = true, s.fxaa = false, s.fsr = true;  // scale: auto (the screen's height)
        s.shadow_resolution = 200, s.light_resolution = 150, s.lod_bias = 0;
    } else {
        return false;
    }
    s.preset = name;
    return true;
}

host::Picture picture_of(const Settings& s) {
    host::Picture p;
    p.scaling = s.scaling;
    p.smooth = s.smooth;
    p.look = s.look;
    p.scanlines = float(s.scanlines) / 100.0f;
    p.mask = float(s.mask) / 100.0f;
    p.vsync = s.vsync;
    p.match_refresh = s.match_refresh;
    p.variable_refresh = s.variable_refresh;
    return p;
}

namespace {

// Every line; a bad one stops it, or with keep_going is said and skipped (the rest still read).
bool parse_lines(const std::string& text, Settings& out, std::vector<std::string>& errors, bool keep_going) {
    Settings s = default_settings();
    std::istringstream in(text);
    std::string line, section;
    bool seen[kControlCount] = {};
    for (int n = 1; std::getline(in, line); ++n) {
      const auto one = [&]() -> bool {
        const auto fail = [&](const std::string& why) {
            errors.push_back("line " + std::to_string(n) + ": " + why);
            return false;
        };
        if (n == 1 && line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);  // (a byte-order mark, as some editors save)
        // A # starts a comment, except inside a value written in double quotes (a display or a
        // graphics device can be called "Monitor #2"); there, "" is a quote.
        std::string value;
        if (const size_t hash = line.find('#'), eq = line.find('='); eq != std::string::npos && (hash == std::string::npos || eq < hash)) {
            const std::string rest = trim(line.substr(eq + 1));
            if (!rest.empty() && rest.front() == '"') {
                size_t at = 1;
                for (;; ++at) {
                    if (at >= rest.size()) return fail("a value that opens with a quote needs its closing quote");
                    if (rest[at] != '"') value += rest[at];
                    else if (at + 1 < rest.size() && rest[at + 1] == '"') value += '"', ++at;
                    else break;
                }
                const std::string after = trim(rest.substr(at + 1));
                if (!after.empty() && after.front() != '#') return fail("unexpected text after the closing quote");
            } else {
                value = trim(rest.substr(0, rest.find('#')));
            }
            line.erase(eq + 1);
        } else if (hash != std::string::npos) {
            line.erase(hash);
        }
        line = trim(line);
        if (line.empty()) return true;
        if (line.front() == '[') {
            if (line.back() != ']') return fail("a section is written [name]");
            section = lower(trim(line.substr(1, line.size() - 2)));
            if (section != "display" && section != "sound" && section != "controls" && section != "console")
                return fail("there's no section [" + section + "] (display, sound, controls, console)");
            return true;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) return fail("expected name = value");
        const std::string name = lower(trim(line.substr(0, eq)));
        if (section.empty()) return fail("'" + name + "' comes before any [section]");
        if (section == "?") return true;  // under a section that isn't one (said once, at its line)
        const std::string v = lower(value);
        bool ok = true;
        const auto boolean = [&](bool& to) {
            if (v == "true") to = true;
            else if (v == "false") to = false;
            else ok = false;
            return ok ? true : fail(name + " is true or false");
        };
        const auto number = [&](unsigned& to, unsigned lo, unsigned hi) {
            unsigned x = 0;
            ok = !v.empty() && v.size() <= 4;
            for (char ch : v) ok = ok && std::isdigit(static_cast<unsigned char>(ch)), x = x * 10 + unsigned(ch - '0');
            if (!ok || x < lo || x > hi) return fail(name + " is a whole number from " + std::to_string(lo) + " to " + std::to_string(hi));
            to = x;
            return true;
        };
        if (section == "display") {
            if (name == "preset") {
                if (!apply_preset(s, v)) return fail("the presets are original, low-end and desktop");
            } else if (name == "fullscreen") {
                if (!boolean(s.fullscreen)) return false;
            } else if (name == "monitor") {
                s.monitor = value;
            } else if (name == "scaling") {
                if (v == "integer") s.scaling = host::Scaling::integer;
                else if (v == "fit") s.scaling = host::Scaling::fit;
                else if (v == "stretch") s.scaling = host::Scaling::stretch;
                else return fail("scaling is integer, fit or stretch");
            } else if (name == "smooth") {
                if (!boolean(s.smooth)) return false;
            } else if (name == "look") {
                if (v == "plain") s.look = host::Look::plain;
                else if (v == "crt") s.look = host::Look::crt;
                else return fail("look is plain or crt");
            } else if (name == "scanlines") {
                if (!number(s.scanlines, 0, 100)) return false;
            } else if (name == "mask") {
                if (!number(s.mask, 0, 100)) return false;
            } else if (name == "widescreen") {
                if (v != "off" && v != "auto") {
                    unsigned w = 0, h = 0;
                    char tail = 0;
                    if (std::sscanf(v.c_str(), "%u:%u%c", &w, &h, &tail) != 2 || !w || !h || w * 9 < h * 16 || w * 9 > h * 32)
                        return fail("widescreen is off, auto, or a shape from 16:9 to 32:9 (21:9)");
                }
                s.widescreen = v;
            } else if (name == "internal_scale") {
                // auto, a percentage (50% to 400%), or a multiple (1 to 4, as the other Qilin recomps write it)
                if (v == "auto" || v == "0") {
                    s.scale = 0;
                } else if (!v.empty() && v.back() == '%') {
                    unsigned pc = 0;
                    bool digits = v.size() > 1 && v.size() <= 4;
                    for (size_t i = 0; i + 1 < v.size(); ++i)
                        digits = digits && std::isdigit(static_cast<unsigned char>(v[i])), pc = pc * 10 + unsigned(v[i] - '0');
                    if (!digits || pc < 50 || pc > 400) return fail("internal_scale is auto, 50% to 400%, or 1 to 4");
                    s.scale = pc;
                } else {
                    unsigned multiple = 0;
                    if (!number(multiple, 1, 4)) return false;
                    s.scale = multiple * 100;
                }
            } else if (name == "msaa" || name == "ambient_occlusion") {
                // Taken off (2026-11-24): MSAA did nothing in this game's deferred passes, and
                // internal_scale supersamples; the ambient occlusion is off, not a setting
                // (the owner's call; renderer.cpp). A file that still has either reads as before.
            } else if (name == "fxaa") {
                if (!boolean(s.fxaa)) return false;
            } else if (name == "fsr") {
                if (!boolean(s.fsr)) return false;
            } else if (name == "fsr_sharpness") {
                if (!number(s.fsr_sharpness, 0, 100)) return false;
            } else if (name == "shadow_resolution") {
                if (!number(s.shadow_resolution, 50, 400)) return false;
            } else if (name == "light_resolution") {
                if (!number(s.light_resolution, 100, 200)) return false;
            } else if (name == "bloom") {
                if (!number(s.bloom, 0, 150)) return false;
            } else if (name == "texture_lod_bias") {
                // A decimal in quarters, -2 to +2: "-0.5", "+1", "0.25".
                char* end = nullptr;
                const double q = std::strtod(v.c_str(), &end) * 4.0;
                if (v.empty() || end != v.c_str() + v.size() || q < -8.0 || q > 8.0 || q != std::floor(q))
                    return fail("texture_lod_bias is -2 to 2, in quarters (-0.5, 0, 0.25, 1)");
                s.lod_bias = static_cast<int>(q);
            } else if (name == "anisotropy") {
                unsigned a = 0;  // (not stored until it is known good: a refused 3 mustn't stay)
                if (!number(a, 1, 16)) return false;
                if (a & (a - 1)) return fail("anisotropy is 1, 2, 4, 8 or 16");
                s.anisotropy = a;
            } else if (name == "vsync") {
                if (!boolean(s.vsync)) return false;
            } else if (name == "frame_interpolation") {
                if (!boolean(s.interpolate)) return false;
            } else if (name == "interpolation_delay") {
                if (!number(s.interpolation_delay, 0, 100)) return false;
            } else if (name == "gpu") {
                s.gpu = value;
            } else if (name == "performance_overlay") {
                if (!boolean(s.performance_overlay)) return false;
            } else if (name == "match_refresh") {
                if (!boolean(s.match_refresh)) return false;
            } else if (name == "variable_refresh") {
                if (!boolean(s.variable_refresh)) return false;
            } else if (name == "gamepad_screen") {
                if (v == "inset") s.gamepad_screen = GamePadScreen::inset;
                else if (v == "window") s.gamepad_screen = GamePadScreen::window;
                else if (v == "swap") s.gamepad_screen = GamePadScreen::swap;
                else if (v == "hidden") s.gamepad_screen = GamePadScreen::hidden;
                else return fail("gamepad_screen is inset, window, swap or hidden");
            } else if (name == "gamepad_size") {
                if (!number(s.gamepad_size, 10, 50)) return false;
            } else {
                return fail("[display] has no '" + name +
                            "' (preset fullscreen monitor scaling smooth look scanlines mask widescreen internal_scale fxaa fsr "
                            "fsr_sharpness shadow_resolution light_resolution texture_lod_bias bloom anisotropy vsync frame_interpolation interpolation_delay gpu "
                            "performance_overlay match_refresh variable_refresh gamepad_screen gamepad_size)");
            }
            return true;
        }
        if (section == "sound") {
            if (name == "volume") {
                if (!number(s.volume, 0, 100)) return false;
            } else if (name == "mute_unfocused") {
                if (!boolean(s.mute_unfocused)) return false;
            } else {
                return fail("[sound] has no '" + name + "' (volume mute_unfocused)");
            }
            return true;
        }
        if (section == "console") {
            const auto one_of = [&](std::string& to, const auto& names, const char* list) {
                for (const char* candidate : names)
                    if (v == candidate) {
                        to = candidate;
                        return true;
                    }
                return fail(name + " is one of: " + list);
            };
            if (name == "language") {
                if (!one_of(s.language, kLanguages, "english french german spanish italian")) return false;
            } else if (name == "tv_sound") {
                if (!one_of(s.tv_sound, kTvSound, "mono stereo surround")) return false;
            } else {
                return fail("[console] has no '" + name + "' (language tv_sound)");
            }
            return true;
        }
        // [controls]
        if (name == "controller") {
            if (v == "pro") s.controller = Controller::pro;
            else if (v == "gamepad") s.controller = Controller::gamepad;
            else return fail("controller is pro or gamepad");
            return true;
        }
        if (name == "rumble") {
            if (!boolean(s.rumble)) return false;
            return true;
        }
        if (name == "motion") {
            if (v == "gyro") s.motion = Motion::gyro;
            else if (v == "mouse") s.motion = Motion::mouse;
            else if (v == "off") s.motion = Motion::off;
            else return fail("motion is gyro, mouse or off");
            return true;
        }
        if (name == "motion_speed") {
            if (!number(s.motion_speed, 25, 400)) return false;
            return true;
        }
        unsigned c = 0;
        while (c < kControlCount && name != kControlNames[c]) ++c;
        if (c == kControlCount)
            return fail("'" + name + "' isn't one of the GamePad's controls (a b x y l r zl zr plus minus up down left right "
                        "stick_l stick_r, left_stick_up/down/left/right, right_stick_up/down/left/right), rumble, motion or "
                        "motion_speed");
        if (seen[c]) return fail("'" + name + "' is set twice");
        seen[c] = true;
        std::vector<Binding> bindings;  // (the control's own are kept if the line doesn't read)
        std::istringstream items(value);
        for (std::string item; std::getline(items, item, ',');) {
            if (trim(item).empty()) continue;
            Binding b;
            std::string why;
            if (!parse_binding(item, b, why)) return fail(why);
            bindings.push_back(b);
        }
        s.controls[c] = std::move(bindings);
        return true;
      };
        if (!one()) {
            if (!keep_going) return false;
            // (A section that isn't one: what follows it belongs to none, until the next.)
            if (!line.empty() && line.front() == '[') section = "?";
        }
    }
    out = std::move(s);
    return errors.empty();
}

}  // namespace

bool parse_settings(const std::string& text, Settings& out, std::string& error) {
    std::vector<std::string> errors;
    Settings s;
    if (!parse_lines(text, s, errors, false)) {
        error = errors.empty() ? std::string("unreadable") : errors.front();
        return false;
    }
    error.clear();
    out = std::move(s);
    return true;
}

Settings parse_settings_keeping_going(const std::string& text, std::vector<std::string>& errors) {
    errors.clear();
    Settings s;
    parse_lines(text, s, errors, true);
    return s;
}

std::string settings_text(const Settings& s) {
    const auto b = [](bool v) { return v ? "true" : "false"; };
    // A value as the file holds it: in quotes where it has a # (else a comment), opens with a
    // quote, or begins or ends with white space (a tab too), which reading would trim. A line
    // break can't be kept in a line: a name with one (from a driver) is written with spaces.
    const auto q = [](std::string v) {
        std::replace_if(v.begin(), v.end(), [](char ch) { return ch == '\n' || ch == '\r'; }, ' ');
        const auto space = [](char ch) { return std::isspace(static_cast<unsigned char>(ch)) != 0; };
        if (v.find('#') == std::string::npos && (v.empty() || (v.front() != '"' && !space(v.front()) && !space(v.back())))) return v;
        std::string out = "\"";
        for (char ch : v) out += ch == '"' ? std::string("\"\"") : std::string(1, ch);
        return out + "\"";
    };
    std::string t =
        "# The Wind Waker HD QilinRecomp settings. The settings menu (F1 or Esc in the game) changes these and\n"
        "# saves them here; any text editor works too. Delete the file to get the defaults back.\n"
        "# Each line is name = value; # starts a comment. A value with a # in it is written in double\n"
        "# quotes (monitor = \"Monitor #2\"), and a quote inside those twice.\n"
        "\n"
        "[display]\n"
        "# A preset sets the enhancements below it: original (the console's picture), low-end (a Raspberry Pi\n"
        "# 4-class board), desktop (the screen's resolution, 16x anisotropic filtering). Keys after it override it.\n"
        "preset = " + s.preset + "\n"
        "# Borderless full screen (F11 or Alt+Enter switch it), and on which display (its name; empty: the main one).\n"
        "fullscreen = " + b(s.fullscreen) + "\n"
        "monitor = " + q(s.monitor) + "\n"
        "# The picture's size: integer (whole multiples of the game's, the sharpest), fit (the largest that\n"
        "# keeps its shape) or stretch (the whole window). smooth: filtered; false: nearest pixel.\n"
        "scaling = " + scaling_name(s.scaling) + "\n"
        "smooth = " + b(s.smooth) + "\n"
        "# Its look: plain, or crt (a CRT television: raster lines and phosphor stripes). For crt, how dark the\n"
        "# gaps between lines are and how strong the stripes, 0 to 100.\n"
        "look = " + (s.look == host::Look::crt ? "crt" : "plain") + "\n"
        "scanlines = " + std::to_string(s.scanlines) + "\n"
        "mask = " + std::to_string(s.mask) + "\n"
        "# Widescreen: off (16:9, the game's), auto (the screen's shape), or a shape such as 21:9 or 32:9. Wider\n"
        "# shows more to each side; the menus and the HUD stay in the middle. From the next start.\n"
        "widescreen = " + s.widescreen + "\n"
        "# The game's resolution, in percent of its own (1920x1080): 50% to 400%, or auto (the screen's height).\n"
        "# Above 100% is sharper and smoother (supersampling); below, faster (FSR brings it back up). The GPU's\n"
        "# work grows with the square.\n"
        "internal_scale = " + (s.scale ? std::to_string(s.scale) + "%" : std::string("auto")) + "\n"
        "# Anti-aliasing: fxaa smooths the finished picture's edges (internal_scale above 100% does it better).\n"
        "fxaa = " + b(s.fxaa) + "\n"
        "# AMD FSR 1: upscales the picture to the window, edges kept sharp (the plain look; not with integer\n"
        "# scaling). fsr_sharpness: 0 to 100.\n"
        "fsr = " + b(s.fsr) + "\n"
        "fsr_sharpness = " + std::to_string(s.fsr_sharpness) + "\n"
        "# Shadows' resolution, percent of the game's: 50 to 400 (more is sharper, and uses more video memory).\n"
        "shadow_resolution = " + std::to_string(s.shadow_resolution) + "\n"
        "# The light and ambient-occlusion buffers' resolution on top of internal_scale, percent: 100 to 200\n"
        "# (more lessens the haloes of light around edges).\n"
        "light_resolution = " + std::to_string(s.light_resolution) + "\n"
        "# Texture LOD bias on the game's compressed textures: -2 to 2 in quarters (below 0 sharper, maybe shimmering).\n"
        "texture_lod_bias = " + lod_text(s.lod_bias) + "\n"
        "# The bloom (the glow round bright things), percent of the game's: 0 to 150.\n"
        "bloom = " + std::to_string(s.bloom) + "\n"
        "# Texture filtering at an angle: 1 (the console's), 2, 4, 8 or 16.\n"
        "anisotropy = " + std::to_string(s.anisotropy) + "\n"
        "# vsync: true, no tearing; false, the lowest latency.\n"
        "vsync = " + b(s.vsync) + "\n"
        "# Frame interpolation (with vsync): the game makes 30 pictures a second, and pictures for the\n"
        "# display's other refreshes are made from its own values, blended. interpolation_delay: how far\n"
        "# behind the game's newest picture they are, 0 to 100 (percent of a thirtieth of a second): 100\n"
        "# all between two of the game's (the smoothest, a thirtieth of a second more latency); less,\n"
        "# sooner, carried on past the newest as things were moving (a little overshoot where they stop\n"
        "# or turn). 25 by default.\n"
        "frame_interpolation = " + b(s.interpolate) + "\n"
        "interpolation_delay = " + std::to_string(s.interpolation_delay) + "\n"
        "# The graphics device, by name (empty: the best one).\n"
        "gpu = " + q(s.gpu) + "\n"
        "# Frame rate, 1% and 0.1% lows and recent frame times in a corner (F3 switches it).\n"
        "performance_overlay = " + b(s.performance_overlay) + "\n"
        "# Fullscreen on a display whose refresh isn't a multiple of 60 Hz (75, 144, 165 Hz): switch to the\n"
        "# highest refresh at the same resolution that is (120 Hz on a 144 Hz monitor), so frames are even.\n"
        "match_refresh = " + b(s.match_refresh) + "\n"
        "# A G-Sync, FreeSync or VRR display with it on in its driver: no switch and no locking to the refresh.\n"
        "variable_refresh = " + b(s.variable_refresh) + "\n"
        "# The GamePad's own screen (the map and the items): inset (in a corner of the picture), window (a\n"
        "# window of its own), swap (in place of the television's picture; Tab swaps them), hidden.\n"
        "# gamepad_size: the inset's width, as a percentage of the window's, 10 to 50.\n"
        "gamepad_screen = " + gamepad_screen_name(s.gamepad_screen) + "\n"
        "gamepad_size = " + std::to_string(s.gamepad_size) + "\n"
        "\n"
        "[sound]\n"
        "# The game's sound, 0 to 100 (percent of it as made), and whether it is silent while another\n"
        "# program's window has the keyboard.\n"
        "volume = " + std::to_string(s.volume) + "\n"
        "mute_unfocused = " + b(s.mute_unfocused) + "\n"
        "\n"
        "[controls]\n"
        "# The controller the game is given: pro (a Wii U Pro Controller: the game on the television alone)\n"
        "# or gamepad (the Wii U GamePad: its screen, touch and motion too). Pick it at Controller Selection.\n"
        "controller = " + std::string(controller_name(s.controller)) + "\n"
        "# The rumble, on the controller.\n"
        "rumble = " + b(s.rumble) + "\n"
        "# What turns the GamePad (the game aims by its motion): gyro (a controller's gyroscope, if it has one),\n"
        "# mouse (moving the mouse with its right button held), or off. motion_speed: 25 to 400 (percent).\n"
        "motion = " + motion_name(s.motion) + "\n"
        "motion_speed = " + std::to_string(s.motion_speed) + "\n"
        "# The Wii U GamePad. Each of its controls takes a list of inputs, separated by commas; an empty list\n"
        "# leaves it unused. The settings menu's Controls page sets them by pressing them.\n"
        "#   pad:<button>  a controller's button by an Xbox pad's names: Up Down Left Right A B X Y Start Back\n"
        "#                 Guide LB RB LT RT L3 R3\n"
        "#   key:<name>    a key, as SDL names it: A-Z, 0-9, Up, Down, Left, Right, Space, Return, Backspace,\n"
        "#                 Tab, Left Shift, Keypad 8 ... (not Escape, F1, F3, F9 or F11: they're the program's)\n"
        "#   mouse         the mouse's left button\n"
        "# The face buttons are where they sit on the GamePad: its A is on the right, which is an Xbox pad's B.\n"
        "# A controller's sticks are the GamePad's sticks; the left_stick_ and right_stick_ lines are keys for\n"
        "# them, each pushing its stick all the way.\n";
    for (unsigned c = 0; c < kControlCount; ++c) {
        t += kControlNames[c];
        t += " =";
        for (size_t i = 0; i < s.controls[c].size(); ++i) t += (i ? ", " : " ") + binding_text(s.controls[c][i]);
        t += "\n";
    }
    t += "\n"
         "[console]\n"
         "# What the game reads as the Wii U's own settings, from the next start.\n"
         "# language: english, french, german, spanish or italian (the European release's).\n"
         "language = " + s.language + "\n"
         "# tv_sound: mono, stereo or surround.\n"
         "tv_sound = " + s.tv_sound + "\n";
    return t;
}

std::filesystem::path settings_file(const std::filesystem::path& folder) { return folder / "windwakerhd.ini"; }

bool save_settings(const std::filesystem::path& folder, const Settings& s) {
    const std::filesystem::path file = settings_file(folder);
    std::filesystem::path tmp = file;
    tmp += ".tmp";  // (not through string(): a name outside the code page would throw there)
    // Flushed to the disk and closed before it takes the old file's place; either failing leaves the old file as it was.
    std::FILE* out = qilin::open_file(tmp, "wb");
    if (!out) return false;
    const std::string text = settings_text(s);
    bool ok = std::fwrite(text.data(), 1, text.size(), out) == text.size();
    ok = qilin::rt::sync_file(out) && ok;
    ok = std::fclose(out) == 0 && ok;
    std::error_code ec;
    if (ok) {
        std::filesystem::rename(tmp, file, ec);
        ok = !ec;
    }
    if (!ok) std::filesystem::remove(tmp, ec);
    return ok;
}

Settings load_settings(const std::filesystem::path& folder, std::vector<std::string>* problems) {
    const std::filesystem::path file = settings_file(folder);
    const std::string name = qilin::utf8_path(file);
    std::string text;
    bool read = false;
    {
        std::ifstream in(file, std::ios::binary);
        if (in) {
            std::stringstream buf;
            buf << in.rdbuf();
            text = buf.str();
            read = !in.bad() && !buf.bad();
        }
    }
    if (read) {
        Settings s;
        std::string error;
        if (parse_settings(text, s, error)) {
            qilin::rt::log("settings: read %s", name.c_str());
            return s;
        }
        // A mistake in the file (an edit, a setting from another version) needn't stop the game: the
        // lines that read are kept, the others go back to their defaults, and the file as it was is
        // kept beside it as windwakerhd.ini.bad.
        std::vector<std::string> errors;
        s = parse_settings_keeping_going(text, errors);
        std::filesystem::path bad = file;
        bad += ".bad";
        std::error_code ec;
        std::filesystem::copy_file(file, bad, std::filesystem::copy_options::overwrite_existing, ec);
        for (const std::string& e : errors) qilin::rt::log("settings: %s, %s: left at its default", name.c_str(), e.c_str());
        const bool kept = !ec && save_settings(folder, s);
        qilin::rt::log("settings: %zu line%s of %s didn't read%s", errors.size(), errors.size() == 1 ? "" : "s", name.c_str(),
                       kept ? " (the file as it was is windwakerhd.ini.bad; the rest is kept)" : "");
        if (problems) {
            problems->push_back("windwakerhd.ini: " + std::to_string(errors.size()) + (errors.size() == 1 ? " line" : " lines") +
                                " didn't read and went back to the default" + (kept ? " (the old file is windwakerhd.ini.bad)" : "") + ":");
            for (size_t i = 0; i < errors.size() && i < 3; ++i) problems->push_back("  " + errors[i]);
            if (errors.size() > 3) problems->push_back("  ... (the log has the rest)");
        }
        return s;
    }
    // There, but it can't be read (another program has it, or the disk failed): stopping keeps it,
    // where going on would write the defaults over it.
    std::error_code read_ec;
    if (std::filesystem::exists(file, read_ec) || read_ec)
        qilin::rt::fatal(nullptr, "cannot read %s (the existing settings have been kept)", name.c_str());
    const Settings s = default_settings();
    // A folder that can't be written (read-only, full) needn't stop the game: the defaults, said so.
    if (!save_settings(folder, s))
        qilin::rt::log("settings: %s can't be written (a read-only or full folder?): playing with the defaults, and changes "
                       "made in the menu won't be kept", name.c_str());
    else
        qilin::rt::log("settings: wrote the defaults to %s", name.c_str());
    return s;
}

}  // namespace windwaker
