#include "input.hpp"

#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <utility>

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

std::atomic<Controller> g_controller{Controller::pro};
void set_controller(Controller c) { g_controller.store(c, std::memory_order_relaxed); }
Controller controller() { return g_controller.load(std::memory_order_relaxed); }

uint32_t pro_buttons(const GamePadInput& in) {
    static constexpr std::pair<uint32_t, uint32_t> kMap[] = {
        {vpad::kA, pro::kA},         {vpad::kB, pro::kB},         {vpad::kX, pro::kX},       {vpad::kY, pro::kY},
        {vpad::kL, pro::kL},         {vpad::kR, pro::kR},         {vpad::kZL, pro::kZL},     {vpad::kZR, pro::kZR},
        {vpad::kPlus, pro::kPlus},   {vpad::kMinus, pro::kMinus}, {vpad::kHome, pro::kHome}, {vpad::kUp, pro::kUp},
        {vpad::kDown, pro::kDown},   {vpad::kLeft, pro::kLeft},   {vpad::kRight, pro::kRight}, {vpad::kStickL, pro::kStickL},
        {vpad::kStickR, pro::kStickR}};
    uint32_t b = 0;
    for (const auto& [from, to] : kMap)
        if (in.hold & from) b |= to;
    constexpr float kHalf = 0.5f;
    if (in.lx < -kHalf) b |= pro::kLStickLeft;
    if (in.lx > kHalf) b |= pro::kLStickRight;
    if (in.ly < -kHalf) b |= pro::kLStickDown;
    if (in.ly > kHalf) b |= pro::kLStickUp;
    if (in.rx < -kHalf) b |= pro::kRStickLeft;
    if (in.rx > kHalf) b |= pro::kRStickRight;
    if (in.ry < -kHalf) b |= pro::kRStickDown;
    if (in.ry > kHalf) b |= pro::kRStickUp;
    return b;
}

bool rumble_on() { return g_rumble.load(std::memory_order_relaxed); }
void set_rumble(bool on) { g_rumble.store(on, std::memory_order_relaxed); }

void turn(MotionSensors& m, float rx, float ry, float rz, float dt) {
    constexpr float kTau = 6.28318530718f;
    const float rates[3] = {rx, ry, rz};
    for (int i = 0; i < 3; ++i) {
        m.gyro[i] = rates[i] / kTau;
        m.angle[i] += m.gyro[i] * dt;
    }
    // The turn this step, about the axis (rx, ry, rz) in its own frame
    // (Rodrigues' formula); each of its axes becomes a mix of the old ones.
    const float theta = std::sqrt(rx * rx + ry * ry + rz * rz) * dt;
    if (theta > 0) {
        const float k[3] = {rx * dt / theta, ry * dt / theta, rz * dt / theta};
        const float c = std::cos(theta), s = std::sin(theta), t = 1 - c;
        const float rot[3][3] = {
            {t * k[0] * k[0] + c, t * k[0] * k[1] - s * k[2], t * k[0] * k[2] + s * k[1]},
            {t * k[0] * k[1] + s * k[2], t * k[1] * k[1] + c, t * k[1] * k[2] - s * k[0]},
            {t * k[0] * k[2] - s * k[1], t * k[1] * k[2] + s * k[0], t * k[2] * k[2] + c},
        };
        float next[3][3] = {};
        for (int i = 0; i < 3; ++i)      // the new axis i
            for (int j = 0; j < 3; ++j)  // from the old axis j
                for (int w = 0; w < 3; ++w) next[i][w] += rot[j][i] * m.dir[j][w];
        // Kept a true rotation however many small steps are added up: x
        // normalised, y made square to it, z their cross product.
        auto normalise = [](float* v) {
            const float n = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            for (int w = 0; w < 3; ++w) v[w] /= n;
        };
        normalise(next[0]);
        const float d = next[1][0] * next[0][0] + next[1][1] * next[0][1] + next[1][2] * next[0][2];
        for (int w = 0; w < 3; ++w) next[1][w] -= d * next[0][w];
        normalise(next[1]);
        next[2][0] = next[0][1] * next[1][2] - next[0][2] * next[1][1];
        next[2][1] = next[0][2] * next[1][0] - next[0][0] * next[1][2];
        next[2][2] = next[0][0] * next[1][1] - next[0][1] * next[1][0];
        std::memcpy(m.dir, next, sizeof next);
    }
    // Held, not moved: the accelerometer reads gravity (the world's -y) along its axes.
    for (int i = 0; i < 3; ++i) m.acc[i] = -m.dir[i][1];
}

void recentre(MotionSensors& m) { m = MotionSensors{}; }

}  // namespace windwaker
