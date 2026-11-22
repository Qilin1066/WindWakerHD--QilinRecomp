/* Threads and synchronisation, as a Wii U program uses them. Each check is a
 * rule of Cafe OS's that a program can see (docs/runtime.md). */
#include "cafe.h"

const char qilin_test_name[] = "threads";

#define STACK 0x4000
static uint8_t stacks[8][STACK] __attribute__((aligned(16)));
static OSThread threads[8];
static void *top(int i) { return stacks[i] + STACK; }

/* An atomic increment, as the 750 does one: lwarx/stwcx. in a loop. Written
 * out because Clang's own atomics use encodings the 750 doesn't have (lwsync,
 * and branch hints in bits that are reserved on it). */
static void atomic_inc(volatile uint32_t *p) {
    uint32_t t;
    __asm__ volatile("sync\n1: lwarx %0,0,%1\n addi %0,%0,1\n stwcx. %0,0,%1\n bne 1b\n isync"
                     : "=&r"(t)
                     : "r"(p)
                     : "cr0", "memory");
}

/* ------------------------------------------------ starting, joining, results */

static int returns_argc(int argc, const char **argv) { return argc * 10 + (argv ? 1 : 0); }

static void nested_exit(int v) { OSExitThread(v); }
static int exits_early(int argc, const char **argv) {
    (void)argc, (void)argv;
    nested_exit(77);
    return 1;
}

static void test_start_and_join(void) {
    int result = 0;
    CHECK(OSCreateThread(&threads[0], returns_argc, 4, (char *)"x", top(0), STACK, 16, OS_THREAD_ATTRIB_AFFINITY_ANY));
    CHECK(!OSIsThreadTerminated(&threads[0]));
    CHECK_EQ(OSResumeThread(&threads[0]), 1);
    CHECK(OSJoinThread(&threads[0], &result));
    CHECK_EQ(result, 41);
    CHECK(OSCreateThread(&threads[1], exits_early, 0, 0, top(1), STACK, 16, OS_THREAD_ATTRIB_AFFINITY_ANY));
    OSResumeThread(&threads[1]);
    CHECK(OSJoinThread(&threads[1], &result));
    CHECK_EQ(result, 77);
    CHECK(OSIsThreadTerminated(&threads[1]));
    /* A priority outside 0-31 is refused. */
    CHECK(!OSCreateThread(&threads[2], returns_argc, 0, 0, top(2), STACK, 32, 0));
}

/* ------------------------------------------------ priorities on one core */

static volatile int order[4];
static volatile int order_n;
static int records(int argc, const char **argv) {
    (void)argv;
    order[order_n++] = argc;
    return 0;
}

/* Main runs on core 1 at priority 16. Resuming a better thread on core 1 runs
 * it before OSResumeThread returns; a worse one waits until main waits. */
static void test_priorities(void) {
    order_n = 0;
    OSCreateThread(&threads[0], records, 1, 0, top(0), STACK, 10, OS_THREAD_ATTRIB_AFFINITY_CPU1);
    OSCreateThread(&threads[1], records, 2, 0, top(1), STACK, 20, OS_THREAD_ATTRIB_AFFINITY_CPU1);
    OSResumeThread(&threads[1]);
    CHECK_EQ(order_n, 0);
    OSResumeThread(&threads[0]);
    CHECK_EQ(order_n, 1);
    CHECK_EQ(order[0], 1);
    OSJoinThread(&threads[1], 0);
    CHECK_EQ(order_n, 2);
    CHECK_EQ(order[1], 2);
    OSJoinThread(&threads[0], 0);
    CHECK_EQ(OSGetCoreId(), 1);
    CHECK(OSIsMainCore());
    CHECK_EQ(OSGetThreadPriority(OSGetCurrentThread()), 16);
}

/* Two threads of equal priority on one core take turns only when one yields. */
static volatile int turns[16];
static volatile int turn_n;
static int takes_turns(int argc, const char **argv) {
    (void)argv;
    for (int i = 0; i < 4; ++i) {
        turns[turn_n++] = argc;
        OSYieldThread();
    }
    return 0;
}
static void test_yield(void) {
    turn_n = 0;
    OSCreateThread(&threads[0], takes_turns, 1, 0, top(0), STACK, 20, OS_THREAD_ATTRIB_AFFINITY_CPU0);
    OSCreateThread(&threads[1], takes_turns, 2, 0, top(1), STACK, 20, OS_THREAD_ATTRIB_AFFINITY_CPU0);
    OSResumeThread(&threads[0]);
    OSResumeThread(&threads[1]);
    OSJoinThread(&threads[0], 0);
    OSJoinThread(&threads[1], 0);
    CHECK_EQ(turn_n, 8);
    int alternates = 1;
    for (int i = 1; i < 8; ++i)
        if (turns[i] == turns[i - 1]) alternates = 0;
    CHECK(alternates);
}

