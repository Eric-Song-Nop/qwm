/* Phase 0 Negative Witness: ASan MUST catch this 1-byte heap OOB write */
#include <stdint.h>
#include <stdlib.h>

int main(void) {
    volatile size_t n = 16;
    volatile uint8_t *buf = malloc(n);
    if (!buf) return 2;
    buf[n] = 0xAA; /* Intentional 1-byte OOB write */
    uint8_t v = buf[n];
    free((void *)(uintptr_t)buf);
    return (int)v;
}
