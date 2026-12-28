/*
 * verify/cbmc/cbmc_input_router.c — Bounded Model Check of Input Ownership Router
 *
 * Verifies production qwm_input_router_init / qwm_input_bind_slot /
 * qwm_input_route / qwm_input_release_window (src/core/qwm_state.c):
 *   1. No two active slots ever share the same non-zero device_id.
 *   2. Routing an active slot to target_wid != bound_window_id ALWAYS returns
 *      QWM_ERR_EPERM (for target_wid != 0) and NEVER succeeds (zero cross-window leakage).
 *   3. Single-focus fallback increments single_focus_fallbacks distinctly from mpx_dispatches.
 *   4. Releasing a window unbinds every slot targeting that window.
 */
#include <assert.h>
#include <stdint.h>
#include "core/qwm_core.h"

extern uint8_t  nondet_u8(void);
extern uint32_t nondet_u32(void);

#ifndef CBMC_STEPS
#define CBMC_STEPS 6
#endif

static void check_router_invariants(const qwm_input_router_t *r) {
    assert(r->mpx_supported == 0u || r->mpx_supported == 1u);

    /* Universal single-slot & pair uniqueness checks via nondeterministic probes
     * (exhaustive across all 0 <= i < j < QWM_MAX_INPUT_SLOTS in CBMC). */
    uint32_t pi = nondet_u32();
    uint32_t pj = nondet_u32();
    __CPROVER_assume(pi < QWM_MAX_INPUT_SLOTS);
    __CPROVER_assume(pj < QWM_MAX_INPUT_SLOTS);

    if (r->slots[pi].in_use != 0u) {
        assert(r->slots[pi].bound_window_id != 0u);
        assert(r->slots[pi].focus_mode == QWM_FOCUS_MPX ||
               r->slots[pi].focus_mode == QWM_FOCUS_FALLBACK_SINGLE);
        if (r->mpx_supported == 0u) {
            assert(r->slots[pi].focus_mode == QWM_FOCUS_FALLBACK_SINGLE);
        }
        if (r->slots[pi].focus_mode == QWM_FOCUS_MPX) {
            assert(r->slots[pi].device_id != 0u);
        }
        /* No two distinct active slots share the same non-zero device_id */
        if (pi != pj && r->slots[pj].in_use != 0u && r->slots[pi].device_id != 0u) {
            assert(r->slots[pi].device_id != r->slots[pj].device_id);
        }
    }
}

int main(void) {
    qwm_input_router_t router;
    uint32_t mpx_sup = nondet_u8() & 1u;
    qwm_input_router_init(&router, mpx_sup);
    check_router_invariants(&router);

    for (int step = 0; step < CBMC_STEPS; step++) {
        uint8_t op = nondet_u8();
        __CPROVER_assume(op <= 2u);

        if (op == 0u) {
            /* BIND SLOT */
            uint32_t slot_id = nondet_u32();
            __CPROVER_assume(slot_id <= QWM_MAX_INPUT_SLOTS); /* 0..16, includes OOB 16 */
            uint32_t dev_id = nondet_u32();
            __CPROVER_assume(dev_id <= 5u); /* 0..5, forces device collisions */
            uint32_t wid = nondet_u32();
            __CPROVER_assume(wid <= 4u);    /* 0..4, includes invalid 0 */
            uint8_t m_sel = nondet_u8();
            __CPROVER_assume(m_sel <= 2u);
            qwm_focus_mode_t mode = (m_sel == 0u) ? QWM_FOCUS_MPX
                                  : (m_sel == 1u) ? QWM_FOCUS_FALLBACK_SINGLE
                                                  : QWM_FOCUS_UNKNOWN;

            int rc = qwm_input_bind_slot(&router, slot_id, dev_id, wid, mode);
            if (slot_id >= QWM_MAX_INPUT_SLOTS || wid == 0u ||
                (mode != QWM_FOCUS_MPX && mode != QWM_FOCUS_FALLBACK_SINGLE)) {
                assert(rc == QWM_ERR_INVAL);
            } else if (rc == QWM_OK) {
                assert(router.slots[slot_id].in_use == 1u);
                assert(router.slots[slot_id].bound_window_id == wid);
                assert(router.slots[slot_id].device_id == dev_id);
                if (router.mpx_supported != 0u && mode == QWM_FOCUS_MPX && dev_id != 0u) {
                    assert(router.slots[slot_id].focus_mode == QWM_FOCUS_MPX);
                } else {
                    assert(router.slots[slot_id].focus_mode == QWM_FOCUS_FALLBACK_SINGLE);
                }
            } else {
                assert(rc == QWM_ERR_BUSY);
                assert(dev_id != 0u);
            }
        } else if (op == 1u) {
            /* ROUTE INPUT */
            uint32_t slot_id = nondet_u32();
            __CPROVER_assume(slot_id <= QWM_MAX_INPUT_SLOTS);
            uint32_t target_wid = nondet_u32();
            __CPROVER_assume(target_wid <= 4u);

            uint64_t prev_mpx = router.mpx_dispatches;
            uint64_t prev_fb  = router.single_focus_fallbacks;
            int valid_active  = (slot_id < QWM_MAX_INPUT_SLOTS &&
                                 router.slots[slot_id].in_use != 0u);
            uint32_t bound_wid = valid_active ? router.slots[slot_id].bound_window_id : 0u;
            qwm_focus_mode_t slot_mode = valid_active ? router.slots[slot_id].focus_mode
                                                      : QWM_FOCUS_UNKNOWN;

            uint32_t out_dev = 0u;
            qwm_focus_mode_t out_mode = QWM_FOCUS_UNKNOWN;
            int rc = qwm_input_route(&router, slot_id, target_wid, &out_dev, &out_mode);

            if (slot_id >= QWM_MAX_INPUT_SLOTS || target_wid == 0u || !valid_active) {
                assert(rc == QWM_ERR_INVAL);
                assert(router.mpx_dispatches == prev_mpx);
                assert(router.single_focus_fallbacks == prev_fb);
            } else if (target_wid != bound_wid) {
                /* Strict zero cross-window leakage */
                assert(rc == QWM_ERR_EPERM);
                assert(router.mpx_dispatches == prev_mpx);
                assert(router.single_focus_fallbacks == prev_fb);
            } else {
                assert(rc == QWM_OK);
                assert(out_mode == slot_mode);
                assert(out_dev == router.slots[slot_id].device_id);
                /* Distinct counter increments for MPX vs single-focus fallback */
                if (out_mode == QWM_FOCUS_MPX) {
                    assert(router.mpx_supported == 1u);
                    assert(router.mpx_dispatches == prev_mpx + 1u);
                    assert(router.single_focus_fallbacks == prev_fb);
                } else {
                    assert(out_mode == QWM_FOCUS_FALLBACK_SINGLE);
                    assert(router.single_focus_fallbacks == prev_fb + 1u);
                    assert(router.mpx_dispatches == prev_mpx);
                }
            }
        } else {
            /* RELEASE WINDOW */
            uint32_t wid = nondet_u32();
            __CPROVER_assume(wid <= 4u);
            qwm_input_release_window(&router, wid);
            uint32_t pk = nondet_u32();
            __CPROVER_assume(pk < QWM_MAX_INPUT_SLOTS);
            if (router.slots[pk].in_use != 0u) {
                assert(router.slots[pk].bound_window_id != wid);
            }
        }

        check_router_invariants(&router);
    }

    return 0;
}
