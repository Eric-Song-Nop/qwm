/*
 * src/daemon/qwmd.c — Ultra-lightweight, single-threaded, epoll event-driven
 * X11 Agent Window Scheduler Daemon (Zero-DE).
 */
#include "core/qwm_core.h"
#include "sys/qwm_sys.h"
#include "x11/qwm_x11.h"
#include "ext/qwm_ext.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define QWM_MAX_CLIENTS         64u
#define QWM_MAX_PENDING_SETTLES 16u

typedef struct qwm_client_conn {
    int                fd;
    qwm_channel_role_t role;
} qwm_client_conn_t;

typedef struct qwm_pending_settle {
    uint32_t           active;
    int                client_fd;
    qwm_channel_role_t role;
    uint32_t           req_id;
    uint32_t           capture_frame;
    qwm_settle_fsm_t   fsm;
} qwm_pending_settle_t;

typedef struct qwmd_state {
    qwm_x11_ctx_t        *x11;
    int                   epfd;
    int                   tfd;
    int                   listen_agent;
    int                   listen_human;
    int                   listen_policy;
    uid_t                 owner_uid;

    char                  run_dir[256];
    char                  human_sock[300];
    char                  scripts_dir[256];

    qwm_client_conn_t     clients[QWM_MAX_CLIENTS];
    qwm_pending_settle_t  settles[QWM_MAX_PENDING_SETTLES];

    qwm_redact_registry_t redact;
    qwm_handle_table_t    handles;
    qwm_idle_fsm_t        idle;
    qwm_input_router_t    router;
    qwm_takeover_state_t  takeover;

    /* Telemetry counters */
    uint64_t epoll_wakeups;
    uint64_t x11_events;
    uint64_t damage_events;
    uint64_t ipc_requests;
    uint64_t frames_agent;
    uint64_t frames_human;
    uint64_t redact_rejects;
    uint64_t redact_full_masks;
    uint64_t anchor_occluded_aborts;
    uint64_t anchor_stale_aborts;
    uint32_t timer_armed;
} qwmd_state_t;

static volatile sig_atomic_t g_running = 1;

static void on_sig(int sig) {
    (void)sig;
    g_running = 0;
}

static void rearm_timer(qwmd_state_t *d) {
    uint64_t earliest = 0u;
    uint32_t active_cnt = 0u;
    for (uint32_t i = 0u; i < QWM_MAX_PENDING_SETTLES; i++) {
        if (!d->settles[i].active) continue;
        active_cnt += 1u;
        uint64_t dl = qwm_settle_next_deadline_ns(&d->settles[i].fsm);
        if (dl > 0u && (earliest == 0u || dl < earliest)) {
            earliest = dl;
        }
    }
    d->idle.pending_settles = active_cnt;
    d->idle.takeover_active = d->takeover.active;
    d->idle.next_deadline_ns = earliest;

    if (qwm_idle_should_arm_timer(&d->idle) && earliest > 0u) {
        (void)qwm_timerfd_arm_abs_ns(d->tfd, earliest);
        d->timer_armed = 1u;
    } else {
        if (d->timer_armed) {
            (void)qwm_timerfd_disarm(d->tfd);
            d->timer_armed = 0u;
        }
    }
}

static int send_reply(int cfd, uint16_t req_opcode, uint32_t req_id,
                      const void *payload, size_t payload_len,
                      const int *fds, uint32_t fd_count) {
    qwm_msg_hdr_t hdr = {
        .magic       = QWM_PROTO_MAGIC,
        .version     = QWM_PROTO_VERSION,
        .opcode      = (uint16_t)(req_opcode | QWM_OP_REPLY_BIT),
        .flags       = 0u,
        .req_id      = req_id,
        .payload_len = (uint32_t)payload_len,
        .fd_count    = fd_count
    };
    return qwm_ipc_send_msg(cfd, &hdr, payload, payload_len, fds, fd_count);
}

