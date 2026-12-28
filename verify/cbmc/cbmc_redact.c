/*
 * verify/cbmc/cbmc_redact.c — Bounded Model Check of Fail-Closed Redaction Engine
 *
 * Verifies production qwm_redact_init / qwm_redact_set_mask /
 * qwm_redact_clear_window / qwm_redact_evaluate / qwm_redact_apply_frame
 * (src/core/qwm_redact.c + src/core/qwm_geom.c):
 *   1. Expired mask -> evaluate NEVER returns ALLOW; apply_frame blacks out
 *      every pixel in a 4x4 frame to QWM_REDACT_FILL_PIXEL.
 *   2. Mismatched geom_epoch -> evaluate NEVER returns ALLOW; apply_frame
 *      blacks out every pixel in a 4x4 frame to QWM_REDACT_FILL_PIXEL.
 *   3. Mask table overflow -> returns QWM_ERR_NOMEM, sets mask_overflow=1,
 *      evaluate NEVER returns ALLOW (always FULL_MASK), and apply_frame
 *      blacks out every pixel in a 4x4 frame to QWM_REDACT_FILL_PIXEL.
 *   4. On ALLOW, every pixel inside each active mask's clipped rectangle
 *      equals QWM_REDACT_FILL_PIXEL.
 */
#include <assert.h>
#include <stdint.h>
#include "core/qwm_core.h"

extern uint8_t  nondet_u8(void);
extern int32_t  nondet_i32(void);
extern uint32_t nondet_u32(void);
extern uint64_t nondet_u64(void);

#ifndef FRAME_W
#define FRAME_W 2u
#endif
#ifndef FRAME_H
#define FRAME_H 2u
#endif
#define FRAME_N (FRAME_W * FRAME_H)

static void verify_evaluate_and_apply(const qwm_redact_registry_t *reg,
                                      uint32_t wid,
                                      uint64_t cur_geom_epoch,
                                      uint64_t now_ns) {
    int any_expired      = 0;
    int any_geom_stale   = 0;
    int any_reject_stale = 0;
    uint32_t expected_active = 0u;

    for (uint32_t i = 0u; i < QWM_MAX_MASKS; i++) {
        const qwm_mask_entry_t *m = &reg->masks[i];
        if (m->active == 0u || m->window_id != wid) {
            continue;
        }
        expected_active += 1u;
        int exp = (m->expires_at_ns != 0u && now_ns > m->expires_at_ns) ? 1 : 0;
        int gst = (m->geom_epoch != 0u && cur_geom_epoch != m->geom_epoch) ? 1 : 0;
        if (exp) {
            any_expired = 1;
        }
        if (gst) {
            any_geom_stale = 1;
        }
        if ((exp || gst) && m->fail_policy == QWM_FAIL_REJECT) {
            any_reject_stale = 1;
        }
    }

    uint32_t active_masks = 0u;
    qwm_redact_decision_t dec = qwm_redact_evaluate(
        reg, wid, cur_geom_epoch, now_ns, &active_masks);

    /* Fail-closed decision assertions */
    if (reg->mask_overflow != 0u) {
        assert(dec != QWM_REDACT_DECISION_ALLOW);
        assert(dec == QWM_REDACT_DECISION_FULL_MASK);
    } else if (any_expired || any_geom_stale) {
        assert(dec != QWM_REDACT_DECISION_ALLOW);
        assert(active_masks == expected_active);
        if (any_reject_stale) {
            assert(dec == QWM_REDACT_DECISION_REJECT);
        } else {
            assert(dec == QWM_REDACT_DECISION_FULL_MASK);
        }
    } else {
        assert(dec == QWM_REDACT_DECISION_ALLOW);
        assert(active_masks == expected_active);
    }

    /* Populate a 4x4 frame with nondeterministic raw pixels */
    uint32_t pixels[FRAME_N];
    for (uint32_t p = 0u; p < FRAME_N; p++) {
        pixels[p] = nondet_u32();
    }

    uint32_t masks_applied = 0u;
    uint32_t full_masked   = 0u;
    int rc = qwm_redact_apply_frame(reg, wid, cur_geom_epoch, now_ns,
                                    pixels, FRAME_W, FRAME_H,
                                    &masks_applied, &full_masked);

    if (dec == QWM_REDACT_DECISION_REJECT) {
        assert(rc == QWM_ERR_PRIVACY_STALE);
        assert(full_masked == 1u);
        for (uint32_t p = 0u; p < FRAME_N; p++) {
            assert(pixels[p] == QWM_REDACT_FILL_PIXEL);
        }
    } else if (dec == QWM_REDACT_DECISION_FULL_MASK) {
        assert(rc == QWM_OK);
        assert(full_masked == 1u);
        for (uint32_t p = 0u; p < FRAME_N; p++) {
            assert(pixels[p] == QWM_REDACT_FILL_PIXEL);
        }
    } else {
        assert(dec == QWM_REDACT_DECISION_ALLOW);
        assert(rc == QWM_OK);
        assert(full_masked == 0u);
        /* Universal check via nondet mask index & pixel coordinate */
        uint32_t mi = nondet_u32();
        __CPROVER_assume(mi < QWM_MAX_MASKS);
        const qwm_mask_entry_t *m = &reg->masks[mi];
        if (m->active != 0u && m->window_id == wid) {
            qwm_u32_rect_t clip;
            (void)qwm_geom_clip_rect(m->rect, FRAME_W, FRAME_H, &clip);
            if (clip.w > 0u && clip.h > 0u) {
                uint32_t px = nondet_u32();
                uint32_t py = nondet_u32();
                __CPROVER_assume(px >= clip.x && px < clip.x + clip.w);
                __CPROVER_assume(py >= clip.y && py < clip.y + clip.h);
                assert(pixels[py * FRAME_W + px] == QWM_REDACT_FILL_PIXEL);
            }
        }
    }
}

