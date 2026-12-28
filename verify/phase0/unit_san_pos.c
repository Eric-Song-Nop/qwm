/* Phase 0 Positive Witness: Unit + ASan/UBSan */
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    uint8_t *buf = calloc(64, 1);
    assert(buf != NULL);
    buf[0] = 0x51;
    buf[63] = 0x4D;
    assert(buf[0] == 0x51 && buf[63] == 0x4D);
    free(buf);
    return 0;
}
