/* A program that makes its own heaps: Cafe OS calls the __preinit_user it
 * exports, before the program's own start, in place of making the defaults. */
#include "cafe.h"

const char qilin_test_name[] = "preinit";

static MEMHeapHandle made_mem2, made_mem1;
static int initialised = 7;

void __preinit_user(MEMHeapHandle *mem1, MEMHeapHandle *foreground, MEMHeapHandle *mem2) {
    uint32_t start, size;
    OSGetMemBound(OS_MEM2, &start, &size);
    *mem2 = MEMCreateExpHeapEx((void *)start, size, 0);
    OSGetMemBound(OS_MEM1, &start, &size);
    *mem1 = MEMCreateFrmHeapEx((void *)start, size, 0);
    OSGetForegroundBucket(&start, &size);
    *foreground = MEMCreateFrmHeapEx((void *)start, size, 0);
}

void qilin_test(void) {
    made_mem2 = MEMGetBaseHeapHandle(MEM_BASE_HEAP_MEM2);
    made_mem1 = MEMGetBaseHeapHandle(MEM_BASE_HEAP_MEM1);
    uint32_t start, size;
    OSGetMemBound(OS_MEM2, &start, &size);
    CHECK(made_mem2 == (MEMHeapHandle)start);
    OSGetMemBound(OS_MEM1, &start, &size);
    CHECK(made_mem1 == (MEMHeapHandle)start);
    CHECK(MEMGetBaseHeapHandle(MEM_BASE_HEAP_FG) == (MEMHeapHandle)0xE0000000);
    /* The program's data is kept out of the heap it made over MEM2. */
    int *p = MEMAllocFromDefaultHeap(64);
    CHECK(p != 0);
    CHECK(!((uint8_t *)p <= (uint8_t *)&initialised && (uint8_t *)&initialised < (uint8_t *)p + 64));
    *p = 1;
    CHECK_EQ(initialised, 7);
    MEMFreeToDefaultHeap(p);
}
