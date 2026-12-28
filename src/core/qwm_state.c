/*
 * src/core/qwm_state.c — Pure C17 verified state machines:
 *   1. Handle lifecycle (ABA/UAF + channel isolation)
 *   2. Observer & zero-idle-wakeup FSM
 *   3. Multi-device XI2/MPX input ownership & fallback router
 *   4. act_and_wait_settle monotonic FSM
 */
#include "core/qwm_core.h"

#define QWM_NS_PER_MS 1000000ULL

/* =========================================================================
 * 1. Handle Lifecycle FSM
 * ========================================================================= */

/*@
  requires \valid(tbl);
  assigns *tbl;
  ensures tbl->next_generation == 1u;
  ensures \forall uint32_t i; 0 <= i < QWM_MAX_HANDLES ==>
      (tbl->slots[i].state == QWM_HANDLE_UNUSED &&
       tbl->slots[i].refcount == 0u &&
       tbl->slots[i].generation == 0u);
*/
void qwm_handles_init(qwm_handle_table_t *tbl) {
    tbl->next_generation = 1u;
    /*@
      loop invariant 0 <= i <= QWM_MAX_HANDLES;
      loop invariant \forall uint32_t k; 0 <= k < i ==>
          (tbl->slots[k].state == QWM_HANDLE_UNUSED &&
           tbl->slots[k].refcount == 0u &&
           tbl->slots[k].generation == 0u);
      loop assigns i, tbl->slots[0 .. QWM_MAX_HANDLES - 1];
      loop variant QWM_MAX_HANDLES - i;
    */
    for (uint32_t i = 0u; i < QWM_MAX_HANDLES; i++) {
        tbl->slots[i].state = QWM_HANDLE_UNUSED;
        tbl->slots[i].buf_class = QWM_BUF_NONE;
        tbl->slots[i].refcount = 0u;
        tbl->slots[i].owner_wid = 0u;
        tbl->slots[i].generation = 0u;
        tbl->slots[i].byte_size = 0u;
    }
}

/*@
  requires \valid(tbl) && \valid(out_idx) && \valid(out_gen);
  requires \separated(tbl, out_idx, out_gen);
  assigns *tbl, *out_idx, *out_gen;
  ensures \result == QWM_OK || \result == QWM_ERR_INVAL || \result == QWM_ERR_NOMEM;
  ensures \result == QWM_OK ==>
      (*out_idx < QWM_MAX_HANDLES &&
       tbl->slots[*out_idx].state == QWM_HANDLE_ALLOCATED &&
       tbl->slots[*out_idx].refcount == 0u &&
       tbl->slots[*out_idx].generation == *out_gen);
*/
int qwm_handle_alloc(qwm_handle_table_t *tbl,
                     qwm_buf_class_t cls,
                     uint32_t wid,
                     uint64_t byte_size,
                     uint32_t *out_idx,
                     uint64_t *out_gen) {
    *out_idx = 0u;
    *out_gen = 0u;
    if ((cls != QWM_BUF_AGENT_REDACTED && cls != QWM_BUF_HUMAN_RAW) || byte_size == 0u) {
        return QWM_ERR_INVAL;
    }
    if (tbl->next_generation == UINT64_MAX) {
        return QWM_ERR_NOMEM;
    }

    /*@
      loop invariant 0 <= i <= QWM_MAX_HANDLES;
      loop assigns i;
      loop variant QWM_MAX_HANDLES - i;
    */
    for (uint32_t i = 0u; i < QWM_MAX_HANDLES; i++) {
        if (tbl->slots[i].state == QWM_HANDLE_UNUSED) {
            uint64_t gen = tbl->next_generation;
            tbl->next_generation += 1u;
            tbl->slots[i].state = QWM_HANDLE_ALLOCATED;
            tbl->slots[i].buf_class = cls;
            tbl->slots[i].refcount = 0u;
            tbl->slots[i].owner_wid = wid;
            tbl->slots[i].generation = gen;
            tbl->slots[i].byte_size = byte_size;
            *out_idx = i;
            *out_gen = gen;
            return QWM_OK;
        }
    }
    return QWM_ERR_NOMEM;
}

