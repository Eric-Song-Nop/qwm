/*
 * fuzz/fuzz_state.c — libFuzzer stateful sequence target exercising:
 *   1. qwm_handle_table_t (ABA/UAF, refcount, channel isolation)
 *   2. qwm_idle_fsm_t     (zero-idle-wakeup & quiescence)
 *   3. qwm_input_router_t (MPX/fallback ownership & anti-cross-window)
 *   4. qwm_settle_fsm_t   (monotonic settle FSM & terminal immutability)
 *
 * Asserts ALL state invariants after every single operation step.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "qwm/qwm_types.h"
#include "core/qwm_core.h"

#define FUZZ_CHECK(cond)      \
    do {                      \
        if (!(cond)) {        \
            abort();          \
        }                     \
    } while (0)

#define MAX_STEPS       256u
#define HIST_CAP        16u
#define MAX_TIMEOUT_MS  600000u
#define NS_PER_MS       1000000ULL
#define MAX_TIMEOUT_NS  ((uint64_t)MAX_TIMEOUT_MS * NS_PER_MS)
/* Keep simulated monotonic clock safely below UINT64_MAX - MAX_TIMEOUT_NS */
#define CLOCK_SAFE_MAX  (UINT64_MAX - 2ULL * MAX_TIMEOUT_NS)

typedef struct fuzz_reader {
    const uint8_t *data;
    size_t         size;
    size_t         pos;
} fuzz_reader_t;

static int fr_has(const fuzz_reader_t *r) {
    return r->pos < r->size;
}

static uint8_t fr_u8(fuzz_reader_t *r) {
    return (r->pos < r->size) ? r->data[r->pos++] : 0u;
}

static uint32_t fr_u32(fuzz_reader_t *r) {
    uint32_t b0 = fr_u8(r);
    uint32_t b1 = fr_u8(r);
    uint32_t b2 = fr_u8(r);
    uint32_t b3 = fr_u8(r);
    return b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
}

typedef struct handle_ref {
    uint32_t idx;
    uint64_t gen;
    uint32_t valid;
} handle_ref_t;

static void check_handle_invariants(const qwm_handle_table_t *tbl, uint64_t prev_next_gen) {
    FUZZ_CHECK(tbl->next_generation >= 1u);
    FUZZ_CHECK(tbl->next_generation >= prev_next_gen);

    for (uint32_t i = 0u; i < QWM_MAX_HANDLES; i++) {
        const qwm_handle_slot_t *s = &tbl->slots[i];
        switch (s->state) {
            case QWM_HANDLE_UNUSED:
                FUZZ_CHECK(s->refcount == 0u);
                FUZZ_CHECK(s->generation == 0u);
                FUZZ_CHECK(s->buf_class == QWM_BUF_NONE);
                FUZZ_CHECK(s->owner_wid == 0u);
                FUZZ_CHECK(s->byte_size == 0u);
                break;
            case QWM_HANDLE_ALLOCATED:
            case QWM_HANDLE_RETIRED:
                FUZZ_CHECK(s->refcount == 0u);
                FUZZ_CHECK(s->generation > 0u && s->generation < tbl->next_generation);
                FUZZ_CHECK(s->buf_class == QWM_BUF_AGENT_REDACTED ||
                           s->buf_class == QWM_BUF_HUMAN_RAW);
                FUZZ_CHECK(s->byte_size > 0u);
                break;
            case QWM_HANDLE_MAPPED:
                FUZZ_CHECK(s->refcount >= 1u && s->refcount <= 1024u);
                FUZZ_CHECK(s->generation > 0u && s->generation < tbl->next_generation);
                FUZZ_CHECK(s->buf_class == QWM_BUF_AGENT_REDACTED ||
                           s->buf_class == QWM_BUF_HUMAN_RAW);
                FUZZ_CHECK(s->byte_size > 0u);
                break;
            default:
                abort();
        }

        /* All live slots have pairwise distinct non-zero generations */
        if (s->state != QWM_HANDLE_UNUSED) {
            for (uint32_t j = i + 1u; j < QWM_MAX_HANDLES; j++) {
                if (tbl->slots[j].state != QWM_HANDLE_UNUSED) {
                    FUZZ_CHECK(s->generation != tbl->slots[j].generation);
                }
            }
        }
    }
}

