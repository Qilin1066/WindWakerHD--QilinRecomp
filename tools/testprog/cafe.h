/* The Cafe OS functions the runtime's test programs call, declared from the
 * API's public documentation (function names, arguments, structure sizes).
 * The structures are opaque: a program allocates them, the system fills them. */
#ifndef QILIN_TESTPROG_CAFE_H
#define QILIN_TESTPROG_CAFE_H

typedef unsigned char uint8_t;
typedef unsigned short uint16_t;
typedef short int16_t;
typedef signed char int8_t;
typedef unsigned int uint32_t;
typedef int int32_t;
typedef unsigned long long uint64_t;
typedef long long int64_t;
typedef unsigned int size_t;
typedef int BOOL;
typedef int64_t OSTime;
typedef uint32_t OSTick;

#define OPAQUE(name, size) typedef struct name { uint8_t bytes[size]; } __attribute__((aligned(8))) name
OPAQUE(OSThread, 0x6A0);
OPAQUE(OSMutex, 0x2C);
OPAQUE(OSCondition, 0x1C);
OPAQUE(OSEvent, 0x24);
OPAQUE(OSSemaphore, 0x20);
OPAQUE(OSMessageQueue, 0x3C);
OPAQUE(OSFastMutex, 0x2C);
OPAQUE(OSFastCondition, 0x1C);
OPAQUE(OSSpinLock, 0x10);
OPAQUE(OSAlarm, 0x58);
typedef struct OSMessage { void *message; uint32_t args[3]; } OSMessage;
typedef void *MEMHeapHandle;

typedef int (*OSThreadEntryPointFn)(int argc, const char **argv);
typedef void (*OSThreadDeallocatorFn)(OSThread *thread, void *stack);
typedef void (*OSThreadCleanupCallbackFn)(OSThread *thread, void *stack);
typedef void (*OSAlarmCallback)(OSAlarm *alarm, void *context);

#define OS_THREAD_ATTRIB_AFFINITY_CPU0 1
#define OS_THREAD_ATTRIB_AFFINITY_CPU1 2
#define OS_THREAD_ATTRIB_AFFINITY_CPU2 4
#define OS_THREAD_ATTRIB_AFFINITY_ANY 7
#define OS_THREAD_ATTRIB_DETACHED 8
#define OS_MESSAGE_FLAGS_BLOCKING 1
#define OS_EVENT_MODE_MANUAL 0
#define OS_EVENT_MODE_AUTO 1
#define MEM_HEAP_FLAG_ZERO_ALLOCATED 1
#define MEM_FRM_HEAP_FREE_HEAD 1
#define MEM_FRM_HEAP_FREE_TAIL 2
#define MEM_FRM_HEAP_FREE_ALL 3
#define MEM_BASE_HEAP_MEM1 0
#define MEM_BASE_HEAP_MEM2 1
#define MEM_BASE_HEAP_FG 8
#define OS_MEM1 1
#define OS_MEM2 2
#define OS_TIMER_HZ (248625000 / 4)

void OSReport(const char *fmt, ...);
void OSFatal(const char *message);
OSTime OSGetTime(void);
OSTime OSGetSystemTime(void);
OSTick OSGetTick(void);
OSTick OSGetSystemTick(void);

BOOL OSCreateThread(OSThread *thread, OSThreadEntryPointFn entry, int argc, char *argv, void *stack, uint32_t stack_size,
                    int32_t priority, uint8_t attributes);