/*@
  requires \valid(tbl);
  assigns tbl->slots[0 .. QWM_MAX_HANDLES - 1];
  ensures \result == QWM_OK || \result == QWM_ERR_INVAL || \result == QWM_ERR_EPERM || \result == QWM_ERR_BUSY;
  ensures (idx < QWM_MAX_HANDLES && role == QWM_CHAN_AGENT &&
           tbl->slots[idx].buf_class == QWM_BUF_HUMAN_RAW) ==> \result != QWM_OK;
*/
int qwm_handle_map(qwm_handle_table_t *tbl,
                   uint32_t idx,
                   uint64_t gen,
                   qwm_channel_role_t role) {
    if (idx >= QWM_MAX_HANDLES || gen == 0u) {
        return QWM_ERR_INVAL;
    }
    qwm_handle_slot_t *s = &tbl->slots[idx];
    if (s->generation != gen) {
        return QWM_ERR_INVAL;
    }
    if (role == QWM_CHAN_AGENT && s->buf_class == QWM_BUF_HUMAN_RAW) {
        return QWM_ERR_EPERM;
    }
    if (role != QWM_CHAN_AGENT && role != QWM_CHAN_HUMAN && role != QWM_CHAN_POLICY) {
        return QWM_ERR_EPERM;
    }
    if (s->state != QWM_HANDLE_ALLOCATED && s->state != QWM_HANDLE_MAPPED) {
        return QWM_ERR_BUSY;
    }
    if (s->refcount >= 1024u) {
        return QWM_ERR_BUSY;
    }
    s->refcount += 1u;
    s->state = QWM_HANDLE_MAPPED;
    return QWM_OK;
}

/*@
  requires \valid(tbl);
  assigns tbl->slots[0 .. QWM_MAX_HANDLES - 1];
  ensures \result == QWM_OK || \result == QWM_ERR_INVAL;
*/
int qwm_handle_unmap(qwm_handle_table_t *tbl, uint32_t idx, uint64_t gen) {
    if (idx >= QWM_MAX_HANDLES || gen == 0u) {
        return QWM_ERR_INVAL;
    }
    qwm_handle_slot_t *s = &tbl->slots[idx];
    if (s->generation != gen || s->state != QWM_HANDLE_MAPPED || s->refcount == 0u) {
        return QWM_ERR_INVAL;
    }
    s->refcount -= 1u;
    if (s->refcount == 0u) {
        s->state = QWM_HANDLE_RETIRED;
    }
    return QWM_OK;
}

/*@
  requires \valid(tbl);
  assigns tbl->slots[0 .. QWM_MAX_HANDLES - 1];
  ensures \result == QWM_OK || \result == QWM_ERR_INVAL || \result == QWM_ERR_BUSY;
  ensures (\result == QWM_OK && idx < QWM_MAX_HANDLES) ==>
      (tbl->slots[idx].state == QWM_HANDLE_UNUSED && tbl->slots[idx].refcount == 0u);
*/
int qwm_handle_free(qwm_handle_table_t *tbl, uint32_t idx, uint64_t gen) {
    if (idx >= QWM_MAX_HANDLES || gen == 0u) {
        return QWM_ERR_INVAL;
    }
    qwm_handle_slot_t *s = &tbl->slots[idx];
    if (s->generation != gen) {
        return QWM_ERR_INVAL;
    }
    if (s->state == QWM_HANDLE_MAPPED || s->refcount != 0u) {
        return QWM_ERR_BUSY;
    }
    if (s->state != QWM_HANDLE_ALLOCATED && s->state != QWM_HANDLE_RETIRED) {
        return QWM_ERR_INVAL;
    }
    s->state = QWM_HANDLE_UNUSED;
    s->buf_class = QWM_BUF_NONE;
    s->owner_wid = 0u;
    s->generation = 0u;
    s->byte_size = 0u;
    return QWM_OK;
}

/* =========================================================================
 * 2. Observer & Zero-Idle-Wakeup FSM
 * ========================================================================= */

/*@
  requires \valid(fsm);
  assigns *fsm;
  ensures fsm->active_observers == 0u && fsm->pending_settles == 0u &&
          fsm->takeover_active == 0u && fsm->next_deadline_ns == 0u;
*/
void qwm_idle_init(qwm_idle_fsm_t *fsm) {
    fsm->active_observers = 0u;
    fsm->pending_settles = 0u;
    fsm->takeover_active = 0u;
    fsm->next_deadline_ns = 0u;
}