static int export_window_frame(qwmd_state_t *d,
                               qwm_channel_role_t role,
                               uint32_t wid,
                               qwm_frame_reply_t *rep,
                               int *out_fd) {
    memset(rep, 0, sizeof(*rep));
    *out_fd = -1;

    uint32_t *src_pixels = NULL;
    uint32_t w = 0u, h = 0u, stride = 0u, shm_fb = 0u;
    uint64_t bytes = 0u;
    int rc = qwm_x11_capture_window_pixels(d->x11, wid, &src_pixels, &w, &h, &stride, &bytes, &shm_fb);
    if (rc != QWM_OK) {
        rep->status = rc;
        return rc;
    }

    qwm_x11_win_t *win = (wid == 0u) ? qwm_x11_first_mapped(d->x11) : qwm_x11_find_win(d->x11, wid);
    uint32_t eff_wid = win ? win->wid : wid;
    uint64_t geom_epoch = win ? win->geom_epoch : 1u;
    uint64_t damage_seq = win ? win->damage_seq : 0u;
    uint64_t now_ns = qwm_now_ns();

    qwm_buf_class_t cls = (role == QWM_CHAN_AGENT) ? QWM_BUF_AGENT_REDACTED : QWM_BUF_HUMAN_RAW;
    uint32_t hidx = 0u;
    uint64_t hgen = 0u;
    if (qwm_handle_alloc(&d->handles, cls, eff_wid, bytes, &hidx, &hgen) != QWM_OK) {
        rep->status = QWM_ERR_NOMEM;
        return QWM_ERR_NOMEM;
    }
    if (qwm_handle_map(&d->handles, hidx, hgen, role) != QWM_OK) {
        (void)qwm_handle_free(&d->handles, hidx, hgen);
        rep->status = QWM_ERR_EPERM;
        return QWM_ERR_EPERM;
    }

    int mfd = -1;
    void *mptr = NULL;
    const char *mname = (cls == QWM_BUF_AGENT_REDACTED) ? "qwm-agent-frame" : "qwm-human-frame";
    rc = qwm_memfd_create_rw(mname, (size_t)bytes, &mfd, &mptr);
    if (rc != QWM_OK) {
        (void)qwm_handle_unmap(&d->handles, hidx, hgen);
        (void)qwm_handle_free(&d->handles, hidx, hgen);
        rep->status = rc;
        return rc;
    }

    /* Copy #2: MIT-SHM staging -> isolated per-channel memfd */
    memcpy(mptr, src_pixels, (size_t)bytes);
    /* Zero internal staging buffer immediately to prevent cross-window residue */
    qwm_redact_zero_buffer((uint8_t *)src_pixels, (size_t)bytes);

    uint32_t masks_applied = 0u;
    uint32_t full_masked = 0u;
    if (role == QWM_CHAN_AGENT) {
        rc = qwm_redact_apply_frame(&d->redact, eff_wid, geom_epoch, now_ns,
                                    (uint32_t *)mptr, w, h, &masks_applied, &full_masked);
        if (rc != QWM_OK) {
            d->redact_rejects += 1u;
            qwm_redact_zero_buffer((uint8_t *)mptr, (size_t)bytes);
            munmap(mptr, (size_t)bytes);
            close(mfd);
            (void)qwm_handle_unmap(&d->handles, hidx, hgen);
            (void)qwm_handle_free(&d->handles, hidx, hgen);
            rep->status = rc;
            rep->flags = QWM_FLAG_REDACTED | QWM_FLAG_FULL_MASKED;
            rep->window_id = eff_wid;
            rep->geom_epoch = geom_epoch;
            rep->policy_epoch = d->redact.policy_epoch;
            return rc;
        }
        if (full_masked) {
            d->redact_full_masks += 1u;
        }
        d->frames_agent += 1u;
    } else {
        d->frames_human += 1u;
    }

    /* Unmap daemon RW view BEFORE applying F_SEAL_WRITE so Agent cannot write */
    munmap(mptr, (size_t)bytes);
    (void)qwm_memfd_seal_readonly(mfd);
    (void)qwm_handle_unmap(&d->handles, hidx, hgen);
    (void)qwm_handle_free(&d->handles, hidx, hgen);

    rep->status = QWM_OK;
    rep->flags = (shm_fb ? QWM_FLAG_SHM_FALLBACK : 0u) |
                 ((masks_applied > 0u) ? QWM_FLAG_REDACTED : 0u) |
                 (full_masked ? QWM_FLAG_FULL_MASKED : 0u);
    rep->window_id = eff_wid;
    rep->width = w;
    rep->height = h;
    rep->stride = stride;
    rep->bpp = QWM_BPP;
    rep->masks_applied = masks_applied;
    rep->byte_size = bytes;
    rep->geom_epoch = geom_epoch;
    rep->policy_epoch = d->redact.policy_epoch;
    rep->damage_seq = damage_seq;
    rep->capture_ns = qwm_now_ns();
    rep->copy_count = 2u; /* Copy #1 X11->SHM, Copy #2 SHM->memfd */
    rep->buf_class = (uint32_t)cls;
    *out_fd = mfd;
    return QWM_OK;
}

