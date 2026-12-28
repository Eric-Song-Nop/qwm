/* Phase 0 Positive Witness: CBMC Bounded Model Checking
 * Handle lifecycle FSM: UNUSED -> ALLOCATED -> MAPPED -> RETIRED -> UNUSED
 */
#include <assert.h>
#include <stdint.h>

enum p0_state { P0_UNUSED = 0, P0_ALLOCATED = 1, P0_MAPPED = 2, P0_RETIRED = 3 };

struct p0_handle {
    enum p0_state state;
    uint32_t refcount;
    uint64_t generation;
};

static void check_inv(const struct p0_handle *h) {
    if (h->state == P0_UNUSED) {
        assert(h->refcount == 0u);
    }
    if (h->state == P0_MAPPED) {
        assert(h->refcount >= 1u);
        assert(h->generation >= 1u);
    }
}

extern uint8_t nondet_u8(void);

int main(void) {
    struct p0_handle h = { P0_UNUSED, 0u, 0u };
    for (int step = 0; step < 12; step++) {
        uint8_t op = nondet_u8();
        if (op == 0u && h.state == P0_UNUSED) {
            h.state = P0_ALLOCATED;
            h.generation += 1u;
            h.refcount = 0u;
        } else if (op == 1u && h.state == P0_ALLOCATED) {
            h.state = P0_MAPPED;
            h.refcount = 1u;
        } else if (op == 2u && h.state == P0_MAPPED && h.refcount < 100u) {
            h.refcount += 1u;
        } else if (op == 3u && h.state == P0_MAPPED) {
            h.refcount -= 1u;
            if (h.refcount == 0u) {
                h.state = P0_RETIRED;
            }
        } else if (op == 4u && (h.state == P0_RETIRED || h.state == P0_ALLOCATED)) {
            h.state = P0_UNUSED;
        }
        check_inv(&h);
    }
    return 0;
}
