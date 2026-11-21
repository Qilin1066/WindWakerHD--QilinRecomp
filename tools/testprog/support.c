/* What a freestanding C program needs that the compiler may call on its own,
 * and the start of every test program: main, then the verdict. */
#include "cafe.h"

int qilin_failures = 0;

void *memcpy(void *d, const void *s, size_t n) {
    uint8_t *dp = d;
    const uint8_t *sp = s;
    while (n--) *dp++ = *sp++;
    return d;
}
void *memmove(void *d, const void *s, size_t n) {
    uint8_t *dp = d;
    const uint8_t *sp = s;
    if (dp < sp) {
        while (n--) *dp++ = *sp++;
    } else {
        dp += n;
        sp += n;
        while (n--) *--dp = *--sp;
    }
    return d;
}
void *memset(void *d, int c, size_t n) {
    uint8_t *dp = d;
    while (n--) *dp++ = (uint8_t)c;
    return d;
}
int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *ap = a, *bp = b;
    for (; n; --n, ++ap, ++bp)
        if (*ap != *bp) return *ap < *bp ? -1 : 1;
    return 0;
}

extern const char qilin_test_name[];
void qilin_test(void);

int _start(void) {
    qilin_test();
    if (qilin_failures) OSReport("%s: %d checks failed\n", qilin_test_name, qilin_failures);
    else OSReport("%s: all passed\n", qilin_test_name);
    return qilin_failures;
}