static int export_tile_frame(qwmd_state_t *d,
                             qwm_channel_role_t role,
                             const qwm_tile_req_t *req,
                             qwm_frame_reply_t *rep,
                             int *out_fd) {
    memset(rep, 0, sizeof(*rep));
    *out_fd = -1;

    uint32_t aw = 0u, ah = 0u;
    uint64_t abytes = 0u;
    int rc = qwm_geom_tile_layout(req->count, req->cols, req->tile_w, req->tile_h, &aw, &ah, &abytes);
    if (rc != QWM_OK) {
        rep->status = rc;
        return rc;
    }

    int mfd = -1;
    void *mptr = NULL;
    rc = qwm_memfd_create_rw("qwm-tile", (size_t)abytes, &mfd, &mptr);
    if (rc != QWM_OK) {
        rep->status = rc;
        return rc;
    }
    uint32_t *atlas = (uint32_t *)mptr;
    qwm_redact_zero_buffer((uint8_t *)mptr, (size_t)abytes);

    uint32_t total_masks = 0u;
    uint32_t any_full = 0u;
    uint64_t now_ns = qwm_now_ns();

    for (uint32_t idx = 0u; idx < req->count; idx++) {
        uint32_t tx = 0u, ty = 0u;
        if (qwm_geom_tile_slot_pos(idx, req->cols, req->tile_w, req->tile_h, &tx, &ty) != QWM_OK) {
            continue;
        }
        uint32_t *src = NULL;
        uint32_t sw = 0u, sh = 0u, sstride = 0u, shm_fb = 0u;
        uint64_t sbytes = 0u;
        uint32_t wid = req->window_ids[idx];
        if (qwm_x11_capture_window_pixels(d->x11, wid, &src, &sw, &sh, &sstride, &sbytes, &shm_fb) != QWM_OK) {
            continue;
        }
        qwm_x11_win_t *win = qwm_x11_find_win(d->x11, wid);
        uint64_t gep = win ? win->geom_epoch : 1u;

        if (role == QWM_CHAN_AGENT) {
            uint32_t ma = 0u, fm = 0u;
            int rrc = qwm_redact_apply_frame(&d->redact, wid, gep, now_ns, src, sw, sh, &ma, &fm);
            if (rrc != QWM_OK) {
                d->redact_rejects += 1u;
                qwm_redact_zero_buffer((uint8_t *)src, (size_t)sbytes);
                qwm_redact_zero_buffer((uint8_t *)mptr, (size_t)abytes);
                munmap(mptr, (size_t)abytes);
                close(mfd);
                rep->status = rrc;
                return rrc;
            }
            total_masks += ma;
            if (fm) any_full = 1u;
        }

        uint32_t copy_w = (sw < req->tile_w) ? sw : req->tile_w;
        uint32_t copy_h = (sh < req->tile_h) ? sh : req->tile_h;
        for (uint32_t row = 0u; row < copy_h; row++) {
            uint64_t dst_off = (uint64_t)(ty + row) * (uint64_t)aw + (uint64_t)tx;
            uint64_t src_off = (uint64_t)row * (uint64_t)sw;
            memcpy(&atlas[dst_off], &src[src_off], (size_t)copy_w * sizeof(uint32_t));
        }
        qwm_redact_zero_buffer((uint8_t *)src, (size_t)sbytes);
    }

    munmap(mptr, (size_t)abytes);
    (void)qwm_memfd_seal_readonly(mfd);

    rep->status = QWM_OK;
    rep->flags = ((total_masks > 0u) ? QWM_FLAG_REDACTED : 0u) | (any_full ? QWM_FLAG_FULL_MASKED : 0u);
    rep->width = aw;
    rep->height = ah;
    rep->stride = aw * QWM_BPP;
    rep->bpp = QWM_BPP;
    rep->masks_applied = total_masks;
    rep->byte_size = abytes;
    rep->policy_epoch = d->redact.policy_epoch;
    rep->capture_ns = qwm_now_ns();
    rep->copy_count = 2u;
    rep->buf_class = (role == QWM_CHAN_AGENT) ? (uint32_t)QWM_BUF_AGENT_REDACTED : (uint32_t)QWM_BUF_HUMAN_RAW;
    *out_fd = mfd;
    return QWM_OK;
}

static void complete_settle(qwmd_state_t *d, qwm_pending_settle_t *ps) {
    qwm_settle_reply_t rep;
    memset(&rep, 0, sizeof(rep));
    rep.status = QWM_OK;
    rep.outcome = (uint32_t)ps->fsm.outcome;
    rep.damage_count = ps->fsm.damage_count;
    rep.start_ns = ps->fsm.start_ns;
    rep.first_change_ns = ps->fsm.first_change_ns;
    rep.last_change_ns = ps->fsm.last_change_ns;
    rep.done_ns = ps->fsm.done_ns;

    int fd = -1;
    uint32_t fdc = 0u;
    if (ps->capture_frame && ps->fsm.outcome != QWM_SETTLE_WINDOW_GONE) {
        int crc = export_window_frame(d, ps->role, ps->fsm.window_id, &rep.frame, &fd);
        if (crc == QWM_OK && fd >= 0) {
            fdc = 1u;
        } else if (crc == QWM_ERR_PRIVACY_STALE) {
            rep.status = crc;
        }
    }

    if (ps->client_fd >= 0) {
        (void)send_reply(ps->client_fd, QWM_OP_ACT_AND_WAIT_SETTLE, ps->req_id,
                         &rep, sizeof(rep), (fdc > 0u) ? &fd : NULL, fdc);
    }
    if (fd >= 0) close(fd);
    ps->active = 0u;
    ps->client_fd = -1;
}

static void flush_completed_settles(qwmd_state_t *d) {
    for (uint32_t i = 0u; i < QWM_MAX_PENDING_SETTLES; i++) {
        if (d->settles[i].active && d->settles[i].fsm.phase == QWM_SP_DONE) {
            complete_settle(d, &d->settles[i]);
        }
    }
    rearm_timer(d);
}

/* X11 callbacks into qwmd */
static void cb_on_damage(void *ud, uint32_t wid, uint64_t now_ns) {
    qwmd_state_t *d = (qwmd_state_t *)ud;
    for (uint32_t i = 0u; i < QWM_MAX_PENDING_SETTLES; i++) {
        if (d->settles[i].active && d->settles[i].fsm.window_id == wid) {
            (void)qwm_settle_on_damage(&d->settles[i].fsm, wid, now_ns);
        }
    }
    flush_completed_settles(d);
}

static void cb_on_window_gone(void *ud, uint32_t wid, uint64_t now_ns) {
    qwmd_state_t *d = (qwmd_state_t *)ud;
    qwm_input_release_window(&d->router, wid);
    for (uint32_t i = 0u; i < QWM_MAX_PENDING_SETTLES; i++) {
        if (d->settles[i].active && d->settles[i].fsm.window_id == wid) {
            (void)qwm_settle_on_window_gone(&d->settles[i].fsm, wid, now_ns);
        }
    }
    flush_completed_settles(d);
}

