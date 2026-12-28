/*
 * verify/cbmc/cbmc_handles.c — Bounded Model Check of qwm Handle Lifecycle FSM
 *
 * Verifies production qwm_handles_init / qwm_handle_alloc / qwm_handle_map /
 * qwm_handle_unmap / qwm_handle_free (src/core/qwm_state.c) over K=10
 * nondeterministic operations across all QWM_MAX_HANDLES slots:
 *   1. UNUSED => refcount == 0 && generation == 0
 *   2. MAPPED => refcount >= 1 && generation >= 1
 *   3. ABA protection (stale generation always rejected, even after slot reuse)
 *   4. UAF protection (cannot free while MAPPED)
 *   5. Strict channel isolation (QWM_CHAN_AGENT NEVER maps QWM_BUF_HUMAN_RAW)
 */
#include <assert.h>
#include <stdint.h>
#include "core/qwm_core.h"

extern uint8_t  nondet_u8(void);
extern uint32_t nondet_u32(void);
extern uint64_t nondet_u64(void);

#ifndef CBMC_STEPS
#define CBMC_STEPS 6
#endif

static void check_slot_invariant(const qwm_handle_table_t *tbl, uint32_t i) {
    const qwm_handle_slot_t *s = &tbl->slots[i];
    if (s->state == QWM_HANDLE_UNUSED) {
        assert(s->refcount == 0u);
        assert(s->generation == 0u);
        assert(s->buf_class == QWM_BUF_NONE);
    } else if (s->state == QWM_HANDLE_ALLOCATED) {
        assert(s->refcount == 0u);
        assert(s->generation >= 1u);
        assert(s->generation < tbl->next_generation);
        assert(s->buf_class == QWM_BUF_AGENT_REDACTED ||
               s->buf_class == QWM_BUF_HUMAN_RAW);
    } else if (s->state == QWM_HANDLE_MAPPED) {
        assert(s->refcount >= 1u);
        assert(s->refcount <= 1024u);
        assert(s->generation >= 1u);
        assert(s->generation < tbl->next_generation);
        assert(s->buf_class == QWM_BUF_AGENT_REDACTED ||
               s->buf_class == QWM_BUF_HUMAN_RAW);
    } else if (s->state == QWM_HANDLE_RETIRED) {
        assert(s->refcount == 0u);
        assert(s->generation >= 1u);
        assert(s->generation < tbl->next_generation);
        assert(s->buf_class == QWM_BUF_AGENT_REDACTED ||
               s->buf_class == QWM_BUF_HUMAN_RAW);
    } else {
        assert(0);
    }
}

