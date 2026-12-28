/* Phase 0 Negative Witness: CBMC MUST FIND A COUNTEREXAMPLE TRACE.
 * Bug: frees handle directly from MAPPED while refcount > 0 (Use-After-Free).
 */
#include <assert.h>
#include <stdint.h>

enum p0_state { P0_UNUSED = 0, P0_ALLOCATED = 1, P0_MAPPED = 2, P0_RETIRED = 3 };

struct p0_handle {
    enum p0_state state;
    uint32_t refcount;
    uint64_t generation;
};

extern uint8_t nondet_u8(void);

int main(void) {
    struct p0_handle h = { P0_UNUSED, 0u, 0u };
    for (int step = 0; step < 6; step++) {
        uint8_t op = nondet_u8();
        if (op == 0u && h.state == P0_UNUSED) {
            h.state = P0_ALLOCATED;
            h.generation += 1u;
        } else if (op == 1u && h.state == P0_ALLOCATED) {
            h.state = P0_MAPPED;
            h.refcount = 1u;
        } else if (op == 2u && h.state == P0_MAPPED) {
            /* BUG: transitions to UNUSED without waiting for refcount == 0 */
            h.state = P0_UNUSED;
        }
        if (h.state == P0_UNUSED) {
            assert(h.refcount == 0u);
        }
    }
    return 0;
}
