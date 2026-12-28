/* Phase 0 Positive Witness: libFuzzer safe header parser */
#include <stddef.h>
#include <stdint.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 8) return 0;
    uint32_t magic = ((uint32_t)data[0]) | ((uint32_t)data[1] << 8) |
                     ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
    uint32_t len   = ((uint32_t)data[4]) | ((uint32_t)data[5] << 8) |
                     ((uint32_t)data[6] << 16) | ((uint32_t)data[7] << 24);
    if (magic == 0x51574D31u && len <= size - 8u) {
        volatile uint8_t acc = 0;
        for (uint32_t i = 0; i < len; i++) {
            acc ^= data[8u + i];
        }
        (void)acc;
    }
    return 0;
}
