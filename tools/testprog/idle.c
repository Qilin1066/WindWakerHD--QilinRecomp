/* A program that runs until it's closed, a frame every 1/30 s, saying each
 * second how many frames it has run and whenever the GamePad's buttons or
 * left stick change: for trying the window, the controls and the settings
 * menu by hand (while the menu is open the game is paused: the count stops). */
#include "cafe.h"

const char qilin_test_name[] = "idle";

typedef struct {
    uint32_t hold, trigger, release;
    float lx, ly, rx, ry;
    uint8_t rest[0xAC - 28];
} VPADStatus;
int32_t VPADRead(int chan, VPADStatus *buffers, uint32_t count, int32_t *error);

void qilin_test(void) {
    uint32_t held = 0;
    int lx = 0, ly = 0;
    for (unsigned frames = 0;; ++frames) {
        OSSleepTicks(OS_TIMER_HZ / 30);
        if (frames % 30 == 0) OSReport("idle: %u frames\n", frames);
        VPADStatus s;
        int32_t error;
        if (VPADRead(0, &s, 1, &error) == 1) {
            const int x = (int)(s.lx * 100), y = (int)(s.ly * 100);
            if (s.hold != held || x != lx || y != ly) OSReport("idle: buttons %05x, left stick %d %d\n", s.hold, x, y);
            held = s.hold, lx = x, ly = y;
        }
    }
}