int32_t OSResumeThread(OSThread *thread);
int32_t OSSuspendThread(OSThread *thread);
BOOL OSJoinThread(OSThread *thread, int *result);
void OSDetachThread(OSThread *thread);
void OSExitThread(int result) __attribute__((noreturn));
OSThread *OSGetCurrentThread(void);
BOOL OSIsThreadTerminated(OSThread *thread);
BOOL OSSetThreadPriority(OSThread *thread, int32_t priority);
int32_t OSGetThreadPriority(OSThread *thread);
BOOL OSSetThreadAffinity(OSThread *thread, uint32_t affinity);
uint32_t OSGetThreadAffinity(OSThread *thread);
void OSSetThreadSpecific(uint32_t id, void *value);
void *OSGetThreadSpecific(uint32_t id);
void OSSetThreadName(OSThread *thread, const char *name);
const char *OSGetThreadName(OSThread *thread);
OSThreadDeallocatorFn OSSetThreadDeallocator(OSThread *thread, OSThreadDeallocatorFn deallocator);
OSThreadCleanupCallbackFn OSSetThreadCleanupCallback(OSThread *thread, OSThreadCleanupCallbackFn callback);
void OSYieldThread(void);
void OSSleepTicks(OSTime ticks);
uint32_t OSGetCoreId(void);
uint32_t OSGetCoreCount(void);
BOOL OSIsMainCore(void);
int32_t OSCheckActiveThreads(void);
BOOL OSDisableInterrupts(void);
BOOL OSRestoreInterrupts(BOOL enabled);

void OSInitMutex(OSMutex *mutex);
void OSInitMutexEx(OSMutex *mutex, const char *name);
void OSLockMutex(OSMutex *mutex);
BOOL OSTryLockMutex(OSMutex *mutex);
void OSUnlockMutex(OSMutex *mutex);
void OSInitCond(OSCondition *cond);
void OSWaitCond(OSCondition *cond, OSMutex *mutex);
void OSSignalCond(OSCondition *cond);
void OSInitEvent(OSEvent *event, BOOL value, int mode);
void OSSignalEvent(OSEvent *event);
void OSSignalEventAll(OSEvent *event);
void OSWaitEvent(OSEvent *event);
void OSResetEvent(OSEvent *event);
BOOL OSWaitEventWithTimeout(OSEvent *event, OSTime timeout_ns);
void OSInitSemaphore(OSSemaphore *semaphore, int32_t count);
int32_t OSWaitSemaphore(OSSemaphore *semaphore);
int32_t OSTryWaitSemaphore(OSSemaphore *semaphore);
int32_t OSSignalSemaphore(OSSemaphore *semaphore);
int32_t OSGetSemaphoreCount(OSSemaphore *semaphore);
void OSInitMessageQueue(OSMessageQueue *queue, OSMessage *messages, int32_t size);
BOOL OSSendMessage(OSMessageQueue *queue, OSMessage *message, uint32_t flags);
BOOL OSJamMessage(OSMessageQueue *queue, OSMessage *message, uint32_t flags);
BOOL OSReceiveMessage(OSMessageQueue *queue, OSMessage *message, uint32_t flags);
BOOL OSPeekMessage(OSMessageQueue *queue, OSMessage *message);
void OSFastMutex_Init(OSFastMutex *mutex, const char *name);
void OSFastMutex_Lock(OSFastMutex *mutex);
void OSFastMutex_Unlock(OSFastMutex *mutex);
BOOL OSFastMutex_TryLock(OSFastMutex *mutex);
void OSFastCond_Init(OSFastCondition *cond, const char *name);
void OSFastCond_Wait(OSFastCondition *cond, OSFastMutex *mutex);
void OSFastCond_Signal(OSFastCondition *cond);
void OSInitSpinLock(OSSpinLock *lock);
BOOL OSAcquireSpinLock(OSSpinLock *lock);
BOOL OSReleaseSpinLock(OSSpinLock *lock);
BOOL OSUninterruptibleSpinLock_Acquire(OSSpinLock *lock);
BOOL OSUninterruptibleSpinLock_Release(OSSpinLock *lock);

