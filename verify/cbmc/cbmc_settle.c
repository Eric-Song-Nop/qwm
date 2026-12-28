/*
 * verify/cbmc/cbmc_settle.c — Bounded Model Check of act_and_wait_settle FSM
 *
 * Verifies production qwm_settle_arm / qwm_settle_on_damage /
 * qwm_settle_on_window_gone / qwm_settle_on_tick / qwm_settle_next_deadline_ns
 * (src/core/qwm_state.c):
 *   1. Monotonic time progression (start_ns <= first_change_ns <= last_change_ns <= done_ns).
 *   2. NO_CHANGE only when damage_count == 0.
 *   3. TIMEOUT only when damage_count > 0.
 *   4. OBSERVED_QUIET only when damage_count > 0 && (done_ns - last_change_ns >= quiet_window_ns).
 *   5. WINDOW_GONE immediately terminates settle.
 *   6. next_deadline_ns == 0 once DONE, and DONE is an absorbing terminal state.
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

int main(void) {
    qwm_settle_fsm_t fsm;
    uint32_t target_wid = nondet_u32();
    uint64_t start_ns   = nondet_u64();
    uint32_t quiet_ms   = nondet_u32();
    uint32_t timeout_ms = nondet_u32();

    /* Keep symbolic time domain compact in top bits so 64-bit arithmetic stays fast
     * while covering invalid args, 0ms quiet window, full ms-to-ns scaling, and
     * arbitrary monotonic deltas. */
    __CPROVER_assume(target_wid <= 4u);
    __CPROVER_assume(start_ns <= 1000000000ULL);
    __CPROVER_assume(quiet_ms <= 255u);
    __CPROVER_assume(timeout_ms <= 255u || timeout_ms == 600001u);

    int arm_rc = qwm_settle_arm(&fsm, target_wid, start_ns, quiet_ms, timeout_ms);
    if (arm_rc != QWM_OK) {
        assert(arm_rc == QWM_ERR_INVAL);
        assert(target_wid == 0u || timeout_ms == 0u || timeout_ms > 600000u ||
               quiet_ms > timeout_ms);
        return 0;
    }

    assert(target_wid != 0u);
    assert(timeout_ms >= 1u && timeout_ms <= 600000u);
    assert(quiet_ms <= timeout_ms);
    assert(fsm.phase == QWM_SP_ARMED);
    assert(fsm.outcome == QWM_SETTLE_PENDING);
    assert(fsm.damage_count == 0u);
    assert(qwm_settle_next_deadline_ns(&fsm) == fsm.start_ns + fsm.timeout_ns);

    uint64_t now_ns = start_ns;

    for (int step = 0; step < CBMC_STEPS; step++) {
        uint64_t dt = nondet_u64();
        __CPROVER_assume(dt <= 300000000ULL); /* 0 .. 300ms per step (> max 255ms timeout) */
        uint64_t prev_now = now_ns;
        now_ns += dt;
        assert(now_ns >= prev_now);

        qwm_settle_phase_t prev_phase     = fsm.phase;
        qwm_settle_outcome_t prev_outcome = fsm.outcome;
        uint64_t prev_done                = fsm.done_ns;
        uint64_t prev_last                = fsm.last_change_ns;
        uint32_t prev_dmg                 = fsm.damage_count;

        uint8_t op = nondet_u8();
        __CPROVER_assume(op <= 2u);
        uint32_t ev_wid = (nondet_u8() & 1u) ? target_wid : (target_wid + 1u);

        if (op == 0u) {
            int rc = qwm_settle_on_damage(&fsm, ev_wid, now_ns);
            assert(rc == QWM_OK);
        } else if (op == 1u) {
            int rc = qwm_settle_on_tick(&fsm, now_ns);
            assert(rc == QWM_OK);
        } else {
            int rc = qwm_settle_on_window_gone(&fsm, ev_wid, now_ns);
            assert(rc == QWM_OK);
            if ((prev_phase == QWM_SP_ARMED || prev_phase == QWM_SP_QUIET_WAIT) &&
                ev_wid == target_wid) {
                /* WINDOW_GONE immediately ends settle */
                assert(fsm.phase == QWM_SP_DONE);
                assert(fsm.outcome == QWM_SETTLE_WINDOW_GONE);
                assert(fsm.done_ns == now_ns);
                assert(qwm_settle_next_deadline_ns(&fsm) == 0u);
            }
        }

        /* Monotonic damage count and terminal state stability */
        assert(fsm.damage_count >= prev_dmg);
        if (prev_phase == QWM_SP_DONE) {
            assert(fsm.phase == QWM_SP_DONE);
            assert(fsm.outcome == prev_outcome);
            assert(fsm.done_ns == prev_done);
        }

        /* Monotonic timestamp progression */
        if (fsm.damage_count > 0u) {
            assert(fsm.first_change_ns >= fsm.start_ns);
            assert(fsm.last_change_ns >= fsm.first_change_ns);
            assert(fsm.last_change_ns <= now_ns);
            if (prev_dmg > 0u) {
                assert(fsm.last_change_ns >= prev_last);
            }
        }

        uint64_t deadline = qwm_settle_next_deadline_ns(&fsm);

        if (fsm.phase == QWM_SP_ARMED) {
            assert(fsm.outcome == QWM_SETTLE_PENDING);
            assert(fsm.damage_count == 0u);
            assert(deadline == fsm.start_ns + fsm.timeout_ns);
            assert(deadline > 0u);
        } else if (fsm.phase == QWM_SP_QUIET_WAIT) {
            assert(fsm.outcome == QWM_SETTLE_PENDING);
            assert(fsm.damage_count > 0u);
            assert(deadline > 0u);
            assert(deadline <= fsm.start_ns + fsm.timeout_ns);
            assert(deadline <= fsm.last_change_ns + fsm.quiet_window_ns);
        } else if (fsm.phase == QWM_SP_DONE) {
            /* next_deadline_ns == 0 once DONE */
            assert(deadline == 0u);
            assert(fsm.done_ns >= fsm.start_ns);
            assert(fsm.done_ns <= now_ns);

            if (fsm.outcome == QWM_SETTLE_NO_CHANGE) {
                assert(fsm.damage_count == 0u);
                assert(fsm.done_ns >= fsm.start_ns + fsm.timeout_ns);
            } else if (fsm.outcome == QWM_SETTLE_TIMEOUT) {
                assert(fsm.damage_count > 0u);
                assert(fsm.done_ns >= fsm.start_ns + fsm.timeout_ns);
                assert(fsm.done_ns >= fsm.last_change_ns);
            } else if (fsm.outcome == QWM_SETTLE_OBSERVED_QUIET) {
                assert(fsm.damage_count > 0u);
                assert(fsm.done_ns >= fsm.last_change_ns);
                assert(fsm.done_ns - fsm.last_change_ns >= fsm.quiet_window_ns);
            } else if (fsm.outcome == QWM_SETTLE_WINDOW_GONE) {
                if (fsm.damage_count > 0u) {
                    assert(fsm.done_ns >= fsm.last_change_ns);
                }
            } else {
                assert(0); /* DONE cannot have PENDING or unknown outcome */
            }
        } else {
            assert(0);
        }
    }

    return 0;
}