static void check_idle_invariants(const qwm_idle_fsm_t *idle) {
    int arm = qwm_idle_should_arm_timer(idle);
    int cap = qwm_idle_should_capture_on_damage(idle);
    int qui = qwm_idle_is_quiescent(idle);

    FUZZ_CHECK(arm == 0 || arm == 1);
    FUZZ_CHECK(cap == 0 || cap == 1);
    FUZZ_CHECK(qui == 0 || qui == 1);

    int no_clients = (idle->active_observers == 0u &&
                      idle->pending_settles == 0u &&
                      idle->takeover_active == 0u);
    if (no_clients) {
        FUZZ_CHECK(arm == 0);
        FUZZ_CHECK(cap == 0);
    } else {
        FUZZ_CHECK(cap == 1);
        FUZZ_CHECK(qui == 0);
    }

    FUZZ_CHECK(qui == (no_clients && idle->next_deadline_ns == 0u));
    if (idle->takeover_active != 0u) {
        FUZZ_CHECK(arm == 1 && cap == 1);
    }
    if (arm == 1) {
        FUZZ_CHECK(cap == 1);
    }
}

static void check_input_invariants(const qwm_input_router_t *router) {
    FUZZ_CHECK(router->mpx_supported == 0u || router->mpx_supported == 1u);

    for (uint32_t i = 0u; i < QWM_MAX_INPUT_SLOTS; i++) {
        const qwm_input_slot_t *s = &router->slots[i];
        if (s->in_use == 0u) {
            FUZZ_CHECK(s->bound_window_id == 0u);
            FUZZ_CHECK(s->focus_mode == QWM_FOCUS_UNKNOWN);
        } else {
            FUZZ_CHECK(s->in_use == 1u);
            FUZZ_CHECK(s->bound_window_id != 0u);
            FUZZ_CHECK(s->focus_mode == QWM_FOCUS_MPX ||
                       s->focus_mode == QWM_FOCUS_FALLBACK_SINGLE);
            if (s->focus_mode == QWM_FOCUS_MPX) {
                FUZZ_CHECK(router->mpx_supported == 1u);
                FUZZ_CHECK(s->device_id != 0u);
            }
            /* No two active slots may own the same non-zero device_id */
            if (s->device_id != 0u) {
                for (uint32_t j = i + 1u; j < QWM_MAX_INPUT_SLOTS; j++) {
                    if (router->slots[j].in_use != 0u) {
                        FUZZ_CHECK(router->slots[j].device_id != s->device_id);
                    }
                }
            }
        }
    }
}