/* ------------------------------------------------ mutexes across cores */

static OSMutex mutex;
static volatile int shared;
static int increments(int argc, const char **argv) {
    (void)argv;
    for (int i = 0; i < argc; ++i) {
        OSLockMutex(&mutex);
        OSLockMutex(&mutex); /* recursive */
        int v = shared;
        if ((i & 63) == 0) OSYieldThread();
        shared = v + 1;
        OSUnlockMutex(&mutex);
        OSUnlockMutex(&mutex);
    }
    return 0;
}
static void test_mutex(void) {
    shared = 0;
    OSInitMutexEx(&mutex, "test mutex");
    for (int i = 0; i < 3; ++i) {
        OSCreateThread(&threads[i], increments, 3000, 0, top(i), STACK, 16, (uint8_t)(1 << i));
        OSResumeThread(&threads[i]);
    }
    for (int i = 0; i < 3; ++i) OSJoinThread(&threads[i], 0);
    CHECK_EQ(shared, 9000);
    CHECK(OSTryLockMutex(&mutex));
    OSUnlockMutex(&mutex);
}

/* ------------------------------------------------ lwarx/stwcx. across cores */

static volatile uint32_t counter;
static int atomically(int argc, const char **argv) {
    (void)argv;
    for (int i = 0; i < argc; ++i) atomic_inc(&counter);
    return 0;
}
static void test_atomics(void) {
    counter = 0;
    for (int i = 0; i < 3; ++i) {
        OSCreateThread(&threads[i], atomically, 20000, 0, top(i), STACK, 16, (uint8_t)(1 << i));
        OSResumeThread(&threads[i]);
    }
    for (int i = 0; i < 3; ++i) OSJoinThread(&threads[i], 0);
    CHECK_EQ(counter, 60000);
}

/* ------------------------------------------------ condition variables */

static OSCondition cond;
static volatile int ready_count, go;
static int waits_for_go(int argc, const char **argv) {
    (void)argc, (void)argv;
    OSLockMutex(&mutex);
    ++ready_count;
    while (!go) OSWaitCond(&cond, &mutex);
    OSUnlockMutex(&mutex);
    return 5;
}
static void test_cond(void) {
    ready_count = go = 0;
    OSInitMutex(&mutex);
    OSInitCond(&cond);
    for (int i = 0; i < 3; ++i) {
        OSCreateThread(&threads[i], waits_for_go, 0, 0, top(i), STACK, 15, OS_THREAD_ATTRIB_AFFINITY_ANY);
        OSResumeThread(&threads[i]);
    }
    for (;;) {
        OSLockMutex(&mutex);
        int n = ready_count;
        OSUnlockMutex(&mutex);
        if (n == 3) break;
        OSSleepTicks(OS_TIMER_HZ / 1000);
    }
    OSLockMutex(&mutex);
    OSLockMutex(&mutex);
    go = 1;
    OSSignalCond(&cond); /* wakes every waiter */
    OSUnlockMutex(&mutex);
    OSUnlockMutex(&mutex);
    int sum = 0;
    for (int i = 0; i < 3; ++i) {
        int r = 0;
        OSJoinThread(&threads[i], &r);
        sum += r;
    }
    CHECK_EQ(sum, 15);
}

/* ------------------------------------------------ events */

static OSEvent event;
static volatile uint32_t woke;
static int waits_event(int argc, const char **argv) {
    (void)argc, (void)argv;
    OSWaitEvent(&event);
    atomic_inc(&woke);
    return 0;
}
static void test_events(void) {
    /* Automatic: one signal, one waiter woken; signalled with no waiter, it stays set for the next. */
    woke = 0;
    OSInitEvent(&event, 0, OS_EVENT_MODE_AUTO);
    for (int i = 0; i < 2; ++i) {
        OSCreateThread(&threads[i], waits_event, 0, 0, top(i), STACK, 10, OS_THREAD_ATTRIB_AFFINITY_CPU1);
        OSResumeThread(&threads[i]); /* priority 10 on main's core: each runs, and waits, at once */
    }
    CHECK_EQ(woke, 0);
    OSSignalEvent(&event);
    CHECK_EQ(woke, 1);
    OSSignalEvent(&event);
    CHECK_EQ(woke, 2);
    OSJoinThread(&threads[0], 0);
    OSJoinThread(&threads[1], 0);
    OSSignalEvent(&event);
    CHECK(OSWaitEventWithTimeout(&event, 1000000)); /* set: no wait */
    CHECK(!OSWaitEventWithTimeout(&event, 2000000)); /* reset by the wait before: times out */

    /* Manual: a signal wakes every waiter and stays set until reset. */
    woke = 0;
    OSInitEvent(&event, 0, OS_EVENT_MODE_MANUAL);
    for (int i = 0; i < 3; ++i) {
        OSCreateThread(&threads[i], waits_event, 0, 0, top(i), STACK, 10, OS_THREAD_ATTRIB_AFFINITY_CPU1);
        OSResumeThread(&threads[i]);
    }
    OSSignalEvent(&event);
    CHECK_EQ(woke, 3);
    for (int i = 0; i < 3; ++i) OSJoinThread(&threads[i], 0);
    OSWaitEvent(&event); /* still set */
    OSResetEvent(&event);
    CHECK(!OSWaitEventWithTimeout(&event, 1000000));
}

