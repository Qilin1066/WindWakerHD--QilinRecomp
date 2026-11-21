#include "input.hpp"

#include <atomic>
#include <cmath>
#include <mutex>

#include "qilin/host/pad.hpp"

namespace windwaker {

namespace {

std::mutex g_mutex;
GamePadInput g_state;
std::atomic<bool> g_rumble{false};

constexpr uint32_t kBits[kButtonCount] = {
    vpad::kA,  vpad::kB,     vpad::kX,     vpad::kY,  vpad::kL,    vpad::kR,     vpad::kZL,     vpad::kZR,
    vpad::kPlus, vpad::kMinus, vpad::kUp, vpad::kDown, vpad::kLeft, vpad::kRight, vpad::kStickL, vpad::kStickR};

void clamp_to_circle(float& x, float& y) {
    const float r = std::sqrt(x * x + y * y);
    if (r > 1.0f) x /= r, y /= r;
}

}  // namespace

uint32_t vpad_bit(Control c) { return c < kButtonCount ? kBits[c] : 0; }

GamePadInput compose(const Settings& s, uint32_t pad, const std::function<bool(const std::string&)>& key_down, float lx,
                     float ly, float rx, float ry) {
    const auto pressed = [&](Control c) {
        for (const Binding& b : s.controls[c]) {
            switch (b.kind) {
                case Binding::kPad:
                    if (pad & b.pad) return true;
                    break;
                case Binding::kMouse:
                    if (pad & qilin::host::kPadClick) return true;
                    break;
                case Binding::kKey:
                    if (key_down(b.key)) return true;
                    break;
            }
        }
        return false;
    };
    GamePadInput in;
    for (unsigned c = 0; c < kButtonCount; ++c)
        if (pressed(Control(c))) in.hold |= kBits[c];
    in.lx = lx, in.ly = ly, in.rx = rx, in.ry = ry;
    if (pressed(kCtlLeftUp)) in.ly = 1;
    if (pressed(kCtlLeftDown)) in.ly = -1;
    if (pressed(kCtlLeftLeft)) in.lx = -1;
    if (pressed(kCtlLeftRight)) in.lx = 1;
    if (pressed(kCtlRightUp)) in.ry = 1;
    if (pressed(kCtlRightDown)) in.ry = -1;
    if (pressed(kCtlRightLeft)) in.rx = -1;
    if (pressed(kCtlRightRight)) in.rx = 1;
    clamp_to_circle(in.lx, in.ly);
    clamp_to_circle(in.rx, in.ry);
    return in;
}

void set_gamepad(const GamePadInput& in) {
    const std::lock_guard lock(g_mutex);
    g_state = in;
}

GamePadInput gamepad() {
    const std::lock_guard lock(g_mutex);
    return g_state;
}

bool rumble_on() { return g_rumble.load(std::memory_order_relaxed); }
void set_rumble(bool on) { g_rumble.store(on, std::memory_order_relaxed); }

}  // namespace windwaker