static void check_settle_invariants(const qwm_settle_fsm_t *s) {
    uint64_t dl = qwm_settle_next_deadline_ns(s);

    switch (s->phase) {
        case QWM_SP_IDLE:
            FUZZ_CHECK(s->outcome == QWM_SETTLE_PENDING);
            FUZZ_CHECK(dl == 0u);
            break;

        case QWM_SP_ARMED:
            FUZZ_CHECK(s->outcome == QWM_SETTLE_PENDING);
            FUZZ_CHECK(s->window_id != 0u);
            FUZZ_CHECK(s->damage_count == 0u);
            FUZZ_CHECK(s->first_change_ns == 0u);
            FUZZ_CHECK(s->last_change_ns == 0u);
            FUZZ_CHECK(s->done_ns == 0u);
            FUZZ_CHECK(s->timeout_ns > 0u && s->timeout_ns <= MAX_TIMEOUT_NS);
            FUZZ_CHECK(s->quiet_window_ns <= s->timeout_ns);
            FUZZ_CHECK(s->start_ns <= UINT64_MAX - s->timeout_ns);
            FUZZ_CHECK(dl == s->start_ns + s->timeout_ns);
            break;

        case QWM_SP_QUIET_WAIT: {
            FUZZ_CHECK(s->outcome == QWM_SETTLE_PENDING);
            FUZZ_CHECK(s->window_id != 0u);
            FUZZ_CHECK(s->damage_count >= 1u);
            FUZZ_CHECK(s->quiet_window_ns > 0u);
            FUZZ_CHECK(s->quiet_window_ns <= s->timeout_ns);
            FUZZ_CHECK(s->first_change_ns >= s->start_ns);
            FUZZ_CHECK(s->last_change_ns >= s->first_change_ns);
            FUZZ_CHECK(s->done_ns == 0u);
            FUZZ_CHECK(s->start_ns <= UINT64_MAX - s->timeout_ns);
            FUZZ_CHECK(s->last_change_ns <= UINT64_MAX - s->quiet_window_ns);
            uint64_t abs_t = s->start_ns + s->timeout_ns;
            uint64_t qdone = s->last_change_ns + s->quiet_window_ns;
            FUZZ_CHECK(dl == ((qdone < abs_t) ? qdone : abs_t));
            break;
        }

        case QWM_SP_DONE:
            FUZZ_CHECK(s->outcome == QWM_SETTLE_OBSERVED_QUIET ||
                       s->outcome == QWM_SETTLE_NO_CHANGE ||
                       s->outcome == QWM_SETTLE_TIMEOUT ||
                       s->outcome == QWM_SETTLE_WINDOW_GONE);
            FUZZ_CHECK(dl == 0u);
            if (s->outcome == QWM_SETTLE_NO_CHANGE) {
                FUZZ_CHECK(s->damage_count == 0u);
                FUZZ_CHECK(s->done_ns >= s->start_ns + s->timeout_ns);
            } else if (s->outcome == QWM_SETTLE_OBSERVED_QUIET) {
                FUZZ_CHECK(s->damage_count >= 1u);
                FUZZ_CHECK(s->first_change_ns >= s->start_ns);
                FUZZ_CHECK(s->last_change_ns >= s->first_change_ns);
                FUZZ_CHECK(s->done_ns >= s->last_change_ns + s->quiet_window_ns);
                if (s->quiet_window_ns > 0u) {
                    FUZZ_CHECK(s->last_change_ns + s->quiet_window_ns <= s->start_ns + s->timeout_ns);
                }
            } else if (s->outcome == QWM_SETTLE_TIMEOUT) {
                FUZZ_CHECK(s->damage_count >= 1u);
                FUZZ_CHECK(s->done_ns >= s->start_ns + s->timeout_ns);
            }
            break;

        default:
            abort();
    }
}