/*@
  requires \valid_read(fsm);
  assigns \nothing;
  ensures \result == 0 || \result == 1;
  ensures (fsm->active_observers == 0u && fsm->pending_settles == 0u &&
           fsm->takeover_active == 0u) ==> \result == 0;
*/
int qwm_idle_should_arm_timer(const qwm_idle_fsm_t *fsm) {
    if (fsm->active_observers == 0u && fsm->pending_settles == 0u && fsm->takeover_active == 0u) {
        return 0;
    }
    return (fsm->next_deadline_ns > 0u || fsm->takeover_active != 0u) ? 1 : 0;
}

/*@
  requires \valid_read(fsm);
  assigns \nothing;
  ensures \result == 0 || \result == 1;
  ensures (fsm->active_observers == 0u && fsm->pending_settles == 0u &&
           fsm->takeover_active == 0u) ==> \result == 0;
*/
int qwm_idle_should_capture_on_damage(const qwm_idle_fsm_t *fsm) {
    if (fsm->active_observers == 0u && fsm->pending_settles == 0u && fsm->takeover_active == 0u) {
        return 0;
    }
    return 1;
}

/*@
  requires \valid_read(fsm);
  assigns \nothing;
  ensures \result == 0 || \result == 1;
*/
int qwm_idle_is_quiescent(const qwm_idle_fsm_t *fsm) {
    return (fsm->active_observers == 0u &&
            fsm->pending_settles == 0u &&
            fsm->takeover_active == 0u &&
            fsm->next_deadline_ns == 0u) ? 1 : 0;
}

/* =========================================================================
 * 3. Multi-Device Input Ownership FSM
 * ========================================================================= */

/*@
  requires \valid(r);
  assigns *r;
  ensures r->mpx_dispatches == 0u && r->single_focus_fallbacks == 0u;
*/
void qwm_input_router_init(qwm_input_router_t *r, uint32_t mpx_supported) {
    r->mpx_supported = (mpx_supported != 0u) ? 1u : 0u;
    r->mpx_dispatches = 0u;
    r->single_focus_fallbacks = 0u;
    /*@
      loop invariant 0 <= i <= QWM_MAX_INPUT_SLOTS;
      loop assigns i, r->slots[0 .. QWM_MAX_INPUT_SLOTS - 1];
      loop variant QWM_MAX_INPUT_SLOTS - i;
    */
    for (uint32_t i = 0u; i < QWM_MAX_INPUT_SLOTS; i++) {
        r->slots[i].in_use = 0u;
        r->slots[i].device_id = 0u;
        r->slots[i].bound_window_id = 0u;
        r->slots[i].focus_mode = QWM_FOCUS_UNKNOWN;
    }
}

/*@
  requires \valid(r);
  assigns r->slots[0 .. QWM_MAX_INPUT_SLOTS - 1];
  ensures \result == QWM_OK || \result == QWM_ERR_INVAL || \result == QWM_ERR_BUSY;
*/
int qwm_input_bind_slot(qwm_input_router_t *r,
                        uint32_t slot_id,
                        uint32_t device_id,
                        uint32_t window_id,
                        qwm_focus_mode_t mode) {
    if (slot_id >= QWM_MAX_INPUT_SLOTS || window_id == 0u) {
        return QWM_ERR_INVAL;
    }
    if (mode != QWM_FOCUS_MPX && mode != QWM_FOCUS_FALLBACK_SINGLE) {
        return QWM_ERR_INVAL;
    }
    /* Prevent duplicate device_id ownership across distinct slots */
    if (device_id != 0u) {
        /*@
          loop invariant 0 <= i <= QWM_MAX_INPUT_SLOTS;
          loop assigns i;
          loop variant QWM_MAX_INPUT_SLOTS - i;
        */
        for (uint32_t i = 0u; i < QWM_MAX_INPUT_SLOTS; i++) {
            if (i != slot_id && r->slots[i].in_use != 0u && r->slots[i].device_id == device_id) {
                return QWM_ERR_BUSY;
            }
        }
    }
    qwm_focus_mode_t eff_mode = (r->mpx_supported != 0u && mode == QWM_FOCUS_MPX && device_id != 0u)
                                ? QWM_FOCUS_MPX
                                : QWM_FOCUS_FALLBACK_SINGLE;
    r->slots[slot_id].in_use = 1u;
    r->slots[slot_id].device_id = device_id;
    r->slots[slot_id].bound_window_id = window_id;
    r->slots[slot_id].focus_mode = eff_mode;
    return QWM_OK;
}

