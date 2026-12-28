/* Phase 0 Positive Witness: Frama-C WP + Eva
 * Proves overflow-safe byte-size computation for RGBA32 framebuffers.
 */
#include <stdint.h>
#include <stddef.h>

#define QWM_P0_MAX_DIM 16384u
#define QWM_P0_BPP     4u

/*@
  requires \valid(out_bytes);
  assigns *out_bytes;
  behavior valid_dims:
    assumes w > 0 && h > 0 && w <= QWM_P0_MAX_DIM && h <= QWM_P0_MAX_DIM;
    ensures \result == 0;
    ensures *out_bytes == (uint64_t)w * (uint64_t)h * (uint64_t)QWM_P0_BPP;
    ensures *out_bytes <= (uint64_t)QWM_P0_MAX_DIM * (uint64_t)QWM_P0_MAX_DIM * 4ULL;
  behavior invalid_dims:
    assumes w == 0 || h == 0 || w > QWM_P0_MAX_DIM || h > QWM_P0_MAX_DIM;
    ensures \result == -1;
    ensures *out_bytes == 0;
  complete behaviors;
  disjoint behaviors;
*/
int p0_calc_frame_bytes(uint32_t w, uint32_t h, uint64_t *out_bytes) {
    if (w == 0u || h == 0u || w > QWM_P0_MAX_DIM || h > QWM_P0_MAX_DIM) {
        *out_bytes = 0u;
        return -1;
    }
    uint64_t pixels = (uint64_t)w * (uint64_t)h;
    *out_bytes = pixels * (uint64_t)QWM_P0_BPP;
    return 0;
}

#ifdef FRAMA_C_EVA_MAIN
#include "__fc_builtin.h"
int main(void) {
    uint64_t out = 0;
    uint32_t w = Frama_C_unsigned_int_interval(0u, 32768u);
    uint32_t h = Frama_C_unsigned_int_interval(0u, 32768u);
    int rc = p0_calc_frame_bytes(w, h, &out);
    return (rc == 0 && out > 0) ? 0 : 1;
}
#endif
