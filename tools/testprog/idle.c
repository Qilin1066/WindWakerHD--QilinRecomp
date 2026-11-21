/* A program that runs until it's closed, a frame every 1/30 s, saying each
 * second how many frames it has run: for trying the window and the settings
 * menu (while the menu is open the game is paused, so the count stops). */
#include "cafe.h"

const char qilin_test_name[] = "idle";

void qilin_test(void) {
    for (unsigned frames = 0;; ++frames) {
        OSSleepTicks(OS_TIMER_HZ / 30);
        if (frames % 30 == 0) OSReport("idle: %u frames\n", frames);
    }
}
