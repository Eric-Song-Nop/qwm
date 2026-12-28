/* Phase 0 Negative Witness: libFuzzer MUST find crash on "QWM!" trigger */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size >= 4 && memcmp(data, "QWM!", 4) == 0) {
        volatile uint8_t *p = (volatile uint8_t *)malloc(4);
        if (p) {
            p[4] = 1; /* Intentional OOB write caught by ASan + libFuzzer */
            (void)p[4];
            free((void *)(uintptr_t)p);
        }
    }
    return 0;
}
