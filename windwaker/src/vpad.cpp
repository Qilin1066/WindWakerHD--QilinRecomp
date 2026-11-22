// vpad: the Wii U GamePad, read from input.hpp's state.
//
// The buttons, the sticks, the touch screen and the motion sensors are the
// player's (input.hpp: the GamePad turned by a controller's gyroscope or the
// mouse; the sensors' units and axes as docs/runtime.md has them, unconfirmed
// against the console). The touch screen's raw coordinates are 0 to 4095
// across its width and height; the calibration the system starts with maps
// them to the screen's 854 x 480 pixels, and a program's own calibration
// (VPADSetTPCalibrationParam) is applied as given.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "cafe.hpp"
#include "input.hpp"
#include "qilin/rt/system.hpp"

namespace windwaker {

using namespace qilin;

namespace {

constexpr uint32_t kStatusSize = 0xAC;
constexpr int32_t kReadSuccess = 0, kInvalidController = -2;
namespace field {
constexpr uint32_t hold = 0x00, trigger = 0x04, release = 0x08, left = 0x0C, right = 0x14, acc = 0x1C, acc_magnitude = 0x28,
                   acc_variation = 0x2C, acc_vertical = 0x30, gyro = 0x38, angle = 0x44, error = 0x50, tp_normal = 0x52,
                   tp_filtered1 = 0x5A, tp_filtered2 = 0x62, direction = 0x6C, mag = 0x94, slide_volume = 0xA0,
                   battery = 0xA1, mic = 0xA2, slide_volume_ex = 0xA3;
}

struct Calibration {
    uint16_t adjust_x = 0, adjust_y = 0;
    float scale_x = 854.0f / 4096.0f, scale_y = 480.0f / 4096.0f;
};

std::mutex g_mutex;
uint32_t g_previous = 0;  // the buttons the last read returned held
Calibration g_calibration;
uint32_t g_lcd_mode = 0xFF;  // on

void put_float(uint32_t a, float v) { rt::poke32(a, std::bit_cast<uint32_t>(v)); }
void put_vec3(uint32_t a, float x, float y, float z) {
    put_float(a, x);
    put_float(a + 4, y);
    put_float(a + 8, z);
}

void put_touch(uint32_t a, const GamePadInput& in) {
    const auto raw = [](float f) { return static_cast<uint16_t>(std::lround(std::clamp(f, 0.0f, 1.0f) * 4095.0f)); };
    rt::poke16(a + 0, in.touched ? raw(in.touch_x) : 0);
    rt::poke16(a + 2, in.touched ? raw(in.touch_y) : 0);
    rt::poke16(a + 4, in.touched ? 1 : 0);
    // Validity: 0 both coordinates valid, 3 neither. Untouched, the console
    // reports neither valid, and the game goes by this, not by `touched`:
    // with 0 it saw a finger held at the corner, and its menus took no buttons.
    rt::poke16(a + 6, in.touched ? 0 : 3);
}

// int32_t VPADRead(VPADChan, VPADStatus* buffers, uint32_t count, VPADReadError* error):
// the number of samples written, newest first. One: the state now.
void VPADRead(rt::Cpu& c) {
    const uint32_t chan = c.r[3], out = c.r[4], count = c.r[5], error = c.r[6];
    if (chan != 0) {
        if (error) rt::poke32(error, static_cast<uint32_t>(kInvalidController));
        c.r[3] = 0;
        return;
    }
    if (count == 0) {
        if (error) rt::poke32(error, kReadSuccess);
        c.r[3] = 0;
        return;
    }
    if (!rt::mapped(out, kStatusSize)) rt::fatal(&c, "VPADRead into %08X, which isn't memory", out);
    // With the Pro Controller in use, the GamePad is attached and still: no
    // buttons, no touch, held upright (the player's controls are the Pro's).
    const GamePadInput in = controller() == Controller::pro ? GamePadInput{} : gamepad();
    uint32_t previous;
    {
        const std::lock_guard lock(g_mutex);
        previous = g_previous;
        g_previous = in.hold;
    }
    static const bool log = std::getenv("QILIN_INPUT_LOG") != nullptr;
    static uint32_t reads = 0;
    ++reads;
    if (log && in.hold != previous) {
        std::fprintf(stderr, "windwakerhd: VPADRead: buttons %08X (were %08X), %u reads since, count %u, from %08X\n", in.hold, previous,
                     reads, count, c.lr);
        reads = 0;
    }
    std::memset(rt::guest_ptr(out), 0, kStatusSize);
    rt::poke32(out + field::hold, in.hold);
    rt::poke32(out + field::trigger, in.hold & ~previous);
    rt::poke32(out + field::release, previous & ~in.hold);
    put_float(out + field::left, in.lx);
    put_float(out + field::left + 4, in.ly);
    put_float(out + field::right, in.rx);
    put_float(out + field::right + 4, in.ry);
    const MotionSensors& m = in.motion;
    put_vec3(out + field::acc, m.acc[0], m.acc[1], m.acc[2]);
    put_float(out + field::acc_magnitude, std::sqrt(m.acc[0] * m.acc[0] + m.acc[1] * m.acc[1] + m.acc[2] * m.acc[2]));
    put_float(out + field::acc_variation, 0.0f);  // turned, never shaken
    put_float(out + field::acc_vertical, m.acc[0]);  // (unconfirmed: gravity's part across and up its screen)
    put_float(out + field::acc_vertical + 4, m.acc[1]);
    put_vec3(out + field::gyro, m.gyro[0], m.gyro[1], m.gyro[2]);
    put_vec3(out + field::angle, m.angle[0], m.angle[1], m.angle[2]);
    rt::poke8(out + field::error, 0);
    put_touch(out + field::tp_normal, in);
    put_touch(out + field::tp_filtered1, in);
    put_touch(out + field::tp_filtered2, in);
    for (uint32_t i = 0; i < 3; ++i) put_vec3(out + field::direction + 12 * i, m.dir[i][0], m.dir[i][1], m.dir[i][2]);
    put_vec3(out + field::mag, 0, 0, 0);
    rt::poke8(out + field::slide_volume, 0x80);
    rt::poke8(out + field::battery, 6);  // full, on the console's 0-6 scale
    rt::poke8(out + field::mic, 0);       // no microphone in use
    rt::poke8(out + field::slide_volume_ex, 0x80);
    if (error) rt::poke32(error, kReadSuccess);
    c.r[3] = 1;
}

void VPADInit(rt::Cpu&) {}
void VPADShutdown(rt::Cpu&) {}

// void VPADGetTPCalibrationParam(VPADChan, VPADTouchCalibrationParam*), and Set.
void VPADGetTPCalibrationParam(rt::Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const uint32_t out = c.r[4];
    rt::poke16(out, g_calibration.adjust_x);
    rt::poke16(out + 2, g_calibration.adjust_y);
    put_float(out + 4, g_calibration.scale_x);
    put_float(out + 8, g_calibration.scale_y);
}
void VPADSetTPCalibrationParam(rt::Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const uint32_t in = c.r[4];
    g_calibration.adjust_x = rt::peek16(in);
    g_calibration.adjust_y = rt::peek16(in + 2);
    g_calibration.scale_x = std::bit_cast<float>(rt::peek32(in + 4));
    g_calibration.scale_y = std::bit_cast<float>(rt::peek32(in + 8));
}

// void VPADGetTPCalibratedPoint(VPADChan, VPADTouchData* calibrated, const VPADTouchData* raw)
void VPADGetTPCalibratedPoint(rt::Cpu& c) {
    const uint32_t out = c.r[4], in = c.r[5];
    Calibration cal;
    {
        const std::lock_guard lock(g_mutex);
        cal = g_calibration;
    }
    const auto calibrate = [](uint16_t raw, uint16_t adjust, float scale) {
        const float v = (static_cast<float>(raw) - static_cast<float>(adjust)) * scale;
        return static_cast<uint16_t>(std::lround(std::max(0.0f, v)));
    };
    const uint16_t x = rt::peek16(in), y = rt::peek16(in + 2), touched = rt::peek16(in + 4), validity = rt::peek16(in + 6);
    rt::poke16(out, calibrate(x, cal.adjust_x, cal.scale_x));
    rt::poke16(out + 2, calibrate(y, cal.adjust_y, cal.scale_y));
    rt::poke16(out + 4, touched);
    rt::poke16(out + 6, validity);
}
void VPADGetTPCalibratedPointEx(rt::Cpu& c) {
    // (VPADChan, VPADTouchPadResolution, VPADTouchData* calibrated, const VPADTouchData* raw): to the resolution asked for.
    static constexpr float kWidth[] = {1920.0f, 1280.0f, 854.0f}, kHeight[] = {1080.0f, 720.0f, 480.0f};
    const uint32_t res = c.r[4], out = c.r[5], in = c.r[6];
    if (res > 2) rt::fatal(&c, "VPADGetTPCalibratedPointEx: resolution %u", res);
    const uint16_t x = rt::peek16(in), y = rt::peek16(in + 2);
    rt::poke16(out, static_cast<uint16_t>(std::lround(static_cast<float>(x) * kWidth[res] / 4096.0f)));
    rt::poke16(out + 2, static_cast<uint16_t>(std::lround(static_cast<float>(y) * kHeight[res] / 4096.0f)));
    rt::poke16(out + 4, rt::peek16(in + 4));
    rt::poke16(out + 6, rt::peek16(in + 6));
}

// int32_t VPADControlMotor(VPADChan, uint8_t* pattern, uint8_t length): on
// while the pattern runs. The pattern's bits (on and off at 120 Hz) aren't
// followed yet: the rumble is on for its length.
void VPADControlMotor(rt::Cpu& c) {
    set_rumble(c.r[5] != 0);
    c.r[3] = 0;
}
void VPADStopMotor(rt::Cpu&) { set_rumble(false); }

// int32_t VPADSetLcdMode(VPADChan, VPADLcdMode), VPADGetLcdMode(VPADChan, VPADLcdMode*)
void VPADSetLcdMode(rt::Cpu& c) {
    const std::lock_guard lock(g_mutex);
    g_lcd_mode = c.r[4];
    c.r[3] = 0;
}
void VPADGetLcdMode(rt::Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (c.r[4]) rt::poke32(c.r[4], g_lcd_mode);
    c.r[3] = 0;
}

// There is no power button and no TV menu button to switch off: these change nothing.
void VPADDisablePowerButton(rt::Cpu&) {}
void VPADEnablePowerButton(rt::Cpu&) {}
void VPADSetTVMenuInvalid(rt::Cpu&) {}
void VPADGetTVMenuStatus(rt::Cpu& c) { c.r[3] = 0; }  // never opened

const rt::NativeEntry kVpad[] = {
    {"vpad", "VPADInit", VPADInit},
    {"vpad", "VPADShutdown", VPADShutdown},
    {"vpad", "VPADRead", VPADRead},
    {"vpad", "VPADGetTPCalibrationParam", VPADGetTPCalibrationParam},
    {"vpad", "VPADSetTPCalibrationParam", VPADSetTPCalibrationParam},
    {"vpad", "VPADGetTPCalibratedPoint", VPADGetTPCalibratedPoint},
    {"vpad", "VPADGetTPCalibratedPointEx", VPADGetTPCalibratedPointEx},
    {"vpad", "VPADControlMotor", VPADControlMotor},
    {"vpad", "VPADStopMotor", VPADStopMotor},
    {"vpad", "VPADSetLcdMode", VPADSetLcdMode},
    {"vpad", "VPADGetLcdMode", VPADGetLcdMode},
    {"vpad", "VPADDisablePowerButton", VPADDisablePowerButton},
    {"vpad", "VPADEnablePowerButton", VPADEnablePowerButton},
    {"vpad", "VPADSetTVMenuInvalid", VPADSetTVMenuInvalid},
    {"vpad", "VPADGetTVMenuStatus", VPADGetTVMenuStatus},
};

}  // namespace

void provide_vpad() { rt::provide(kVpad); }

}  // namespace windwaker