static void check_all_invariants(const qwm_handle_table_t *tbl,
                                 uint64_t prev_next_gen,
                                 const qwm_idle_fsm_t *idle,
                                 const qwm_input_router_t *router,
                                 const qwm_settle_fsm_t *settle) {
    check_handle_invariants(tbl, prev_next_gen);
    check_idle_invariants(idle);
    check_input_invariants(router);
    check_settle_invariants(settle);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    fuzz_reader_t r = { data, size, 0u };

    qwm_handle_table_t tbl;
    qwm_idle_fsm_t     idle;
    qwm_input_router_t router;
    qwm_settle_fsm_t   settle;

    qwm_handles_init(&tbl);
    qwm_idle_init(&idle);
    qwm_input_router_init(&router, fr_u8(&r) & 1u);
    memset(&settle, 0, sizeof(settle));

    uint64_t prev_next_gen = tbl.next_generation;
    uint64_t clock_ns = ((uint64_t)fr_u32(&r)) * 1000ULL;

    handle_ref_t live_hist[HIST_CAP];
    handle_ref_t freed_hist[HIST_CAP];
    memset(live_hist, 0, sizeof(live_hist));
    memset(freed_hist, 0, sizeof(freed_hist));
    uint32_t live_cursor  = 0u;
    uint32_t freed_cursor = 0u;

    check_all_invariants(&tbl, prev_next_gen, &idle, &router, &settle);

    for (uint32_t step = 0u; step < MAX_STEPS && fr_has(&r); step++) {
        uint8_t op = fr_u8(&r) % 16u;

        switch (op) {
            /* 0: Handle alloc */
            case 0u: {
                qwm_buf_class_t cls = (qwm_buf_class_t)(fr_u8(&r) % 4u);
                uint32_t wid        = (uint32_t)(fr_u8(&r) % 8u);
                uint64_t bsize      = (uint64_t)fr_u32(&r);
                uint32_t idx = 999u;
                uint64_t gen = 999u;
                int rc = qwm_handle_alloc(&tbl, cls, wid, bsize, &idx, &gen);
                FUZZ_CHECK(rc == QWM_OK || rc == QWM_ERR_INVAL || rc == QWM_ERR_NOMEM);
                if (rc == QWM_OK) {
                    FUZZ_CHECK(idx < QWM_MAX_HANDLES && gen > 0u);
                    FUZZ_CHECK(tbl.slots[idx].state == QWM_HANDLE_ALLOCATED);
                    FUZZ_CHECK(tbl.slots[idx].generation == gen);
                    live_hist[live_cursor % HIST_CAP] = (handle_ref_t){ idx, gen, 1u };
                    live_cursor++;
                } else {
                    FUZZ_CHECK(idx == 0u && gen == 0u);
                }
                break;
            }

            /* 1: Handle map (live, freed/stale ABA, or arbitrary) */
            case 1u: {
                uint8_t src = fr_u8(&r) % 3u;
                uint32_t idx = 0u;
                uint64_t gen = 0u;
                int is_known_freed = 0;
                if (src == 0u) {
                    handle_ref_t ref = live_hist[fr_u8(&r) % HIST_CAP];
                    idx = ref.idx;
                    gen = ref.gen;
                } else if (src == 1u) {
                    handle_ref_t ref = freed_hist[fr_u8(&r) % HIST_CAP];
                    idx = ref.idx;
                    gen = ref.gen;
                    is_known_freed = (ref.valid != 0u);
                } else {
                    idx = fr_u8(&r) % (QWM_MAX_HANDLES + 4u);
                    gen = (uint64_t)fr_u8(&r);
                }
                qwm_channel_role_t role = (qwm_channel_role_t)(fr_u8(&r) % 5u);

                qwm_handle_state_t pre_state = (idx < QWM_MAX_HANDLES) ? tbl.slots[idx].state : QWM_HANDLE_UNUSED;
                qwm_buf_class_t    pre_cls   = (idx < QWM_MAX_HANDLES) ? tbl.slots[idx].buf_class : QWM_BUF_NONE;
                uint64_t           pre_gen   = (idx < QWM_MAX_HANDLES) ? tbl.slots[idx].generation : 0u;
                uint32_t           pre_rc    = (idx < QWM_MAX_HANDLES) ? tbl.slots[idx].refcount : 0u;

                int rc = qwm_handle_map(&tbl, idx, gen, role);
                FUZZ_CHECK(rc == QWM_OK || rc == QWM_ERR_INVAL ||
                           rc == QWM_ERR_EPERM || rc == QWM_ERR_BUSY);

                /* ABA / UAF invariant: stale freed generation NEVER maps */
                if (is_known_freed) {
                    FUZZ_CHECK(rc != QWM_OK);
                }
                /* Channel isolation invariant: Agent NEVER maps HUMAN_RAW */
                if (idx < QWM_MAX_HANDLES && gen != 0u && pre_gen == gen &&
                    role == QWM_CHAN_AGENT && pre_cls == QWM_BUF_HUMAN_RAW) {
                    FUZZ_CHECK(rc == QWM_ERR_EPERM);
                }
                /* Retired handle NEVER re-maps */
                if (idx < QWM_MAX_HANDLES && gen != 0u && pre_gen == gen &&
                    pre_state == QWM_HANDLE_RETIRED) {
                    FUZZ_CHECK(rc != QWM_OK);
                }
                if (rc == QWM_OK) {
                    FUZZ_CHECK(tbl.slots[idx].state == QWM_HANDLE_MAPPED);
                    FUZZ_CHECK(tbl.slots[idx].refcount == pre_rc + 1u);
                }
                break;
            }

            /* 2: Handle unmap */
            case 2u: {
                uint8_t src = fr_u8(&r) % 3u;
                uint32_t idx = 0u;
                uint64_t gen = 0u;
                int is_known_freed = 0;
                if (src == 0u) {
                    handle_ref_t ref = live_hist[fr_u8(&r) % HIST_CAP];
                    idx = ref.idx;
                    gen = ref.gen;
                } else if (src == 1u) {
                    handle_ref_t ref = freed_hist[fr_u8(&r) % HIST_CAP];
                    idx = ref.idx;
                    gen = ref.gen;
                    is_known_freed = (ref.valid != 0u);
                } else {
                    idx = fr_u8(&r) % (QWM_MAX_HANDLES + 4u);
                    gen = (uint64_t)fr_u8(&r);
                }

                uint32_t pre_rc = (idx < QWM_MAX_HANDLES) ? tbl.slots[idx].refcount : 0u;
                int rc = qwm_handle_unmap(&tbl, idx, gen);
                FUZZ_CHECK(rc == QWM_OK || rc == QWM_ERR_INVAL);
                if (is_known_freed) {
                    FUZZ_CHECK(rc != QWM_OK);
                }
                if (rc == QWM_OK) {
                    FUZZ_CHECK(tbl.slots[idx].refcount == pre_rc - 1u);
                    if (tbl.slots[idx].refcount == 0u) {
                        FUZZ_CHECK(tbl.slots[idx].state == QWM_HANDLE_RETIRED);
                    } else {
                        FUZZ_CHECK(tbl.slots[idx].state == QWM_HANDLE_MAPPED);
                    }
                }
                break;
            }

            /* 3: Handle free */
            case 3u: {
                uint8_t src = fr_u8(&r) % 3u;
                uint32_t idx = 0u;
                uint64_t gen = 0u;
                int is_known_freed = 0;
                if (src == 0u) {
                    handle_ref_t ref = live_hist[fr_u8(&r) % HIST_CAP];
                    idx = ref.idx;
                    gen = ref.gen;
                } else if (src == 1u) {
                    handle_ref_t ref = freed_hist[fr_u8(&r) % HIST_CAP];
                    idx = ref.idx;
                    gen = ref.gen;
                    is_known_freed = (ref.valid != 0u);
                } else {
                    idx = fr_u8(&r) % (QWM_MAX_HANDLES + 4u);
                    gen = (uint64_t)fr_u8(&r);
                }

                qwm_handle_state_t pre_state = (idx < QWM_MAX_HANDLES) ? tbl.slots[idx].state : QWM_HANDLE_UNUSED;
                uint64_t           pre_gen   = (idx < QWM_MAX_HANDLES) ? tbl.slots[idx].generation : 0u;

                int rc = qwm_handle_free(&tbl, idx, gen);
                FUZZ_CHECK(rc == QWM_OK || rc == QWM_ERR_INVAL || rc == QWM_ERR_BUSY);
                if (is_known_freed) {
                    FUZZ_CHECK(rc != QWM_OK);
                }
                if (idx < QWM_MAX_HANDLES && gen != 0u && pre_gen == gen &&
                    pre_state == QWM_HANDLE_MAPPED) {
                    FUZZ_CHECK(rc == QWM_ERR_BUSY);
                }
                if (rc == QWM_OK) {
                    FUZZ_CHECK(tbl.slots[idx].state == QWM_HANDLE_UNUSED);
                    freed_hist[freed_cursor % HIST_CAP] = (handle_ref_t){ idx, gen, 1u };
                    freed_cursor++;
                }
                break;
            }

            /* 4: Handle table re-init */
            case 4u: {
                qwm_handles_init(&tbl);
                prev_next_gen = tbl.next_generation;
                memset(live_hist, 0, sizeof(live_hist));
                memset(freed_hist, 0, sizeof(freed_hist));
                break;
            }

            /* 5: Idle FSM update */
            case 5u: {
                idle.active_observers = (uint32_t)(fr_u8(&r) % 4u);
                idle.pending_settles  = (uint32_t)(fr_u8(&r) % 4u);
                idle.takeover_active  = (uint32_t)(fr_u8(&r) % 2u);
                idle.next_deadline_ns = (fr_u8(&r) & 1u) ? (uint64_t)fr_u32(&r) : 0u;
                break;
            }

            /* 6: Idle FSM init */
            case 6u: {
                qwm_idle_init(&idle);
                FUZZ_CHECK(qwm_idle_is_quiescent(&idle) == 1);
                break;
            }

            /* 7: Input router re-init */
            case 7u: {
                uint32_t mpx = (uint32_t)(fr_u8(&r) % 3u);
                qwm_input_router_init(&router, mpx);
                break;
            }

            /* 8: Input router bind_slot */
            case 8u: {
                uint32_t slot_id = fr_u8(&r) % (QWM_MAX_INPUT_SLOTS + 2u);
                uint32_t dev_id  = fr_u8(&r) % 8u;
                uint32_t wid     = fr_u8(&r) % 6u;
                qwm_focus_mode_t mode = (qwm_focus_mode_t)(fr_u8(&r) % 4u);

                /* Check if another active slot already owns this non-zero device_id */
                int dup_dev = 0;
                if (slot_id < QWM_MAX_INPUT_SLOTS && wid != 0u && dev_id != 0u &&
                    (mode == QWM_FOCUS_MPX || mode == QWM_FOCUS_FALLBACK_SINGLE)) {
                    for (uint32_t i = 0u; i < QWM_MAX_INPUT_SLOTS; i++) {
                        if (i != slot_id && router.slots[i].in_use != 0u &&
                            router.slots[i].device_id == dev_id) {
                            dup_dev = 1;
                            break;
                        }
                    }
                }

                int rc = qwm_input_bind_slot(&router, slot_id, dev_id, wid, mode);
                FUZZ_CHECK(rc == QWM_OK || rc == QWM_ERR_INVAL || rc == QWM_ERR_BUSY);
                if (dup_dev) {
                    FUZZ_CHECK(rc == QWM_ERR_BUSY);
                }
                if (rc == QWM_OK) {
                    FUZZ_CHECK(router.slots[slot_id].in_use == 1u);
                    FUZZ_CHECK(router.slots[slot_id].bound_window_id == wid);
                    FUZZ_CHECK(router.slots[slot_id].device_id == dev_id);
                }
                break;
            }

            /* 9: Input router route */
            case 9u: {
                uint32_t slot_id = fr_u8(&r) % (QWM_MAX_INPUT_SLOTS + 2u);
                uint32_t target_wid = fr_u8(&r) % 6u;
                uint32_t out_dev = 999u;
                qwm_focus_mode_t out_mode = (qwm_focus_mode_t)99;
                uint64_t pre_mpx = router.mpx_dispatches;
                uint64_t pre_fb  = router.single_focus_fallbacks;

                int rc = qwm_input_route(&router, slot_id, target_wid, &out_dev, &out_mode);
                FUZZ_CHECK(rc == QWM_OK || rc == QWM_ERR_INVAL || rc == QWM_ERR_EPERM);

                if (slot_id < QWM_MAX_INPUT_SLOTS && target_wid != 0u &&
                    router.slots[slot_id].in_use != 0u &&
                    router.slots[slot_id].bound_window_id != target_wid) {
                    /* Strict anti-cross-window guarantee */
                    FUZZ_CHECK(rc == QWM_ERR_EPERM);
                    FUZZ_CHECK(out_dev == 0u && out_mode == QWM_FOCUS_UNKNOWN);
                    FUZZ_CHECK(router.mpx_dispatches == pre_mpx &&
                               router.single_focus_fallbacks == pre_fb);
                } else if (rc == QWM_OK) {
                    FUZZ_CHECK(slot_id < QWM_MAX_INPUT_SLOTS);
                    FUZZ_CHECK(router.slots[slot_id].in_use == 1u);
                    FUZZ_CHECK(router.slots[slot_id].bound_window_id == target_wid);
                    FUZZ_CHECK(out_dev == router.slots[slot_id].device_id);
                    FUZZ_CHECK(out_mode == router.slots[slot_id].focus_mode);
                    if (out_mode == QWM_FOCUS_MPX) {
                        FUZZ_CHECK(router.mpx_dispatches == pre_mpx + 1u);
                        FUZZ_CHECK(router.single_focus_fallbacks == pre_fb);
                    } else {
                        FUZZ_CHECK(router.mpx_dispatches == pre_mpx);
                        FUZZ_CHECK(router.single_focus_fallbacks == pre_fb + 1u);
                    }
                } else {
                    FUZZ_CHECK(out_dev == 0u && out_mode == QWM_FOCUS_UNKNOWN);
                    FUZZ_CHECK(router.mpx_dispatches == pre_mpx &&
                               router.single_focus_fallbacks == pre_fb);
                }
                break;
            }

            /* 10: Input router release_window */
            case 10u: {
                uint32_t wid = fr_u8(&r) % 6u;
                qwm_input_release_window(&router, wid);
                for (uint32_t i = 0u; i < QWM_MAX_INPUT_SLOTS; i++) {
                    if (router.slots[i].in_use != 0u) {
                        FUZZ_CHECK(router.slots[i].bound_window_id != wid);
                    }
                }
                break;
            }

            /* 11: Settle FSM arm (valid and invalid boundary args) */
            case 11u: {
                uint8_t variant = fr_u8(&r) % 6u;
                uint32_t wid = (variant == 4u) ? 0u : ((fr_u8(&r) % 4u) + 1u);
                uint32_t timeout_ms = (variant == 5u)
                                      ? (MAX_TIMEOUT_MS + 1u)
                                      : ((uint32_t)(fr_u8(&r)) * 10u);
                uint32_t quiet_ms = (uint32_t)(fr_u8(&r)) * 10u;
                uint64_t arm_now = (variant == 3u) ? (UINT64_MAX - 100ULL) : clock_ns;

                qwm_settle_fsm_t snap = settle;
                int rc = qwm_settle_arm(&settle, wid, arm_now, quiet_ms, timeout_ms);
                FUZZ_CHECK(rc == QWM_OK || rc == QWM_ERR_INVAL);
                if (rc == QWM_OK) {
                    FUZZ_CHECK(settle.phase == QWM_SP_ARMED);
                    FUZZ_CHECK(settle.outcome == QWM_SETTLE_PENDING);
                    FUZZ_CHECK(settle.damage_count == 0u);
                    FUZZ_CHECK(settle.window_id == wid);
                } else {
                    /* Failed arm must not corrupt existing FSM state */
                    FUZZ_CHECK(memcmp(&settle, &snap, sizeof(settle)) == 0);
                }
                break;
            }

            /* 12: Settle FSM on_damage */
            case 12u: {
                uint32_t wid = (fr_u8(&r) & 1u) ? settle.window_id : ((fr_u8(&r) % 4u) + 1u);
                uint8_t mode = fr_u8(&r) % 4u;
                uint64_t ts = clock_ns;
                if (mode == 0u && settle.phase == QWM_SP_ARMED && settle.start_ns > 0u) {
                    /* Exercise clamping branch now_ns < start_ns */
                    ts = settle.start_ns - 1u;
                } else {
                    uint64_t delta = ((uint64_t)fr_u8(&r)) * 5ULL * NS_PER_MS;
                    if (clock_ns <= CLOCK_SAFE_MAX - delta) {
                        clock_ns += delta;
                    }
                    ts = clock_ns;
                }

                qwm_settle_fsm_t snap = settle;
                FUZZ_CHECK(qwm_settle_on_damage(&settle, wid, ts) == QWM_OK);
                if (snap.phase == QWM_SP_DONE || snap.phase == QWM_SP_IDLE) {
                    FUZZ_CHECK(memcmp(&settle, &snap, sizeof(settle)) == 0);
                }
                break;
            }

            /* 13: Settle FSM on_tick */
            case 13u: {
                uint8_t mode = fr_u8(&r) % 4u;
                uint64_t dl = qwm_settle_next_deadline_ns(&settle);
                if (mode == 0u && dl > 0u && dl >= clock_ns && dl <= CLOCK_SAFE_MAX) {
                    /* Jump straight to exact deadline */
                    clock_ns = dl;
                } else if (mode == 1u && dl > 1u && (dl - 1u) >= clock_ns && dl <= CLOCK_SAFE_MAX) {
                    /* Jump to 1 ns before deadline */
                    clock_ns = dl - 1u;
                } else {
                    uint64_t delta = ((uint64_t)fr_u8(&r)) * 20ULL * NS_PER_MS;
                    if (clock_ns <= CLOCK_SAFE_MAX - delta) {
                        clock_ns += delta;
                    }
                }

                qwm_settle_fsm_t snap = settle;
                FUZZ_CHECK(qwm_settle_on_tick(&settle, clock_ns) == QWM_OK);
                if (snap.phase == QWM_SP_DONE || snap.phase == QWM_SP_IDLE) {
                    FUZZ_CHECK(memcmp(&settle, &snap, sizeof(settle)) == 0);
                }
                break;
            }

            /* 14: Settle FSM on_window_gone */
            case 14u: {
                uint32_t wid = (fr_u8(&r) & 1u) ? settle.window_id : ((fr_u8(&r) % 4u) + 1u);
                qwm_settle_fsm_t snap = settle;
                FUZZ_CHECK(qwm_settle_on_window_gone(&settle, wid, clock_ns) == QWM_OK);
                if (snap.phase == QWM_SP_DONE || snap.phase == QWM_SP_IDLE) {
                    FUZZ_CHECK(memcmp(&settle, &snap, sizeof(settle)) == 0);
                } else if (wid == snap.window_id) {
                    FUZZ_CHECK(settle.phase == QWM_SP_DONE);
                    FUZZ_CHECK(settle.outcome == QWM_SETTLE_WINDOW_GONE);
                } else {
                    FUZZ_CHECK(memcmp(&settle, &snap, sizeof(settle)) == 0);
                }
                break;
            }

            /* 15: Cross-FSM sync between settle_fsm and idle_fsm */
            default: {
                uint64_t dl = qwm_settle_next_deadline_ns(&settle);
                idle.pending_settles  = (dl > 0u) ? 1u : 0u;
                idle.next_deadline_ns = dl;
                if (dl > 0u) {
                    FUZZ_CHECK(qwm_idle_should_arm_timer(&idle) == 1);
                    FUZZ_CHECK(qwm_idle_should_capture_on_damage(&idle) == 1);
                    FUZZ_CHECK(qwm_idle_is_quiescent(&idle) == 0);
                }
                break;
            }
        }

        /* Assert EVERY invariant on ALL 4 state machines after EVERY step */
        check_all_invariants(&tbl, prev_next_gen, &idle, &router, &settle);
        prev_next_gen = tbl.next_generation;
    }

    return 0;
}
