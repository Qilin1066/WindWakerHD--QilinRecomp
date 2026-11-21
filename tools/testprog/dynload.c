/* Libraries found by name at run time (OSDynLoad), as a program finds the
 * ones it doesn't import. */
#include "cafe.h"

const char qilin_test_name[] = "dynload";

typedef uint32_t OSDynLoad_Module;
int32_t OSDynLoad_Acquire(const char *name, OSDynLoad_Module *out);
int32_t OSDynLoad_IsModuleLoaded(const char *name, OSDynLoad_Module *out);
int32_t OSDynLoad_FindExport(OSDynLoad_Module module, BOOL is_data, const char *name, void *out);
int32_t OSDynLoad_GetModuleName(OSDynLoad_Module module, char *out, int32_t *size);
void OSDynLoad_Release(OSDynLoad_Module module);
int32_t OSDynLoad_SetAllocator(void *alloc, void *free);
int32_t OSDynLoad_GetAllocator(void **alloc, void **free);

static int same(const char *a, const char *b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}

static void *my_alloc(uint32_t size) { return (void *)size; }
static void my_free(void *p) { (void)p; }

void qilin_test(void) {
    OSDynLoad_Module core = 0, core2 = 0, missing = 0, sound = 0;
    CHECK_EQ(OSDynLoad_Acquire("coreinit.rpl", &core), 0);
    CHECK(core != 0);
    CHECK_EQ(OSDynLoad_Acquire("CoreInit", &core2), 0); /* one library, whatever its spelling */
    CHECK(core == core2);
    CHECK_EQ(OSDynLoad_Acquire("sndcore2.rpl", &sound), 0);
    CHECK(sound != core);
    CHECK_EQ(OSDynLoad_Acquire("not_a_library.rpl", &missing), (int32_t)0xFFFFFFFA);
    CHECK_EQ(OSDynLoad_IsModuleLoaded("vpad", &missing), 0);

    char name[32];
    int32_t size = sizeof name;
    CHECK_EQ(OSDynLoad_GetModuleName(core, name, &size), 0);
    CHECK(same(name, "coreinit"));

    /* A function the program doesn't import, called through what was found. */
    OSTime (*get_time)(void) = 0;
    CHECK_EQ(OSDynLoad_FindExport(core, 0, "OSGetTime", &get_time), 0);
    CHECK(get_time != 0);
    const OSTime a = OSGetTime(), b = get_time(), c = OSGetTime();
    CHECK(a <= b && b <= c);

    /* A variable: the same one the program imports. */
    void *(**alloc)(uint32_t) = 0;
    CHECK_EQ(OSDynLoad_FindExport(core, 1, "MEMAllocFromDefaultHeap", &alloc), 0);
    CHECK(alloc == &MEMAllocFromDefaultHeap);
    void *p = (*alloc)(64);
    CHECK(p != 0);
    MEMFreeToDefaultHeap(p);
    void *(**alloc_ex)(uint32_t, int32_t) = 0;
    CHECK_EQ(OSDynLoad_FindExport(core, 1, "MEMAllocFromDefaultHeapEx", &alloc_ex), 0);
    CHECK(alloc_ex != 0 && *alloc_ex != 0);

    /* One the runtime has no code for: found (the console has it); calling it would stop the program. */
    void (*later)(void) = 0;
    CHECK_EQ(OSDynLoad_FindExport(sound, 0, "AXNotARealFunction", &later), 0);
    CHECK(later != 0);

    void *got_alloc = 0, *got_free = 0;
    CHECK_EQ(OSDynLoad_SetAllocator((void *)my_alloc, (void *)my_free), 0);
    CHECK_EQ(OSDynLoad_GetAllocator(&got_alloc, &got_free), 0);
    CHECK(got_alloc == (void *)my_alloc && got_free == (void *)my_free);

    OSDynLoad_Release(core2);
    OSDynLoad_Release(core);
    OSDynLoad_Release(sound);
}
