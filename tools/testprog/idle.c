/* A program that runs until it's closed, a frame every 1/30 s, saying each
 * second how many frames it has run and whenever the GamePad's buttons, its
 * left stick, a touch on its screen or how far it has been turned change: for trying the window, the controls and the settings
 * menu by hand (while the menu is open the game is paused: the count stops). */
#include "cafe.h"

const char qilin_test_name[] = "idle";

typedef struct {
    uint32_t hold, trigger, release;
    float lx, ly, rx, ry;
    uint8_t acc[0x38 - 28];
    float gyro[3], angle[3];
    uint8_t error[0x52 - 0x50];
    uint16_t touch_x, touch_y, touched, validity;  /* tpNormal, raw */
    uint8_t rest[0xAC - 0x5A];
} VPADStatus;
void VPADGetTPCalibratedPoint(int chan, uint16_t *out, const uint16_t *raw);
int32_t VPADRead(int chan, VPADStatus *buffers, uint32_t count, int32_t *error);

void qilin_test(void) {
    uint32_t held = 0;
    int lx = 0, ly = 0, touched = 0;
    uint16_t last_at[2] = {0, 0};
    int turned[3] = {0, 0, 0};
    for (unsigned frames = 0;; ++frames) {
        OSSleepTicks(OS_TIMER_HZ / 30);
        if (frames % 30 == 0) OSReport("idle: %u frames\n", frames);
        VPADStatus s;
        int32_t error;
        if (VPADRead(0, &s, 1, &error) == 1) {
            const int x = (int)(s.lx * 100), y = (int)(s.ly * 100);
            if (s.hold != held || x != lx || y != ly) OSReport("idle: buttons %05x, left stick %d %d\n", s.hold, x, y);
            held = s.hold, lx = x, ly = y;
            uint16_t at[4];
            VPADGetTPCalibratedPoint(0, at, &s.touch_x);
            if (s.touched && (!touched || at[0] != last_at[0] || at[1] != last_at[1]))
                OSReport("idle: touch at %u %u of 854 x 480\n", at[0], at[1]);
            else if (!s.touched && touched)
                OSReport("idle: touch released\n");
            last_at[0] = at[0], last_at[1] = at[1];
            /* In hundredths of a revolution (3.6 degrees). */
            const int t[3] = {(int)(s.angle[0] * 100), (int)(s.angle[1] * 100), (int)(s.angle[2] * 100)};
            if (t[0] != turned[0] || t[1] != turned[1] || t[2] != turned[2])
                OSReport("idle: turned %d %d %d hundredths of a revolution\n", t[0], t[1], t[2]);
            turned[0] = t[0], turned[1] = t[1], turned[2] = t[2];
            touched = s.touched;
        }
    }
}