static void cb_on_geom_change(void *ud, uint32_t wid, uint64_t new_geom_epoch) {
    (void)ud;
    (void)wid;
    (void)new_geom_epoch;
    /* Geometry epoch is checked against mask.geom_epoch on every Agent capture -> fail-closed! */
}

static int cb_should_subtract_damage(void *ud, uint32_t wid) {
    qwmd_state_t *d = (qwmd_state_t *)ud;
    /* ONLY subtract damage (re-arming XDamage events) when a settle is actively watching this window!
     * When idle (pending_settles == 0), return 0 so X11 suppresses repeat damage events -> 0 wakeups! */
    for (uint32_t i = 0u; i < QWM_MAX_PENDING_SETTLES; i++) {
        if (d->settles[i].active && d->settles[i].fsm.window_id == wid) {
            return 1;
        }
    }
    return 0;
}

static int dispatch_input(qwmd_state_t *d, const qwm_input_req_t *req, qwm_input_reply_t *rep) {
    memset(rep, 0, sizeof(*rep));
    uint32_t slot = req->slot_id;
    if (slot >= QWM_MAX_INPUT_SLOTS) {
        rep->status = QWM_ERR_INVAL;
        return QWM_ERR_INVAL;
    }

    if (req->kind != QWM_INPUT_NOOP) {
        uint32_t dev_id = qwm_x11_ensure_mpx_slot(d->x11, slot);
        qwm_focus_mode_t want_mode = (dev_id != 0u) ? QWM_FOCUS_MPX : QWM_FOCUS_FALLBACK_SINGLE;
        /* Rebind slot if unused or bound to this window; if already bound to a DIFFERENT window,
         * router enforces strict isolation unless released, OR caller binds slot per window. */
        if (!d->router.slots[slot].in_use) {
            int brc = qwm_input_bind_slot(&d->router, slot, dev_id, req->window_id, want_mode);
            if (brc != QWM_OK) {
                rep->status = brc;
                return brc;
            }
        }
        uint32_t routed_dev = 0u;
        qwm_focus_mode_t routed_mode = QWM_FOCUS_UNKNOWN;
        int rrc = qwm_input_route(&d->router, slot, req->window_id, &routed_dev, &routed_mode);
        if (rrc != QWM_OK) {
            /* Explicit cross-window protection when slot is leased to another window */
            rep->status = rrc;
            return rrc;
        }

        qwm_focus_mode_t eff_mode = routed_mode;
        int irc = qwm_x11_inject_input(d->x11, req, routed_dev, routed_mode, &eff_mode);
        if (irc != QWM_OK) {
            rep->status = irc;
            return irc;
        }
        if (eff_mode == QWM_FOCUS_FALLBACK_SINGLE && routed_mode == QWM_FOCUS_MPX) {
            /* Account app-forced single-focus fallback separately from MPX */
            if (d->router.mpx_dispatches > 0u) d->router.mpx_dispatches -= 1u;
            d->router.single_focus_fallbacks += 1u;
        }
        rep->focus_mode = (uint32_t)eff_mode;
        if (eff_mode == QWM_FOCUS_FALLBACK_SINGLE) {
            rep->flags |= QWM_FLAG_FOCUS_DEGRADED;
        }
    }
    rep->status = QWM_OK;
    rep->slot_id = slot;
    rep->inject_ns = qwm_now_ns();
    return QWM_OK;
}

