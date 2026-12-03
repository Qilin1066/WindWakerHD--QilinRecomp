// The settings file: windwakerhd.ini in the game's data folder
// (host/paths.hpp), as the other Qilin recomps keep theirs: [display],
// [sound], [controls] and [console] sections, written with every key and its comments
// the first time the game runs. The settings menu (F1 or Esc in the game)
// changes them and saves them back; the file can be edited by hand too. A
// preset sets the enhancements' defaults and any key after it overrides one.
// A line that can't be read is said (in the log, and on the screen at the
// start) and left at its default, the file as it was kept beside it as
// windwakerhd.ini.bad, rather than being ignored or stopping the game.
//
// Runtime code: no std::format (macOS 10.15).
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "qilin/host/picture.hpp"

namespace windwaker {

// The Wii U GamePad's buttons, and its sticks' four directions as keys can
// press them (a controller's own sticks move the GamePad's sticks as they are).
enum Control : unsigned {
    kCtlA, kCtlB, kCtlX, kCtlY, kCtlL, kCtlR, kCtlZL, kCtlZR, kCtlPlus, kCtlMinus,
    kCtlUp, kCtlDown, kCtlLeft, kCtlRight, kCtlStickL, kCtlStickR,
    kCtlLeftUp, kCtlLeftDown, kCtlLeftLeft, kCtlLeftRight,
    kCtlRightUp, kCtlRightDown, kCtlRightLeft, kCtlRightRight,
    kControlCount
};
inline constexpr unsigned kButtonCount = kCtlLeftUp;  // the controls before the stick directions
const char* control_name(Control c);   // as the file names it: "zl"
const char* control_label(Control c);  // as the menu shows it: "ZL"

// How the GamePad's own screen (the map, the items) is shown beside the
// television's picture: in a corner of it, in a window of its own, in place
// of it until a key swaps them back, or not at all. (An open choice:
// docs/roadmap-and-design-targets.md.)
enum class GamePadScreen : uint8_t { inset, window, swap, hidden };
const char* gamepad_screen_name(GamePadScreen g);

// The controller the game is given (the owner's choice, 2026-11-22: a Pro
// Controller): pro, a Wii U Pro Controller on the first Wii Remote channel,
// the player's controls feeding it, and the GamePad attached but idle (as on
// a console, where it always is); gamepad, the controls feeding the GamePad,
// its screen, touch and motion. The game asks which at Controller Selection,
// and takes the one whose A is pressed.
enum class Controller : uint8_t { pro, gamepad };
const char* controller_name(Controller c);

// What turns the GamePad (its motion sensors: the game aims with them): a
// controller's gyroscope, the mouse while its right button is held, or
// nothing (it is held still).
enum class Motion : uint8_t { gyro, mouse, off };
const char* motion_name(Motion m);

// One input that presses a control.
struct Binding {
    enum Kind { kPad, kKey, kMouse } kind = kPad;
    uint32_t pad = 0;  // kPad: a qilin::host::PadButton bit
    std::string key;   // kKey: the key's name, as SDL names keys ("X", "Space", "Left")
    bool operator==(const Binding& o) const { return kind == o.kind && pad == o.pad && key == o.key; }
};
// As the file writes it ("pad:A", "key:Space", "mouse"), and as the menu
// shows it ("Pad A", "Space", "Mouse").
std::string binding_text(const Binding& b);
std::string binding_label(const Binding& b);
// The pad buttons that can be bound, by the file's names.
const char* pad_button_name(uint32_t bit);  // null if it isn't one
// Keys kept for the program: Escape and F1 (the menu), F3 (frame times), F9 (a capture for a report), F11 (full screen).
bool key_reserved(const std::string& name);

struct Settings {
    // [display]
    std::string preset = "original";  // original, low-end, desktop
    bool fullscreen = false;          // borderless, at the desktop's mode (F11 or Alt+Enter switch it)
    std::string monitor;              // the display's name (empty: the main one)
    qilin::host::Scaling scaling = qilin::host::Scaling::fit;
    bool smooth = true;               // bilinear; off: nearest pixel
    qilin::host::Look look = qilin::host::Look::plain;
    unsigned scanlines = 60;          // CRT: the gaps between raster lines, 0-100 (percent dark)
    unsigned mask = 30;               // CRT: the phosphor stripes, 0-100
    std::string widescreen = "off";   // off (16:9, the game's), auto (the screen's shape), or a shape "w:h" (21:9); from the next start
    unsigned scale = 100;             // internal_scale: the game's own resolution in percent, 50-400; 0: auto (the screen's height)
    bool fxaa = false;                // FXAA on the picture
    bool fsr = false;                 // AMD FSR 1 to upscale the picture to the window (plain look)
    unsigned fsr_sharpness = 80;      // FSR's sharpening, 0-100 (percent of its most)
    unsigned shadow_resolution = 100; // the shadow maps' size, percent of the game's (1024): 50-400
    unsigned light_resolution = 100;  // the light and ambient-occlusion buffers', percent on top of internal_scale: 100-200
    int lod_bias = 0;                 // texture LOD bias in quarters (-8 to 8: -2 to +2), on the game's compressed textures
    unsigned bloom = 100;             // the bloom's strength, percent of the game's: 0-150
    unsigned anisotropy = 1;          // texture filtering: 1 (the console's), 2, 4, 8 or 16
    bool vsync = true;                // at the display's refresh (no tearing); off: the lowest latency
    bool interpolate = true;          // pictures between the game's 30 a second, one a refresh (with vsync; docs/graphics.md)
    unsigned interpolation_delay = 25;  // percent of a game frame they're behind its newest: 100 all between, less sooner (carried on past it)
    std::string gpu;                  // the graphics device's name (empty: the best one)
    bool performance_overlay = false; // frame rate, 1% and 0.1% lows and frame times in a corner (F3 switches it)
    bool match_refresh = true;        // fullscreen: a refresh that's a multiple of 60 Hz when the desktop's isn't
    bool variable_refresh = false;    // a G-Sync/FreeSync/VRR display: no mode switch, no locking to the refresh
    GamePadScreen gamepad_screen = GamePadScreen::inset;
    unsigned gamepad_size = 30;       // inset: the GamePad's picture's width, as a percentage of the window's
    // [sound]
    unsigned volume = 100;        // the game's sound, 0-100 (percent of it as made)
    bool mute_unfocused = false;  // silent while another program's window has the keyboard
    // [controls]
    Controller controller = Controller::pro;
    bool rumble = true;  // the GamePad's rumble on the controller
    Motion motion = Motion::gyro;
    unsigned motion_speed = 100;  // the motion's speed, 25-400 (percent): gyro turns times it; the mouse 0.1 degrees a pixel at 100
    std::vector<Binding> controls[kControlCount];
    // [console]: what the game reads as the Wii U's own settings
    std::string language = "english";  // english, french, german, spanish, italian (the European release's)
    std::string tv_sound = "stereo";   // mono, stereo, surround
};

Settings default_settings();
// Sets a preset's enhancements (and its name); false for an unknown one.
bool apply_preset(Settings& s, const std::string& name);
// The widescreen setting's aspect ratio (width over height) for a screen of
// w x h pixels; 16:9 when off.
float widescreen_aspect(const Settings& s, uint32_t w, uint32_t h);
// The picture as the display takes it.
qilin::host::Picture picture_of(const Settings& s);

// Read settings from text. On a problem: false, with `error` saying what
// and where ("line 12: ...").
bool parse_settings(const std::string& text, Settings& out, std::string& error);
// The same, reading on past problems: each bad line said in `errors` and left
// out (its setting stays the default), every good one kept.
Settings parse_settings_keeping_going(const std::string& text, std::vector<std::string>& errors);

// The file's text for the given settings, with comments explaining each part.
std::string settings_text(const Settings& s);

// windwakerhd.ini in `folder`: read it, or write the defaults there if it's
// missing (a folder that can't be written: the defaults, said in the log).
// Lines that don't read are left at their defaults: the file as it was is
// copied to windwakerhd.ini.bad, the rest written back, and what was wrong
// added to `problems` (for the screen) and the log. A file that is there but
// can't be read at all stops the program, so that it isn't overwritten.
Settings load_settings(const std::filesystem::path& folder, std::vector<std::string>* problems = nullptr);
// Write it back (through a temporary file, flushed to the disk before it
// takes the old one's place, so a failure leaves the old one); false if it
// can't be written.
bool save_settings(const std::filesystem::path& folder, const Settings& s);
std::filesystem::path settings_file(const std::filesystem::path& folder);

}  // namespace windwaker
