/* A program that waits for something nothing will do: on the console it would
 * hang; the runtime must say so, naming what each thread waits for. */
#include "cafe.h"

const char qilin_test_name[] = "hang";

static OSEvent never;
static OSMutex held;
static OSThread worker;
static uint8_t stack[0x4000] __attribute__((aligned(16)));

static int takes_and_keeps(int argc, const char **argv) {
    (void)argc, (void)argv;
    OSLockMutex(&held);
    OSWaitEvent(&never);
    return 0;
}

void qilin_test(void) {
    OSInitEvent(&never, 0, OS_EVENT_MODE_MANUAL);
    OSInitMutex(&held);
    OSCreateThread(&worker, takes_and_keeps, 0, 0, stack + sizeof stack, sizeof stack, 10, OS_THREAD_ATTRIB_AFFINITY_CPU1);
    OSResumeThread(&worker); /* runs first (priority 10): takes the mutex, waits */
    OSLockMutex(&held);      /* waits for the worker: now every thread waits */
    CHECK(0);
}