/*@
  requires \valid(r) && \valid(out_device_id) && \valid(out_mode);
  requires \separated(r, out_device_id, out_mode);
  assigns r->mpx_dispatches, r->single_focus_fallbacks, *out_device_id, *out_mode;
  ensures \result == QWM_OK || \result == QWM_ERR_INVAL || \result == QWM_ERR_EPERM;
  ensures (slot_id < QWM_MAX_INPUT_SLOTS && target_window_id != 0u &&
           r->slots[slot_id].in_use != 0u &&
           r->slots[slot_id].bound_window_id != target_window_id) ==> \result == QWM_ERR_EPERM;
*/
int qwm_input_route(qwm_input_router_t *r,
                    uint32_t slot_id,
                    uint32_t target_window_id,
                    uint32_t *out_device_id,
                    qwm_focus_mode_t *out_mode) {
    *out_device_id = 0u;
    *out_mode = QWM_FOCUS_UNKNOWN;

    if (slot_id >= QWM_MAX_INPUT_SLOTS || target_window_id == 0u) {
        return QWM_ERR_INVAL;
    }
    const qwm_input_slot_t *slot = &r->slots[slot_id];
    if (slot->in_use == 0u) {
        return QWM_ERR_INVAL;
    }
    /* Strict anti-cross-window guarantee: bound slot cannot inject into a different window */
    if (slot->bound_window_id != target_window_id) {
        return QWM_ERR_EPERM;
    }
    *out_device_id = slot->device_id;
    *out_mode = slot->focus_mode;
    if (slot->focus_mode == QWM_FOCUS_MPX) {
        r->mpx_dispatches += 1u;
    } else {
        r->single_focus_fallbacks += 1u;
    }
    return QWM_OK;
}

/*@
  requires \valid(r);
  assigns r->slots[0 .. QWM_MAX_INPUT_SLOTS - 1];
*/
void qwm_input_release_window(qwm_input_router_t *r, uint32_t window_id) {
    /*@
      loop invariant 0 <= i <= QWM_MAX_INPUT_SLOTS;
      loop assigns i, r->slots[0 .. QWM_MAX_INPUT_SLOTS - 1];
      loop variant QWM_MAX_INPUT_SLOTS - i;
    */
    for (uint32_t i = 0u; i < QWM_MAX_INPUT_SLOTS; i++) {
        if (r->slots[i].in_use != 0u && r->slots[i].bound_window_id == window_id) {
            r->slots[i].in_use = 0u;
            r->slots[i].bound_window_id = 0u;
            r->slots[i].focus_mode = QWM_FOCUS_UNKNOWN;
        }
    }
}

/* =========================================================================
 * 4. act_and_wait_settle Monotonic Clock FSM
 * ========================================================================= */

/*@
  requires \valid(s);
  assigns *s;
  ensures \result == QWM_OK || \result == QWM_ERR_INVAL;
  ensures \result == QWM_OK ==>
      (s->phase == QWM_SP_ARMED &&
       s->outcome == QWM_SETTLE_PENDING &&
       s->damage_count == 0u &&
       s->window_id == window_id);
*/
int qwm_settle_arm(qwm_settle_fsm_t *s,
                   uint32_t window_id,
                   uint64_t now_ns,
                   uint32_t quiet_window_ms,
                   uint32_t timeout_ms) {
    if (window_id == 0u || timeout_ms == 0u || timeout_ms > 600000u ||
        quiet_window_ms > timeout_ms) {
        return QWM_ERR_INVAL;
    }
    uint64_t quiet_ns = (uint64_t)quiet_window_ms * QWM_NS_PER_MS;
    uint64_t timeout_ns = (uint64_t)timeout_ms * QWM_NS_PER_MS;
    if (now_ns > UINT64_MAX - timeout_ns) {
        return QWM_ERR_INVAL;
    }
    s->phase = QWM_SP_ARMED;
    s->outcome = QWM_SETTLE_PENDING;
    s->window_id = window_id;
    s->damage_count = 0u;
    s->quiet_window_ns = quiet_ns;
    s->timeout_ns = timeout_ns;
    s->start_ns = now_ns;
    s->first_change_ns = 0u;
    s->last_change_ns = 0u;
    s->done_ns = 0u;
    return QWM_OK;
}