int main(void) {
    qwm_handle_table_t tbl;
    qwm_handles_init(&tbl);
    assert(tbl.next_generation == 1u);

    /* Track one live handle and one previously-freed handle to stress ABA */
    uint32_t last_idx  = 0u;
    uint64_t last_gen  = 0u;
    uint32_t has_last  = 0u;

    uint32_t stale_idx = 0u;
    uint64_t stale_gen = 0u;
    uint32_t has_stale = 0u;

    for (int step = 0; step < CBMC_STEPS; step++) {
        uint8_t op = nondet_u8();
        __CPROVER_assume(op <= 3u);

        if (op == 0u) {
            /* ALLOC */
            uint8_t cls_sel = nondet_u8();
            __CPROVER_assume(cls_sel <= 2u);
            qwm_buf_class_t cls = (cls_sel == 0u) ? QWM_BUF_AGENT_REDACTED
                                : (cls_sel == 1u) ? QWM_BUF_HUMAN_RAW
                                                  : QWM_BUF_NONE;
            uint32_t wid = nondet_u32();
            __CPROVER_assume(wid <= 7u);
            uint64_t sz  = nondet_u64();
            __CPROVER_assume(sz <= 16u); /* covers 0 (invalid) and >0 (valid) */
            uint32_t idx = 0u;
            uint64_t gen = 0u;

            int rc = qwm_handle_alloc(&tbl, cls, wid, sz, &idx, &gen);
            if (rc == QWM_OK) {
                assert(idx < QWM_MAX_HANDLES);
                assert(gen >= 1u);
                assert(cls == QWM_BUF_AGENT_REDACTED || cls == QWM_BUF_HUMAN_RAW);
                assert(sz > 0u);
                assert(tbl.slots[idx].state == QWM_HANDLE_ALLOCATED);
                assert(tbl.slots[idx].refcount == 0u);
                assert(tbl.slots[idx].generation == gen);
                /* ABA guarantee: newly allocated generation never equals a freed gen */
                if (has_stale != 0u) {
                    assert(gen != stale_gen);
                }
                last_idx = idx;
                last_gen = gen;
                has_last = 1u;
            }
        } else {
            /* Pick target (idx, gen) for MAP / UNMAP / FREE */
            uint8_t target_sel = nondet_u8();
            __CPROVER_assume(target_sel <= 2u);
            uint32_t idx;
            uint64_t gen;
            if (target_sel == 0u && has_last != 0u) {
                idx = last_idx;
                gen = last_gen;
            } else if (target_sel == 1u && has_stale != 0u) {
                idx = stale_idx;
                gen = stale_gen;
            } else {
                idx = nondet_u32();
                __CPROVER_assume(idx <= QWM_MAX_HANDLES); /* 0..64, includes OOB 64 */
                gen = nondet_u64();
                __CPROVER_assume(gen <= 15u); /* covers 0, all K<=10 gens, and future gens */
            }

            int in_range     = (idx < QWM_MAX_HANDLES);
            int gen_mismatch = in_range && (gen != tbl.slots[idx].generation);

            if (op == 1u) {
                /* MAP */
                uint8_t role_sel = nondet_u8();
                __CPROVER_assume(role_sel <= 3u);
                qwm_channel_role_t role = (role_sel == 0u) ? QWM_CHAN_AGENT
                                        : (role_sel == 1u) ? QWM_CHAN_HUMAN
                                        : (role_sel == 2u) ? QWM_CHAN_POLICY
                                                           : QWM_CHAN_NONE;

                int was_human_raw = in_range && (tbl.slots[idx].buf_class == QWM_BUF_HUMAN_RAW);
                uint32_t prev_ref = in_range ? tbl.slots[idx].refcount : 0u;

                int rc = qwm_handle_map(&tbl, idx, gen, role);

                /* Strict channel isolation: AGENT NEVER succeeds mapping HUMAN_RAW */
                if (role == QWM_CHAN_AGENT && was_human_raw) {
                    assert(rc != QWM_OK);
                    if (gen != 0u && !gen_mismatch) {
                        assert(rc == QWM_ERR_EPERM);
                    }
                }
                /* ABA protection: stale / mismatched generation always rejected */
                if (gen_mismatch || gen == 0u || !in_range) {
                    assert(rc == QWM_ERR_INVAL);
                }
                if (rc == QWM_OK) {
                    assert(in_range);
                    assert(tbl.slots[idx].state == QWM_HANDLE_MAPPED);
                    assert(tbl.slots[idx].refcount == prev_ref + 1u);
                    assert(tbl.slots[idx].generation >= 1u);
                    assert(!(role == QWM_CHAN_AGENT &&
                             tbl.slots[idx].buf_class == QWM_BUF_HUMAN_RAW));
                }
            } else if (op == 2u) {
                /* UNMAP */
                uint32_t prev_ref = in_range ? tbl.slots[idx].refcount : 0u;
                int rc = qwm_handle_unmap(&tbl, idx, gen);
                if (gen_mismatch || gen == 0u || !in_range) {
                    assert(rc == QWM_ERR_INVAL);
                }
                if (rc == QWM_OK) {
                    assert(in_range);
                    assert(prev_ref >= 1u);
                    assert(tbl.slots[idx].refcount == prev_ref - 1u);
                    if (tbl.slots[idx].refcount == 0u) {
                        assert(tbl.slots[idx].state == QWM_HANDLE_RETIRED);
                    } else {
                        assert(tbl.slots[idx].state == QWM_HANDLE_MAPPED);
                    }
                }
            } else {
                /* FREE */
                int was_mapped = in_range && (tbl.slots[idx].state == QWM_HANDLE_MAPPED);
                int rc = qwm_handle_free(&tbl, idx, gen);
                if (gen_mismatch || gen == 0u || !in_range) {
                    assert(rc == QWM_ERR_INVAL);
                }
                if (was_mapped && !gen_mismatch && gen != 0u) {
                    assert(rc == QWM_ERR_BUSY);
                }
                if (rc == QWM_OK) {
                    assert(in_range);
                    assert(tbl.slots[idx].state == QWM_HANDLE_UNUSED);
                    assert(tbl.slots[idx].refcount == 0u);
                    stale_idx = idx;
                    stale_gen = gen;
                    has_stale = 1u;
                }
            }
        }

        /* Universal invariant check via nondeterministic slot probe across all 64 slots */
        uint32_t probe = nondet_u32();
        __CPROVER_assume(probe < QWM_MAX_HANDLES);
        check_slot_invariant(&tbl, probe);
    }

    /* Post-sequence ABA check on tracked freed handle */
    if (has_stale != 0u) {
        assert(tbl.slots[stale_idx].generation != stale_gen);
        assert(qwm_handle_map(&tbl, stale_idx, stale_gen, QWM_CHAN_HUMAN) == QWM_ERR_INVAL);
        assert(qwm_handle_map(&tbl, stale_idx, stale_gen, QWM_CHAN_AGENT) == QWM_ERR_INVAL);
        assert(qwm_handle_unmap(&tbl, stale_idx, stale_gen) == QWM_ERR_INVAL);
        assert(qwm_handle_free(&tbl, stale_idx, stale_gen) == QWM_ERR_INVAL);
    }

    return 0;
}