static void handle_client_msg(qwmd_state_t *d, qwm_client_conn_t *cl) {
    static uint8_t payload[QWM_MAX_PAYLOAD_BYTES];
    qwm_msg_hdr_t hdr;
    int fds[QWM_MAX_FDS] = { -1, -1 };
    uint32_t fdc = 0u;

    int rc = qwm_ipc_recv_msg(cl->fd, cl->role, &hdr, payload, sizeof(payload), fds, QWM_MAX_FDS, &fdc);
    for (uint32_t i = 0u; i < fdc; i++) if (fds[i] >= 0) close(fds[i]);

    if (rc == QWM_ERR_BUSY) return;
    if (rc == QWM_ERR_NOENT || rc == QWM_ERR_IO) {
        /* Client disconnected: cancel any pending settles owned by this client */
        for (uint32_t i = 0u; i < QWM_MAX_PENDING_SETTLES; i++) {
            if (d->settles[i].active && d->settles[i].client_fd == cl->fd) {
                d->settles[i].active = 0u;
                d->settles[i].client_fd = -1;
            }
        }
        epoll_ctl(d->epfd, EPOLL_CTL_DEL, cl->fd, NULL);
        close(cl->fd);
        cl->fd = -1;
        cl->role = QWM_CHAN_NONE;
        rearm_timer(d);
        return;
    }

    d->ipc_requests += 1u;

    if (rc == QWM_ERR_EPERM || rc == QWM_ERR_PROTO) {
        qwm_reply_base_t base = { .status = rc, .flags = 0u };
        (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &base, sizeof(base), NULL, 0u);
        return;
    }

    switch ((qwm_opcode_t)hdr.opcode) {
        case QWM_OP_PING: {
            qwm_reply_base_t rep = { .status = QWM_OK, .flags = 0u };
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
            break;
        }
        case QWM_OP_GET_STATS: {
            qwm_takeover_refresh(&d->takeover);
            qwm_stats_reply_t rep;
            memset(&rep, 0, sizeof(rep));
            rep.status = QWM_OK;
            rep.epoll_wakeups = d->epoll_wakeups;
            rep.x11_events = d->x11_events;
            rep.damage_events = d->damage_events;
            rep.ipc_requests = d->ipc_requests;
            rep.frames_captured_agent = d->frames_agent;
            rep.frames_captured_human = d->frames_human;
            rep.redact_rejects = d->redact_rejects;
            rep.redact_full_masks = d->redact_full_masks;
            rep.mpx_inputs = d->router.mpx_dispatches;
            rep.single_focus_fallbacks = d->router.single_focus_fallbacks;
            rep.anchor_occluded_aborts = d->anchor_occluded_aborts;
            rep.anchor_stale_aborts = d->anchor_stale_aborts;
            rep.active_observers = d->idle.active_observers;
            rep.pending_settles = d->idle.pending_settles;
            rep.takeover_active = d->takeover.active;
            rep.managed_windows = qwm_x11_managed_count(d->x11);
            rep.timer_armed = d->timer_armed;
            rep.shm_available = qwm_x11_shm_available(d->x11);
            rep.mpx_available = qwm_x11_mpx_available(d->x11);
            rep.sync_available = qwm_x11_sync_available(d->x11);
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
            break;
        }
        case QWM_OP_LIST_WINDOWS: {
            qwm_list_windows_reply_t rep;
            memset(&rep, 0, sizeof(rep));
            rep.status = QWM_OK;
            rep.count = qwm_x11_list_windows(d->x11, rep.windows, QWM_MAX_WINDOWS);
            if (cl->role == QWM_CHAN_AGENT) {
                for (uint32_t i = 0u; i < rep.count; i++) {
                    (void)qwm_redact_scrub_text(&d->redact, rep.windows[i].title, (uint32_t)sizeof(rep.windows[i].title));
                    (void)qwm_redact_scrub_text(&d->redact, rep.windows[i].wm_class, (uint32_t)sizeof(rep.windows[i].wm_class));
                }
            }
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
            break;
        }
        case QWM_OP_CAPTURE_WINDOW: {
            uint32_t wid = 0u;
            if (hdr.payload_len >= sizeof(qwm_capture_req_t)) {
                qwm_capture_req_t req;
                memcpy(&req, payload, sizeof(req));
                wid = req.window_id;
            }
            qwm_frame_reply_t rep;
            int mfd = -1;
            int erc = export_window_frame(d, cl->role, wid, &rep, &mfd);
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep),
                             (erc == QWM_OK && mfd >= 0) ? &mfd : NULL,
                             (erc == QWM_OK && mfd >= 0) ? 1u : 0u);
            if (mfd >= 0) close(mfd);
            break;
        }
        case QWM_OP_CAPTURE_TILE: {
            qwm_frame_reply_t rep;
            memset(&rep, 0, sizeof(rep));
            if (hdr.payload_len < sizeof(qwm_tile_req_t)) {
                rep.status = QWM_ERR_PROTO;
                (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
                break;
            }
            qwm_tile_req_t req;
            memcpy(&req, payload, sizeof(req));
            int mfd = -1;
            int erc = export_tile_frame(d, cl->role, &req, &rep, &mfd);
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep),
                             (erc == QWM_OK && mfd >= 0) ? &mfd : NULL,
                             (erc == QWM_OK && mfd >= 0) ? 1u : 0u);
            if (mfd >= 0) close(mfd);
            break;
        }
        case QWM_OP_INPUT_INJECT: {
            qwm_input_reply_t rep;
            memset(&rep, 0, sizeof(rep));
            if (hdr.payload_len < sizeof(qwm_input_req_t)) {
                rep.status = QWM_ERR_PROTO;
                (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
                break;
            }
            qwm_input_req_t req;
            memcpy(&req, payload, sizeof(req));
            (void)dispatch_input(d, &req, &rep);
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
            break;
        }
        case QWM_OP_ACT_AND_WAIT_SETTLE: {
            qwm_settle_reply_t rep;
            memset(&rep, 0, sizeof(rep));
            if (hdr.payload_len < sizeof(qwm_settle_req_t)) {
                rep.status = QWM_ERR_PROTO;
                (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
                break;
            }
            qwm_settle_req_t req;
            memcpy(&req, payload, sizeof(req));

            qwm_x11_win_t *w = (req.action.window_id == 0u)
                               ? qwm_x11_first_mapped(d->x11)
                               : qwm_x11_find_win(d->x11, req.action.window_id);
            if (!w || !w->mapped) {
                rep.status = QWM_OK;
                rep.outcome = QWM_SETTLE_WINDOW_GONE;
                rep.start_ns = qwm_now_ns();
                rep.done_ns = rep.start_ns;
                (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
                break;
            }
            req.action.window_id = w->wid;

            qwm_pending_settle_t *ps = NULL;
            for (uint32_t i = 0u; i < QWM_MAX_PENDING_SETTLES; i++) {
                if (!d->settles[i].active) { ps = &d->settles[i]; break; }
            }
            if (!ps) {
                rep.status = QWM_ERR_BUSY;
                (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
                break;
            }

            /* 1. Clear prior XDamage before injecting action */
            qwm_x11_arm_damage(d->x11, w->wid);
            /* 2. Inject action (if non-NOOP) */
            if (req.action.kind != QWM_INPUT_NOOP) {
                qwm_input_reply_t irep;
                int irc = dispatch_input(d, &req.action, &irep);
                if (irc != QWM_OK) {
                    rep.status = irc;
                    (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
                    break;
                }
            }
            /* 3. XSync round-trip barrier ordering action before damage tracking */
            qwm_x11_sync_barrier(d->x11);
            /* 4. Arm settle FSM & timerfd */
            uint64_t now_ns = qwm_now_ns();
            int arc = qwm_settle_arm(&ps->fsm, w->wid, now_ns, req.quiet_window_ms, req.timeout_ms);
            if (arc != QWM_OK) {
                rep.status = arc;
                (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
                break;
            }
            ps->active = 1u;
            ps->client_fd = cl->fd;
            ps->role = cl->role;
            ps->req_id = hdr.req_id;
            ps->capture_frame = req.capture_frame;
            rearm_timer(d);
            /* Drain any damage that arrived during sync barrier */
            uint64_t dc = 0u;
            d->x11_events += qwm_x11_poll_events(d->x11, &dc);
            d->damage_events += dc;
            break;
        }
        case QWM_OP_GET_ANCHORS: {
            qwm_anchors_req_t req;
            memset(&req, 0, sizeof(req));
            if (hdr.payload_len >= sizeof(req)) memcpy(&req, payload, sizeof(req));
            qwm_anchors_reply_t rep;
            (void)qwm_anchors_collect(d->x11, &d->redact, cl->role, d->scripts_dir, &req, &rep);
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
            break;
        }
        case QWM_OP_CLICK_ANCHOR: {
            qwm_click_anchor_reply_t rep;
            memset(&rep, 0, sizeof(rep));
            if (hdr.payload_len < sizeof(qwm_click_anchor_req_t)) {
                rep.status = QWM_ERR_PROTO;
                (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
                break;
            }
            qwm_click_anchor_req_t req;
            memcpy(&req, payload, sizeof(req));
            /* Pre-injection re-verification of Z-order, geometry epoch, and live hit-test */
            qwm_x11_refresh_zorder(d->x11);
            rep.current_z_epoch = qwm_x11_z_epoch(d->x11);
            qwm_x11_win_t *w = qwm_x11_find_win(d->x11, req.window_id);
            if (!w || !w->mapped) {
                rep.status = QWM_ERR_NOENT;
                (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
                break;
            }
            rep.current_geom_epoch = w->geom_epoch;

            qwm_win_geom_t geoms[QWM_MAX_WINDOWS];
            uint32_t gcnt = qwm_x11_collect_geoms(d->x11, geoms, QWM_MAX_WINDOWS);
            uint32_t hit = qwm_geom_hit_test(geoms, gcnt, req.root_x, req.root_y);
            rep.hit_window_id = hit;

            if (hit != req.window_id) {
                d->anchor_occluded_aborts += 1u;
                rep.status = QWM_ERR_OCCLUDED;
                (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
                break;
            }
            if (req.expected_geom_epoch != 0u && w->geom_epoch != req.expected_geom_epoch) {
                d->anchor_stale_aborts += 1u;
                rep.status = QWM_ERR_STALE_ANCHOR;
                (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
                break;
            }

            qwm_input_req_t ireq;
            memset(&ireq, 0, sizeof(ireq));
            ireq.window_id = w->wid;
            ireq.slot_id = req.slot_id;
            ireq.kind = QWM_INPUT_POINTER_BUTTON;
            ireq.x = req.root_x - w->x;
            ireq.y = req.root_y - w->y;
            ireq.button = (req.button != 0u) ? req.button : 1u;
            ireq.press = 2u;
            qwm_input_reply_t irep;
            rep.status = dispatch_input(d, &ireq, &irep);
            rep.flags = irep.flags;
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
            break;
        }
        case QWM_OP_POLICY_SET_MASK: {
            qwm_policy_reply_t rep;
            memset(&rep, 0, sizeof(rep));
            if (hdr.payload_len < sizeof(qwm_policy_mask_req_t)) {
                rep.status = QWM_ERR_PROTO;
                (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
                break;
            }
            qwm_policy_mask_req_t req;
            memcpy(&req, payload, sizeof(req));
            qwm_x11_win_t *w = qwm_x11_find_win(d->x11, req.window_id);
            uint64_t gep = w ? w->geom_epoch : 1u;
            uint64_t exp = (req.ttl_ms > 0u) ? (qwm_now_ns() + (uint64_t)req.ttl_ms * 1000000ULL) : 0u;
            qwm_rect_t rect = { req.x, req.y, req.w, req.h };
            rep.status = qwm_redact_set_mask(&d->redact, req.mask_id, req.window_id, rect,
                                             gep, exp, (qwm_redact_fail_policy_t)req.fail_policy);
            rep.policy_epoch = d->redact.policy_epoch;
            uint32_t cnt = 0u;
            for (uint32_t i = 0u; i < QWM_MAX_MASKS; i++) if (d->redact.masks[i].active) cnt++;
            rep.active_masks = cnt;
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
            break;
        }
        case QWM_OP_POLICY_CLEAR_MASK: {
            qwm_policy_reply_t rep;
            memset(&rep, 0, sizeof(rep));
            uint32_t wid = 0u;
            if (hdr.payload_len >= sizeof(qwm_policy_mask_req_t)) {
                qwm_policy_mask_req_t req;
                memcpy(&req, payload, sizeof(req));
                wid = req.window_id;
            }
            rep.status = qwm_redact_clear_window(&d->redact, wid);
            rep.policy_epoch = d->redact.policy_epoch;
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
            break;
        }
        case QWM_OP_POLICY_ADD_SECRET: {
            qwm_policy_reply_t rep;
            memset(&rep, 0, sizeof(rep));
            if (hdr.payload_len < sizeof(qwm_policy_secret_req_t)) {
                rep.status = QWM_ERR_PROTO;
                (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
                break;
            }
            qwm_policy_secret_req_t req;
            memcpy(&req, payload, sizeof(req));
            rep.status = qwm_redact_add_secret(&d->redact, req.secret, req.len);
            rep.policy_epoch = d->redact.policy_epoch;
            uint32_t sc = 0u;
            for (uint32_t i = 0u; i < QWM_MAX_SECRETS; i++) if (d->redact.secrets[i].active) sc++;
            rep.active_secrets = sc;
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
            break;
        }
        case QWM_OP_TAKEOVER_START: {
            qwm_takeover_req_t req;
            memset(&req, 0, sizeof(req));
            if (hdr.payload_len >= sizeof(req)) memcpy(&req, payload, sizeof(req));
            int trc = qwm_takeover_start(&d->takeover, d->human_sock, d->scripts_dir, &req);
            qwm_takeover_reply_t rep;
            memset(&rep, 0, sizeof(rep));
            rep.status = trc;
            rep.active = d->takeover.active;
            rep.port = d->takeover.port;
            rep.sidecar_pid = (int32_t)d->takeover.pid;
            memcpy(rep.url, d->takeover.url, sizeof(rep.url));
            rearm_timer(d);
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
            break;
        }
        case QWM_OP_TAKEOVER_STOP: {
            int trc = qwm_takeover_stop(&d->takeover);
            qwm_takeover_reply_t rep;
            memset(&rep, 0, sizeof(rep));
            rep.status = trc;
            rep.active = d->takeover.active;
            rearm_timer(d);
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
            break;
        }
        case QWM_OP_TAKEOVER_STATUS: {
            qwm_takeover_refresh(&d->takeover);
            qwm_takeover_reply_t rep;
            memset(&rep, 0, sizeof(rep));
            rep.status = QWM_OK;
            rep.active = d->takeover.active;
            rep.port = d->takeover.port;
            rep.sidecar_pid = (int32_t)d->takeover.pid;
            memcpy(rep.url, d->takeover.url, sizeof(rep.url));
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
            break;
        }
        case QWM_OP_SNAPSHOT_STATUS: {
            qwm_snapshot_reply_t rep;
            (void)qwm_snapshot_probe(&rep);
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
            break;
        }
        case QWM_OP_SNAPSHOT_SAVE:
        case QWM_OP_SNAPSHOT_RESTORE:
        case QWM_OP_SNAPSHOT_BRANCH: {
            qwm_snapshot_reply_t rep;
            memset(&rep, 0, sizeof(rep));
            if (hdr.payload_len < sizeof(qwm_snapshot_req_t)) {
                rep.status = QWM_ERR_PROTO;
                (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
                break;
            }
            qwm_snapshot_req_t req;
            memcpy(&req, payload, sizeof(req));
            if (hdr.opcode == QWM_OP_SNAPSHOT_SAVE) (void)qwm_snapshot_save(d->run_dir, &req, &rep);
            else if (hdr.opcode == QWM_OP_SNAPSHOT_RESTORE) (void)qwm_snapshot_restore(d->run_dir, &req, &rep);
            else (void)qwm_snapshot_branch(d->run_dir, &req, &rep);
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &rep, sizeof(rep), NULL, 0u);
            break;
        }
        default: {
            qwm_reply_base_t base = { .status = QWM_ERR_UNSUPPORTED, .flags = 0u };
            (void)send_reply(cl->fd, hdr.opcode, hdr.req_id, &base, sizeof(base), NULL, 0u);
            break;
        }
    }
}

static void accept_client(qwmd_state_t *d, int lfd, qwm_channel_role_t role) {
    for (;;) {
        int cfd = qwm_unix_accept(lfd);
        if (cfd < 0) break;

        /* Enforce SO_PEERCRED UID check on privileged human & policy channels */
        if (role == QWM_CHAN_HUMAN || role == QWM_CHAN_POLICY) {
            uid_t peer = (uid_t)-1;
            if (qwm_unix_peer_uid(cfd, &peer) != QWM_OK || (peer != d->owner_uid && peer != 0u)) {
                close(cfd);
                continue;
            }
        }

        int slot = -1;
        for (uint32_t i = 0u; i < QWM_MAX_CLIENTS; i++) {
            if (d->clients[i].fd < 0) { slot = (int)i; break; }
        }
        if (slot < 0) {
            close(cfd);
            continue;
        }
        d->clients[slot].fd = cfd;
        d->clients[slot].role = role;
        struct epoll_event ev = { .events = EPOLLIN, .data.fd = cfd };
        if (epoll_ctl(d->epfd, EPOLL_CTL_ADD, cfd, &ev) != 0) {
            close(cfd);
            d->clients[slot].fd = -1;
            d->clients[slot].role = QWM_CHAN_NONE;
        }
    }
}

int main(int argc, char **argv) {
    const char *display = getenv("DISPLAY");
    const char *run_dir = "/tmp/qwm";
    const char *scripts_dir = "./scripts";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--display") == 0 && i + 1 < argc) display = argv[++i];
        else if (strcmp(argv[i], "--run-dir") == 0 && i + 1 < argc) run_dir = argv[++i];
        else if (strcmp(argv[i], "--scripts-dir") == 0 && i + 1 < argc) scripts_dir = argv[++i];
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    (void)mkdir(run_dir, 0755);

    qwmd_state_t *d = calloc(1u, sizeof(*d));
    if (!d) return 1;
    d->owner_uid = getuid();
    strncpy(d->run_dir, run_dir, sizeof(d->run_dir) - 1u);
    strncpy(d->scripts_dir, scripts_dir, sizeof(d->scripts_dir) - 1u);
    for (uint32_t i = 0u; i < QWM_MAX_CLIENTS; i++) d->clients[i].fd = -1;
    for (uint32_t i = 0u; i < QWM_MAX_PENDING_SETTLES; i++) d->settles[i].client_fd = -1;

    qwm_redact_init(&d->redact);
    qwm_handles_init(&d->handles);
    qwm_idle_init(&d->idle);
    qwm_takeover_init(&d->takeover);

    qwm_x11_callbacks_t cbs = {
        .userdata = d,
        .on_damage = cb_on_damage,
        .on_window_gone = cb_on_window_gone,
        .on_geom_change = cb_on_geom_change,
        .should_subtract_damage = cb_should_subtract_damage
    };
    d->x11 = qwm_x11_open(display, &cbs);
    if (!d->x11) {
        fprintf(stderr, "qwmd: failed to connect to X11 display '%s'\n", display ? display : "(null)");
        free(d);
        return 1;
    }
    qwm_input_router_init(&d->router, qwm_x11_mpx_available(d->x11));

    char agent_sock[300], policy_sock[300];
    snprintf(agent_sock, sizeof(agent_sock), "%s/agent.sock", d->run_dir);
    snprintf(d->human_sock, sizeof(d->human_sock), "%s/human.sock", d->run_dir);
    snprintf(policy_sock, sizeof(policy_sock), "%s/policy.sock", d->run_dir);

    d->listen_agent  = qwm_unix_listen(agent_sock, 0660);
    d->listen_human  = qwm_unix_listen(d->human_sock, 0600);
    d->listen_policy = qwm_unix_listen(policy_sock, 0600);
    d->tfd = qwm_timerfd_create_mono();
    d->epfd = epoll_create1(EPOLL_CLOEXEC);

    if (d->listen_agent < 0 || d->listen_human < 0 || d->listen_policy < 0 || d->tfd < 0 || d->epfd < 0) {
        fprintf(stderr, "qwmd: failed to initialize IPC/epoll/timerfd\n");
        qwm_x11_close(d->x11);
        free(d);
        return 1;
    }

    int xfd = qwm_x11_fd(d->x11);
    int watch_fds[5] = { xfd, d->tfd, d->listen_agent, d->listen_human, d->listen_policy };
    for (int i = 0; i < 5; i++) {
        struct epoll_event ev = { .events = EPOLLIN, .data.fd = watch_fds[i] };
        if (epoll_ctl(d->epfd, EPOLL_CTL_ADD, watch_fds[i], &ev) != 0) {
            fprintf(stderr, "qwmd: epoll_ctl failed\n");
            qwm_x11_close(d->x11);
            free(d);
            return 1;
        }
    }

    /* Drain any startup X11 events before entering idle wait */
    uint64_t dc0 = 0u;
    d->x11_events += qwm_x11_poll_events(d->x11, &dc0);
    d->damage_events += dc0;

    struct epoll_event events[32];
    while (g_running) {
        /* Demand-driven: block indefinitely (-1) when idle -> 0 periodic wakeups! */
        int n = epoll_wait(d->epfd, events, 32, -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        d->epoll_wakeups += 1u;

        for (int i = 0; i < n; i++) {
            int fd = events[i].data.fd;
            if (fd == xfd) {
                uint64_t dc = 0u;
                d->x11_events += qwm_x11_poll_events(d->x11, &dc);
                d->damage_events += dc;
            } else if (fd == d->tfd) {
                (void)qwm_timerfd_drain(d->tfd);
                uint64_t now_ns = qwm_now_ns();
                for (uint32_t k = 0u; k < QWM_MAX_PENDING_SETTLES; k++) {
                    if (d->settles[k].active) {
                        (void)qwm_settle_on_tick(&d->settles[k].fsm, now_ns);
                    }
                }
                flush_completed_settles(d);
            } else if (fd == d->listen_agent) {
                accept_client(d, d->listen_agent, QWM_CHAN_AGENT);
            } else if (fd == d->listen_human) {
                accept_client(d, d->listen_human, QWM_CHAN_HUMAN);
            } else if (fd == d->listen_policy) {
                accept_client(d, d->listen_policy, QWM_CHAN_POLICY);
            } else {
                for (uint32_t c = 0u; c < QWM_MAX_CLIENTS; c++) {
                    if (d->clients[c].fd == fd) {
                        handle_client_msg(d, &d->clients[c]);
                        break;
                    }
                }
            }
        }
    }

    (void)qwm_takeover_stop(&d->takeover);
    for (uint32_t c = 0u; c < QWM_MAX_CLIENTS; c++) {
        if (d->clients[c].fd >= 0) close(d->clients[c].fd);
    }
    close(d->listen_agent);
    close(d->listen_human);
    close(d->listen_policy);
    close(d->tfd);
    close(d->epfd);
    (void)unlink(agent_sock);
    (void)unlink(d->human_sock);
    (void)unlink(policy_sock);
    qwm_x11_close(d->x11);
    free(d);
    return 0;
}
