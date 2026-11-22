// The GamePad as the game reads it: built on the window's thread from the
// controller, the keyboard and the bindings in the settings, read by VPADRead
// on the game's (vpad.cpp).
//
// Runtime code: no std::format.
#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "settings.hpp"

namespace windwaker {

// VPADStatus's button bits.
namespace vpad {
inline constexpr uint32_t kA = 0x8000, kB = 0x4000, kX = 0x2000, kY = 0x1000, kLeft = 0x0800, kRight = 0x0400,
                          kUp = 0x0200, kDown = 0x0100, kZL = 0x0080, kZR = 0x0040, kL = 0x0020, kR = 0x0010,
                          kPlus = 0x0008, kMinus = 0x0004, kHome = 0x0002, kStickR = 0x00020000, kStickL = 0x00040000;
}

// The bit a control sets (0 for the stick directions, which move a stick).
uint32_t vpad_bit(Control c);

// The GamePad's motion sensors, as VPADRead gives them. Its own axes: x to
// the right of its screen, y up it, z out of it towards the player. The
// world's: y up, the others as the GamePad's when it is held upright facing
// the television (where it starts, and comes back to: recentre).
struct MotionSensors {
    float acc[3] = {0, -1, 0};  // the accelerometer, in g, along its axes: gravity, as it is held still
    float gyro[3] = {};         // how fast it turns about its axes, revolutions a second
    float angle[3] = {};        // how far it has turned about them, revolutions
    float dir[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};  // its x, y and z axes in the world
};
// The GamePad turned at `rx`, `ry`, `rz` radians a second about its own axes
// (anticlockwise looking down an axis is positive) for `dt` seconds.
void turn(MotionSensors& m, float rx, float ry, float rz, float dt);
void recentre(MotionSensors& m);

struct GamePadInput {
    uint32_t hold = 0;              // VPAD button bits held
    float lx = 0, ly = 0;           // the sticks, -1 to 1 each way (y up)
    float rx = 0, ry = 0;
    bool touched = false;           // the touch screen
    float touch_x = 0, touch_y = 0; // where, 0 to 1 across and down the GamePad's screen
    MotionSensors motion;
};

// The GamePad's state from the controls' bindings: `pad` the controller's
// buttons (host::PadButton bits), `key_down` whether a key (by SDL's name) is
// held, the controller's sticks as they are. A key bound to a stick's
// direction pushes it all the way; the stick is then clamped to the circle.
GamePadInput compose(const Settings& s, uint32_t pad, const std::function<bool(const std::string&)>& key_down, float lx,
                     float ly, float rx, float ry);

// The latest state, as the window's thread last set it (nothing held, until it does).
void set_gamepad(const GamePadInput& in);
GamePadInput gamepad();

// The controller the game is given (Settings::controller), as the window's
// thread last set it; the GamePad's and the Pro Controller's reads go by it.
void set_controller(Controller c);
Controller controller();

// WPADProButton's bits (the Pro Controller's buttons, as KPADStatus holds them).
namespace pro {
inline constexpr uint32_t kUp = 0x1, kLeft = 0x2, kZR = 0x4, kX = 0x8, kA = 0x10, kY = 0x20, kB = 0x40, kZL = 0x80, kR = 0x200,
                          kPlus = 0x400, kHome = 0x800, kMinus = 0x1000, kL = 0x2000, kDown = 0x4000, kRight = 0x8000,
                          kStickR = 0x10000, kStickL = 0x20000, kLStickLeft = 0x40000, kLStickRight = 0x80000,
                          kLStickDown = 0x100000, kLStickUp = 0x200000, kRStickLeft = 0x400000, kRStickRight = 0x800000,
                          kRStickDown = 0x1000000, kRStickUp = 0x2000000;
}
// The Pro Controller's buttons for the same controls: the GamePad's buttons
// as the Pro Controller's (it has the same ones), and its sticks past half
// way as the stick-emulation bits.
uint32_t pro_buttons(const GamePadInput& in);

// What the game asked of the rumble (VPADControlMotor, WPADControlMotor): whether it should be on now.
bool rumble_on();
void set_rumble(bool on);

}  // namespace windwaker
