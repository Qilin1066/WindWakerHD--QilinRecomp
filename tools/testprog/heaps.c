/* Memory and heaps, as a Wii U program uses them (docs/runtime.md). */
#include "cafe.h"

const char qilin_test_name[] = "heaps";

static int initialised = 42; /* data the loader put in place */
static uint8_t zeroes[256];  /* BSS */

static void test_map(void) {
    uint32_t start = 0, size = 0;
    CHECK_EQ(OSGetMemBound(OS_MEM2, &start, &size), 0);
    CHECK((uint32_t)&initialised >= start && (uint32_t)&initialised < start + size);
    CHECK(size >= 0x10000000);
    CHECK_EQ(OSGetMemBound(OS_MEM1, &start, &size), 0);
    CHECK_EQ(start, 0xF4000000);
    CHECK_EQ(size, 32 << 20);
    CHECK(OSGetForegroundBucket(&start, &size));
    CHECK_EQ(start, 0xE0000000);
    CHECK_EQ(initialised, 42);
    int all_zero = 1;
    for (int i = 0; i < 256; ++i)
        if (zeroes[i]) all_zero = 0;
    CHECK(all_zero);
}

static void test_default_heap(void) {
    MEMHeapHandle mem2 = MEMGetBaseHeapHandle(MEM_BASE_HEAP_MEM2);
    CHECK(mem2 != 0);
    uint32_t before = MEMGetTotalFreeSizeForExpHeap(mem2);
    uint8_t *a = MEMAllocFromDefaultHeap(1000);
    uint8_t *b = MEMAllocFromDefaultHeapEx(5000, 256);
    CHECK(a && b);
    CHECK(((uint32_t)b & 255) == 0);
    CHECK(MEMFindContainHeap(a) == mem2);
    /* Not on the program's data. */
    CHECK(!((uint32_t)a <= (uint32_t)&initialised && (uint32_t)&initialised < (uint32_t)a + 1000));
    memset(a, 0xAA, 1000);
    memset(b, 0xBB, 5000);
    CHECK_EQ(initialised, 42);
    CHECK_EQ(MEMGetSizeForMBlockExpHeap(a), 1000);
    MEMFreeToDefaultHeap(a);
    MEMFreeToDefaultHeap(b);
    CHECK_EQ(MEMGetTotalFreeSizeForExpHeap(mem2), before);
}

static uint8_t arena[0x10000] __attribute__((aligned(64)));

static void test_exp_heap(void) {
    MEMHeapHandle h = MEMCreateExpHeapEx(arena, sizeof arena, MEM_HEAP_FLAG_ZERO_ALLOCATED);
    CHECK(h == (MEMHeapHandle)arena);
    uint32_t all = MEMGetAllocatableSizeForExpHeapEx(h, 4);
    CHECK(all > 0xF000 && all < 0x10000);
    /* Everything allocatable, then nothing. */
    void *whole = MEMAllocFromExpHeapEx(h, all, 4);
    CHECK(whole != 0);
    CHECK(MEMAllocFromExpHeapEx(h, 4, 4) == 0);
    MEMFreeToExpHeap(h, whole);
    CHECK_EQ(MEMGetAllocatableSizeForExpHeapEx(h, 4), all);
    /* From the head and from the tail. */
    uint8_t *head = MEMAllocFromExpHeapEx(h, 100, 16);
    uint8_t *tail = MEMAllocFromExpHeapEx(h, 100, -64);
    CHECK(head && tail && head < tail);
    CHECK(((uint32_t)tail & 63) == 0);
    CHECK(tail + 100 <= arena + sizeof arena);
    CHECK(head[0] == 0 && head[99] == 0); /* zeroed: the heap's flag */
    /* Freed neighbours merge back into one free range. */
    uint8_t *x = MEMAllocFromExpHeapEx(h, 200, 4);
    uint8_t *y = MEMAllocFromExpHeapEx(h, 200, 4);
    CHECK(x && y && y > x);
    MEMFreeToExpHeap(h, x);
    MEMFreeToExpHeap(h, y);
    uint8_t *z = MEMAllocFromExpHeapEx(h, 400, 4);
    CHECK(z == x);
    /* Growing in place into free memory after it, and shrinking. */
    CHECK_EQ(MEMResizeForMBlockExpHeap(h, z, 1000), 1000);
    CHECK_EQ(MEMGetSizeForMBlockExpHeap(z), 1000);
    CHECK_EQ(MEMResizeForMBlockExpHeap(h, z, 16), 16);
    MEMFreeToExpHeap(h, z);
    MEMFreeToExpHeap(h, head);
    MEMFreeToExpHeap(h, tail);
    CHECK_EQ(MEMGetAllocatableSizeForExpHeapEx(h, 4), all);
    MEMDestroyExpHeap(h);
}

static void test_frame_heap(void) {
    MEMHeapHandle h = MEMCreateFrmHeapEx(arena, sizeof arena, 0);
    CHECK(h != 0);
    uint32_t all = MEMGetAllocatableSizeForFrmHeapEx(h, 4);
    uint8_t *a = MEMAllocFromFrmHeapEx(h, 1000, 4);
    CHECK(MEMRecordStateForFrmHeap(h, 7));
    uint8_t *b = MEMAllocFromFrmHeapEx(h, 1000, 4);
    uint8_t *t = MEMAllocFromFrmHeapEx(h, 1000, -4);
    CHECK(a && b && t && a < b && b < t);
    CHECK(MEMFreeByStateToFrmHeap(h, 7));
    /* Back to the state recorded: b's memory is next again (the record's 16 bytes stay taken). */
    uint8_t *b2 = MEMAllocFromFrmHeapEx(h, 1000, 4);
    CHECK(b2 == b);
    MEMFreeToFrmHeap(h, MEM_FRM_HEAP_FREE_ALL);
    CHECK_EQ(MEMGetAllocatableSizeForFrmHeapEx(h, 4), all);
    CHECK(MEMAllocFromFrmHeapEx(h, all + 4, 4) == 0);
    MEMDestroyFrmHeap(h);
}

static void test_unit_heap(void) {
    MEMHeapHandle h = MEMCreateUnitHeapEx(arena, 0x1000, 100, 32, 0);
    CHECK(h != 0);
    uint32_t n = MEMCountFreeBlockForUnitHeap(h);
    CHECK(n > 30 && n < 40);
    void *u[64];
    uint32_t got = 0;
    while (got < 64 && (u[got] = MEMAllocFromUnitHeap(h)) != 0) ++got;
    CHECK_EQ(got, n);
    CHECK(((uint32_t)u[0] & 31) == 0);
    CHECK_EQ(MEMCountFreeBlockForUnitHeap(h), 0);
    for (uint32_t i = 0; i < got; ++i) MEMFreeToUnitHeap(h, u[i]);
    CHECK_EQ(MEMCountFreeBlockForUnitHeap(h), n);
}

static void test_system(void) {
    uint8_t *p = OSAllocFromSystem(4096, 64);
    CHECK(p && ((uint32_t)p & 63) == 0);
    memset(p, 1, 4096);
    OSFreeToSystem(p);
    DCFlushRange(arena, sizeof arena);
    memset(arena, 0xFF, 128);
    DCZeroRange(arena, 64);
    CHECK(arena[0] == 0 && arena[63] == 0 && arena[64] == 0xFF);
}

void qilin_test(void) {
    test_map();
    test_default_heap();
    test_exp_heap();
    test_frame_heap();
    test_unit_heap();
    test_system();
}