void OSCreateAlarm(OSAlarm *alarm);
BOOL OSSetAlarm(OSAlarm *alarm, OSTime delay, OSAlarmCallback callback);
BOOL OSSetPeriodicAlarm(OSAlarm *alarm, OSTime start, OSTime period, OSAlarmCallback callback);
BOOL OSCancelAlarm(OSAlarm *alarm);
void OSSetAlarmUserData(OSAlarm *alarm, void *data);
void *OSGetAlarmUserData(OSAlarm *alarm);
BOOL OSWaitAlarm(OSAlarm *alarm);

extern void *(*MEMAllocFromDefaultHeap)(uint32_t size);
extern void *(*MEMAllocFromDefaultHeapEx)(uint32_t size, int32_t align);
extern void (*MEMFreeToDefaultHeap)(void *ptr);
MEMHeapHandle MEMCreateExpHeapEx(void *start, uint32_t size, uint16_t flags);
void *MEMDestroyExpHeap(MEMHeapHandle heap);
void *MEMAllocFromExpHeapEx(MEMHeapHandle heap, uint32_t size, int32_t align);
void MEMFreeToExpHeap(MEMHeapHandle heap, void *ptr);
uint32_t MEMGetAllocatableSizeForExpHeapEx(MEMHeapHandle heap, int32_t align);
uint32_t MEMGetTotalFreeSizeForExpHeap(MEMHeapHandle heap);
uint32_t MEMGetSizeForMBlockExpHeap(void *ptr);
uint32_t MEMResizeForMBlockExpHeap(MEMHeapHandle heap, void *ptr, uint32_t size);
MEMHeapHandle MEMCreateFrmHeapEx(void *start, uint32_t size, uint16_t flags);
void *MEMDestroyFrmHeap(MEMHeapHandle heap);
void *MEMAllocFromFrmHeapEx(MEMHeapHandle heap, uint32_t size, int32_t align);
void MEMFreeToFrmHeap(MEMHeapHandle heap, int mode);
BOOL MEMRecordStateForFrmHeap(MEMHeapHandle heap, uint32_t tag);
BOOL MEMFreeByStateToFrmHeap(MEMHeapHandle heap, uint32_t tag);
uint32_t MEMGetAllocatableSizeForFrmHeapEx(MEMHeapHandle heap, int32_t align);
MEMHeapHandle MEMCreateUnitHeapEx(void *start, uint32_t size, uint32_t unit, int32_t align, uint16_t flags);
void *MEMAllocFromUnitHeap(MEMHeapHandle heap);
void MEMFreeToUnitHeap(MEMHeapHandle heap, void *ptr);
uint32_t MEMCountFreeBlockForUnitHeap(MEMHeapHandle heap);
MEMHeapHandle MEMGetBaseHeapHandle(int arena);
MEMHeapHandle MEMSetBaseHeapHandle(int arena, MEMHeapHandle heap);
MEMHeapHandle MEMFindContainHeap(void *ptr);
int OSGetMemBound(int type, uint32_t *start, uint32_t *size);
BOOL OSGetForegroundBucket(uint32_t *start, uint32_t *size);
void *OSAllocFromSystem(uint32_t size, int align);
void OSFreeToSystem(void *ptr);
void DCFlushRange(void *addr, uint32_t size);
void DCZeroRange(void *addr, uint32_t size);

/* A test's checks: each failure is reported and counted. */
extern int qilin_failures;
#define CHECK(cond)                                                                \
    do {                                                                           \
        if (!(cond)) {                                                             \
            OSReport("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
            ++qilin_failures;                                                      \
        }                                                                          \
    } while (0)
#define CHECK_EQ(a, b)                                                             \
    do {                                                                           \
        long long qa_ = (long long)(a), qb_ = (long long)(b);                      \
        if (qa_ != qb_) {                                                          \
            OSReport("FAIL %s:%d: %s is %lld, not %lld\n", __FILE__, __LINE__, #a, qa_, qb_); \
            ++qilin_failures;                                                      \
        }                                                                          \
    } while (0)

void *memcpy(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
void *memmove(void *d, const void *s, size_t n);
int memcmp(const void *a, const void *b, size_t n);

#endif
