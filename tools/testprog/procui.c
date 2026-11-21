/* ProcUI as a game's main loop uses it: in the foreground until closed, then
 * told it is exiting, with its exit callback run once. Run with
 * QILIN_EXIT_AFTER_MS, as if the player closed the window. */
#include "cafe.h"

const char qilin_test_name[] = "procui";

void ProcUIInit(uint32_t (*save)(void));
uint32_t ProcUIProcessMessages(BOOL block);
BOOL ProcUIInForeground(void);
BOOL ProcUIIsRunning(void);
void ProcUIRegisterCallback(uint32_t type, uint32_t (*callback)(void *), void *param, uint32_t priority);
void ProcUIShutdown(void);
void OSSavesDone_ReadyToRelease(void);

static uint32_t save(void) {
    OSSavesDone_ReadyToRelease();
    return 0;
}

static int order[4], calls;
static uint32_t on_exit(void *param) {
    if (calls < 4) order[calls] = (int)(uint32_t)param;
    ++calls;
    return 0;
}

void qilin_test(void) {
    ProcUIInit(save);
    CHECK(ProcUIIsRunning());
    ProcUIRegisterCallback(2, on_exit, (void *)1, 10);
    ProcUIRegisterCallback(2, on_exit, (void *)2, 100); /* the higher priority first */
    int frames = 0;
    uint32_t status;
    while ((status = ProcUIProcessMessages(1)) == 0) {
        CHECK(ProcUIInForeground());
        OSSleepTicks(62156250 / 1000); /* 1 ms: the timer runs at 62,156,250 Hz */
        ++frames;
        if (frames > 100000) break;
    }
    CHECK_EQ(status, 3);
    CHECK(frames > 0);
    CHECK_EQ(calls, 2);
    CHECK_EQ(order[0], 2);
    CHECK_EQ(order[1], 1);
    CHECK_EQ(ProcUIProcessMessages(1), 3); /* still exiting, callbacks not run again */
    CHECK_EQ(calls, 2);
    CHECK(!ProcUIInForeground());
    ProcUIShutdown();
}
