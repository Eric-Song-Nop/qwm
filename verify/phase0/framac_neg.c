/* Phase 0 Negative Witness: Frama-C WP MUST REJECT this buggy implementation.
 * Bug: uses 32-bit multiplication without upper-bound check -> silent wraparound.
 */
#include <stdint.h>

/*@
  requires \valid(out_bytes);
  requires w > 0 && h > 0 && w <= 65536 && h <= 65536;
  assigns *out_bytes;
  ensures \result == 0;
  ensures *out_bytes == (uint64_t)w * (uint64_t)h * 4ULL;
*/
int p0_calc_frame_bytes_buggy(uint32_t w, uint32_t h, uint64_t *out_bytes) {
    /* BUG: 32-bit overflow when w*h*4 >= 2^32 (e.g. w=32768, h=32768) */
    uint32_t broken = w * h * 4u;
    *out_bytes = (uint64_t)broken;
    return 0;
}
