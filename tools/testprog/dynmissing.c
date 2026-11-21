/* Calling a function found with OSDynLoad that the runtime has no code for
 * must stop the program, naming it. */
#include "cafe.h"

const char qilin_test_name[] = "dynmissing";

int32_t OSDynLoad_Acquire(const char *name, uint32_t *out);
int32_t OSDynLoad_FindExport(uint32_t module, BOOL is_data, const char *name, void *out);

void qilin_test(void) {
    uint32_t sound = 0;
    void (*fn)(void) = 0;
    CHECK_EQ(OSDynLoad_Acquire("sndcore2.rpl", &sound), 0);
    CHECK_EQ(OSDynLoad_FindExport(sound, 0, "AXNotARealFunction", &fn), 0);
    fn();
    OSReport("FAIL: the call returned\n");
}
