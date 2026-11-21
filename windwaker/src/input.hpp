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

struct GamePadInput {
    uint32_t hold = 0;              // VPAD button bits held
    float lx = 0, ly = 0;           // the sticks, -1 to 1 each way (y up)
    float rx = 0, ry = 0;
    bool touched = false;           // the touch screen
    float touch_x = 0, touch_y = 0; // where, 0 to 1 across and down the GamePad's screen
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

// What the game asked of the rumble (VPADControlMotor): whether it should be on now.
bool rumble_on();
void set_rumble(bool on);

}  // namespace windwaker