int main(void) {
    /* Part 1: Nondeterministic mask set/clear + expired / geom_epoch stale checks */
    qwm_redact_registry_t reg;
    qwm_redact_init(&reg);
    assert(reg.policy_epoch == 1u);
    assert(reg.mask_overflow == 0u);

    for (int step = 0; step < 4; step++) {
        uint8_t op = nondet_u8();
        __CPROVER_assume(op <= 1u);
        if (op == 0u) {
            uint32_t mask_id = nondet_u32();
            __CPROVER_assume(mask_id <= 3u);
            uint32_t wid = nondet_u32();
            __CPROVER_assume(wid <= 2u); /* 0 (invalid), 1, 2 */
            qwm_rect_t r;
            r.x = nondet_i32();
            r.y = nondet_i32();
            r.w = nondet_u32();
            r.h = nondet_u32();
            __CPROVER_assume(r.x >= -4 && r.x <= 6);
            __CPROVER_assume(r.y >= -4 && r.y <= 6);
            __CPROVER_assume(r.w <= 8u && r.h <= 8u);
            uint64_t gep = nondet_u64();
            __CPROVER_assume(gep <= 3u); /* 0 (wildcard), 1, 2, 3 */
            uint64_t exp = nondet_u64();
            __CPROVER_assume(exp <= 4u); /* 0 (no expiry), 1..4 */
            uint8_t fp_sel = nondet_u8();
            __CPROVER_assume(fp_sel <= 2u);
            qwm_redact_fail_policy_t fp = (fp_sel == 0u) ? QWM_FAIL_REJECT
                                        : (fp_sel == 1u) ? QWM_FAIL_FULL_MASK
                                                         : (qwm_redact_fail_policy_t)99;
            int rc = qwm_redact_set_mask(&reg, mask_id, wid, r, gep, exp, fp);
            if (wid == 0u || r.w == 0u || r.h == 0u ||
                (fp != QWM_FAIL_REJECT && fp != QWM_FAIL_FULL_MASK)) {
                assert(rc == QWM_ERR_INVAL);
            } else {
                assert(rc == QWM_OK);
            }
        } else {
            uint32_t wid = nondet_u32();
            __CPROVER_assume(wid <= 2u);
            int rc = qwm_redact_clear_window(&reg, wid);
            assert(rc == QWM_OK);
        }
    }

    uint32_t q_wid = (nondet_u8() & 1u) ? 1u : 2u;
    uint64_t q_gep = nondet_u64();
    __CPROVER_assume(q_gep <= 3u);
    uint64_t q_now = nondet_u64();
    __CPROVER_assume(q_now <= 5u);
    verify_evaluate_and_apply(&reg, q_wid, q_gep, q_now);

    /* Part 2: Mask table overflow fail-closed verification */
    qwm_redact_registry_t ov_reg;
    qwm_redact_init(&ov_reg);
    qwm_rect_t valid_rect = { 0, 0, 2u, 2u };

    for (uint32_t i = 0u; i < QWM_MAX_MASKS; i++) {
        int rc = qwm_redact_set_mask(&ov_reg, i + 1u, 1u, valid_rect,
                                     1u, 0u, QWM_FAIL_REJECT);
        assert(rc == QWM_OK);
        assert(ov_reg.mask_overflow == 0u);
    }

    /* 33rd distinct mask MUST overflow fail-closed */
    int ov_rc = qwm_redact_set_mask(&ov_reg, QWM_MAX_MASKS + 1u, 1u, valid_rect,
                                    1u, 0u, QWM_FAIL_REJECT);
    assert(ov_rc == QWM_ERR_NOMEM);
    assert(ov_reg.mask_overflow == 1u);

    /* Any subsequent evaluation/apply on ANY window/epoch/time MUST NOT ALLOW */
    uint32_t ov_wid = nondet_u32();
    uint64_t ov_gep = nondet_u64();
    uint64_t ov_now = nondet_u64();
    verify_evaluate_and_apply(&ov_reg, ov_wid, ov_gep, ov_now);

    /* Global clear resets overflow state */
    assert(qwm_redact_clear_window(&ov_reg, 0u) == QWM_OK);
    assert(ov_reg.mask_overflow == 0u);

    return 0;
}