/*@
  requires \valid(s);
  requires s->start_ns <= UINT64_MAX - s->timeout_ns;
  assigns *s;
  ensures \result == QWM_OK;
*/
int qwm_settle_on_damage(qwm_settle_fsm_t *s, uint32_t window_id, uint64_t now_ns) {
    if (s->phase != QWM_SP_ARMED && s->phase != QWM_SP_QUIET_WAIT) {
        return QWM_OK;
    }
    if (window_id != s->window_id) {
        return QWM_OK;
    }
    if (now_ns < s->start_ns) {
        now_ns = s->start_ns;
    }
    if (s->phase == QWM_SP_ARMED) {
        s->first_change_ns = now_ns;
        s->last_change_ns = now_ns;
        s->damage_count = 1u;
        if (s->quiet_window_ns == 0u) {
            s->phase = QWM_SP_DONE;
            s->outcome = QWM_SETTLE_OBSERVED_QUIET;
            s->done_ns = now_ns;
        } else {
            s->phase = QWM_SP_QUIET_WAIT;
        }
    } else {
        s->last_change_ns = now_ns;
        if (s->damage_count < UINT32_MAX) {
            s->damage_count += 1u;
        }
    }
    return QWM_OK;
}

/*@
  requires \valid(s);
  assigns *s;
  ensures \result == QWM_OK;
*/
int qwm_settle_on_window_gone(qwm_settle_fsm_t *s, uint32_t window_id, uint64_t now_ns) {
    if ((s->phase == QWM_SP_ARMED || s->phase == QWM_SP_QUIET_WAIT) &&
        window_id == s->window_id) {
        s->phase = QWM_SP_DONE;
        s->outcome = QWM_SETTLE_WINDOW_GONE;
        s->done_ns = now_ns;
    }
    return QWM_OK;
}

/*@
  requires \valid(s);
  requires s->start_ns <= UINT64_MAX - s->timeout_ns;
  requires s->phase == QWM_SP_QUIET_WAIT ==> s->last_change_ns <= UINT64_MAX - s->quiet_window_ns;
  assigns *s;
  ensures \result == QWM_OK;
*/
int qwm_settle_on_tick(qwm_settle_fsm_t *s, uint64_t now_ns) {
    if (s->phase != QWM_SP_ARMED && s->phase != QWM_SP_QUIET_WAIT) {
        return QWM_OK;
    }
    uint64_t abs_timeout = s->start_ns + s->timeout_ns;
    if (s->phase == QWM_SP_ARMED) {
        if (now_ns >= abs_timeout) {
            s->phase = QWM_SP_DONE;
            s->outcome = QWM_SETTLE_NO_CHANGE;
            s->done_ns = now_ns;
        }
        return QWM_OK;
    }
    /* QWM_SP_QUIET_WAIT: check quiet completion BEFORE timeout if both reached at same instant */
    uint64_t quiet_done = s->last_change_ns + s->quiet_window_ns;
    if (now_ns >= quiet_done && quiet_done <= abs_timeout) {
        s->phase = QWM_SP_DONE;
        s->outcome = QWM_SETTLE_OBSERVED_QUIET;
        s->done_ns = now_ns;
    } else if (now_ns >= abs_timeout) {
        s->phase = QWM_SP_DONE;
        s->outcome = QWM_SETTLE_TIMEOUT;
        s->done_ns = now_ns;
    }
    return QWM_OK;
}

/*@
  requires \valid_read(s);
  requires s->start_ns <= UINT64_MAX - s->timeout_ns;
  requires s->phase == QWM_SP_QUIET_WAIT ==> s->last_change_ns <= UINT64_MAX - s->quiet_window_ns;
  assigns \nothing;
*/
uint64_t qwm_settle_next_deadline_ns(const qwm_settle_fsm_t *s) {
    if (s->phase == QWM_SP_ARMED) {
        return s->start_ns + s->timeout_ns;
    }
    if (s->phase == QWM_SP_QUIET_WAIT) {
        uint64_t abs_timeout = s->start_ns + s->timeout_ns;
        uint64_t quiet_done = s->last_change_ns + s->quiet_window_ns;
        return (quiet_done < abs_timeout) ? quiet_done : abs_timeout;
    }
    return 0u;
}