/* ------------------------------------------------ semaphores and message queues */

static OSSemaphore semaphore;
static OSMessageQueue queue;
static OSMessage messages[4];
static int produces(int argc, const char **argv) {
    (void)argv;
    for (int i = 0; i < argc; ++i) {
        OSMessage m = {0, {(uint32_t)i, (uint32_t)i * 2, 0}};
        OSSendMessage(&queue, &m, OS_MESSAGE_FLAGS_BLOCKING);
    }
    return 0;
}
static void test_semaphores_and_queues(void) {
    OSInitSemaphore(&semaphore, 2);
    CHECK_EQ(OSWaitSemaphore(&semaphore), 2);
    CHECK_EQ(OSTryWaitSemaphore(&semaphore), 1);
    CHECK_EQ(OSTryWaitSemaphore(&semaphore), 0); /* none left: no change */
    CHECK_EQ(OSSignalSemaphore(&semaphore), 0);
    CHECK_EQ(OSGetSemaphoreCount(&semaphore), 1);

    OSInitMessageQueue(&queue, messages, 4);
    OSMessage m = {0, {9, 0, 0}};
    CHECK(!OSReceiveMessage(&queue, &m, 0)); /* empty, not blocking */
    OSCreateThread(&threads[0], produces, 100, 0, top(0), STACK, 16, OS_THREAD_ATTRIB_AFFINITY_CPU2);
    OSResumeThread(&threads[0]);
    int in_order = 1;
    for (int i = 0; i < 100; ++i) {
        OSReceiveMessage(&queue, &m, OS_MESSAGE_FLAGS_BLOCKING);
        if (m.args[0] != (uint32_t)i || m.args[1] != (uint32_t)i * 2) in_order = 0;
    }
    CHECK(in_order);
    OSJoinThread(&threads[0], 0);
    /* Jamming puts a message first; a full queue refuses without blocking. */
    for (uint32_t i = 0; i < 3; ++i) {
        OSMessage x = {0, {i, 0, 0}};
        CHECK(OSSendMessage(&queue, &x, 0));
    }
    OSMessage j = {0, {99, 0, 0}};
    CHECK(OSJamMessage(&queue, &j, 0));
    CHECK(!OSSendMessage(&queue, &j, 0));
    CHECK(OSPeekMessage(&queue, &m));
    CHECK_EQ(m.args[0], 99);
    for (uint32_t want = 99, i = 0; i < 4; want = i++) {
        OSReceiveMessage(&queue, &m, 0);
        CHECK_EQ(m.args[0], want);
    }
}

/* ------------------------------------------------ fast mutexes, spin locks, interrupts */

static OSFastMutex fast;
static OSFastCondition fast_cond;
static OSSpinLock spin;
static volatile int fast_shared, spin_shared;
static int fast_and_spin(int argc, const char **argv) {
    (void)argv;
    for (int i = 0; i < argc; ++i) {
        OSFastMutex_Lock(&fast);
        int v = fast_shared;
        if ((i & 31) == 0) OSYieldThread();
        fast_shared = v + 1;
        OSFastMutex_Unlock(&fast);
        OSUninterruptibleSpinLock_Acquire(&spin);
        spin_shared = spin_shared + 1;
        OSUninterruptibleSpinLock_Release(&spin);
    }
    return 0;
}
static void test_fast_and_spin(void) {
    OSFastMutex_Init(&fast, "fast");
    OSFastCond_Init(&fast_cond, "fast cond");
    OSInitSpinLock(&spin);
    fast_shared = spin_shared = 0;
    for (int i = 0; i < 3; ++i) {
        OSCreateThread(&threads[i], fast_and_spin, 2000, 0, top(i), STACK, 16, (uint8_t)(1 << i));
        OSResumeThread(&threads[i]);
    }
    for (int i = 0; i < 3; ++i) OSJoinThread(&threads[i], 0);
    CHECK_EQ(fast_shared, 6000);
    CHECK_EQ(spin_shared, 6000);
    CHECK(OSFastMutex_TryLock(&fast));
    OSFastMutex_Unlock(&fast);

    /* With interrupts off, a better thread made ready on this core waits. */
    order_n = 0;
    OSCreateThread(&threads[0], records, 1, 0, top(0), STACK, 10, OS_THREAD_ATTRIB_AFFINITY_CPU1);
    BOOL was = OSDisableInterrupts();
    CHECK(was);
    OSResumeThread(&threads[0]);
    CHECK_EQ(order_n, 0);
    OSRestoreInterrupts(was);
    CHECK_EQ(order_n, 1);
    OSJoinThread(&threads[0], 0);
}

/* ------------------------------------------------ thread data and callbacks */

static volatile int deallocated, cleaned;
static void deallocator(OSThread *t, void *stack) {
    if (t == &threads[3] && stack == stacks[3]) ++deallocated;
}
static void cleanup(OSThread *t, void *stack) {
    if (t == &threads[3] && stack == stacks[3]) ++cleaned;
}
static int uses_specific(int argc, const char **argv) {
    (void)argc, (void)argv;
    OSSetThreadSpecific(3, (void *)0x1234);
    return OSGetThreadSpecific(3) == (void *)0x1234 && OSGetThreadSpecific(4) == 0 ? 1 : 0;
}
static void test_thread_data(void) {
    OSSetThreadSpecific(3, (void *)0x5678);
    deallocated = cleaned = 0;
    OSCreateThread(&threads[3], uses_specific, 0, 0, top(3), STACK, 16, OS_THREAD_ATTRIB_AFFINITY_ANY);
    OSSetThreadName(&threads[3], "worker");
    CHECK(memcmp(OSGetThreadName(&threads[3]), "worker", 7) == 0);
    OSSetThreadDeallocator(&threads[3], deallocator);
    OSSetThreadCleanupCallback(&threads[3], cleanup);
    OSResumeThread(&threads[3]);
    int r = 0;
    OSJoinThread(&threads[3], &r);
    CHECK_EQ(r, 1);
    CHECK(OSGetThreadSpecific(3) == (void *)0x5678);
    CHECK_EQ(cleaned, 1);
    CHECK_EQ(deallocated, 1);
    CHECK_EQ(OSGetCoreCount(), 3);
}

/* ------------------------------------------------ alarms and sleeping */

static OSAlarm alarm, periodic;
static volatile int alarm_fired, periodic_fired;
static void on_alarm(OSAlarm *a, void *context) {
    (void)context;
    if (a == &alarm && OSGetAlarmUserData(a) == (void *)0xABCD) ++alarm_fired;
}
static void on_periodic(OSAlarm *a, void *context) {
    (void)a, (void)context;
    ++periodic_fired;
}
static void test_alarms(void) {
    OSCreateAlarm(&alarm);
    OSSetAlarmUserData(&alarm, (void *)0xABCD);
    OSTime start = OSGetTime();
    OSSetAlarm(&alarm, OS_TIMER_HZ / 100, on_alarm); /* 10 ms */
    CHECK(OSWaitAlarm(&alarm));
    CHECK_EQ(alarm_fired, 1);
    CHECK(OSGetTime() - start >= OS_TIMER_HZ / 100);

    OSCreateAlarm(&periodic);
    OSSetPeriodicAlarm(&periodic, OS_TIMER_HZ / 1000, OS_TIMER_HZ / 500, on_periodic); /* every 2 ms */
    /* Five firings, however long a loaded host takes (up to 2 s): it's the
       repeating that's checked here, not the host's timer resolution. */
    for (int waited = 0; periodic_fired < 5 && waited < 200; ++waited) OSSleepTicks(OS_TIMER_HZ / 100);
    CHECK(OSCancelAlarm(&periodic));
    int n = periodic_fired;
    CHECK(n >= 5);
    OSSleepTicks(OS_TIMER_HZ / 100);
    CHECK_EQ(periodic_fired, n);

    OSSetAlarm(&alarm, OS_TIMER_HZ, on_alarm); /* a second; cancelled first */
    CHECK(OSCancelAlarm(&alarm));
    CHECK(!OSWaitAlarm(&alarm));
    CHECK(!OSCancelAlarm(&alarm));
}

void qilin_test(void) {
    test_start_and_join();
    test_priorities();
    test_yield();
    test_mutex();
    test_atomics();
    test_cond();
    test_events();
    test_semaphores_and_queues();
    test_fast_and_spin();
    test_thread_data();
    test_alarms();
}
