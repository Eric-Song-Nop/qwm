/*
 * src/client/qwm_client.c — Minimal libc-only C17 client implementation
 */
#include "qwm/qwm_client.h"
#include "core/qwm_core.h"
#include "sys/qwm_sys.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

struct qwm_client {
    int      fd;
    uint32_t next_req_id;
};

static int client_rpc(qwm_client_t *c,
                      qwm_opcode_t opcode,
                      const void *req,
                      size_t req_len,
                      void *rep,
                      size_t rep_cap,
                      int *out_fd) {
    if (!c || c->fd < 0) {
        return QWM_ERR_INVAL;
    }
    qwm_msg_hdr_t hdr = {
        .magic       = QWM_PROTO_MAGIC,
        .version     = QWM_PROTO_VERSION,
        .opcode      = (uint16_t)opcode,
        .flags       = 0u,
        .req_id      = ++c->next_req_id,
        .payload_len = (uint32_t)req_len,
        .fd_count    = 0u
    };
    int rc = qwm_ipc_send_msg(c->fd, &hdr, req, req_len, NULL, 0u);
    if (rc != QWM_OK) {
        return rc;
    }

    qwm_msg_hdr_t rhdr;
    int fds[QWM_MAX_FDS] = { -1, -1 };
    uint32_t fdc = 0u;
    rc = qwm_ipc_recv_msg(c->fd, QWM_CHAN_NONE, &rhdr, rep, rep_cap,
                          fds, QWM_MAX_FDS, &fdc);
    if (rc != QWM_OK) {
        return rc;
    }
    if (out_fd) {
        *out_fd = (fdc > 0u) ? fds[0] : -1;
        for (uint32_t i = 1u; i < fdc; i++) close(fds[i]);
    } else {
        for (uint32_t i = 0u; i < fdc; i++) close(fds[i]);
    }
    if (rhdr.opcode != (uint16_t)(opcode | QWM_OP_REPLY_BIT) || rhdr.req_id != hdr.req_id) {
        if (out_fd && *out_fd >= 0) { close(*out_fd); *out_fd = -1; }
        return QWM_ERR_PROTO;
    }
    if (rep && rep_cap >= sizeof(qwm_reply_base_t) && rhdr.payload_len >= sizeof(qwm_reply_base_t)) {
        const qwm_reply_base_t *base = (const qwm_reply_base_t *)rep;
        return base->status;
    }
    return QWM_OK;
}

qwm_client_t *qwm_client_connect(const char *sock_path) {
    int fd = qwm_unix_connect(sock_path);
    if (fd < 0) return NULL;
    qwm_client_t *c = calloc(1u, sizeof(*c));
    if (!c) {
        close(fd);
        return NULL;
    }
    c->fd = fd;
    c->next_req_id = 0u;
    return c;
}

void qwm_client_close(qwm_client_t *c) {
    if (!c) return;
    if (c->fd >= 0) close(c->fd);
    free(c);
}

int qwm_client_ping(qwm_client_t *c) {
    qwm_reply_base_t rep;
    memset(&rep, 0, sizeof(rep));
    return client_rpc(c, QWM_OP_PING, NULL, 0u, &rep, sizeof(rep), NULL);
}

int qwm_client_get_stats(qwm_client_t *c, qwm_stats_reply_t *out) {
    if (!out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    return client_rpc(c, QWM_OP_GET_STATS, NULL, 0u, out, sizeof(*out), NULL);
}

int qwm_client_list_windows(qwm_client_t *c, qwm_list_windows_reply_t *out) {
    if (!out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    return client_rpc(c, QWM_OP_LIST_WINDOWS, NULL, 0u, out, sizeof(*out), NULL);
}

static int map_frame_view(int fd, const qwm_frame_reply_t *meta, qwm_frame_view_t *out) {
    memset(out, 0, sizeof(*out));
    out->fd = -1;
    out->meta = *meta;
    if (fd < 0 || meta->byte_size == 0u) {
        return QWM_ERR_IO;
    }
    void *ptr = mmap(NULL, (size_t)meta->byte_size, PROT_READ, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        return QWM_ERR_NOMEM;
    }
    out->fd = fd;
    out->pixels = (const uint32_t *)ptr;
    out->map_size = (size_t)meta->byte_size;
    return QWM_OK;
}

int qwm_client_capture_window(qwm_client_t *c, uint32_t window_id, qwm_frame_view_t *out) {
    if (!out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    out->fd = -1;
    qwm_capture_req_t req = { .window_id = window_id, .flags = 0u };
    qwm_frame_reply_t rep;
    memset(&rep, 0, sizeof(rep));
    int fd = -1;
    int rc = client_rpc(c, QWM_OP_CAPTURE_WINDOW, &req, sizeof(req), &rep, sizeof(rep), &fd);
    if (rc != QWM_OK) {
        if (fd >= 0) close(fd);
        out->meta = rep;
        return rc;
    }
    return map_frame_view(fd, &rep, out);
}

int qwm_client_capture_tile(qwm_client_t *c, const qwm_tile_req_t *req, qwm_frame_view_t *out) {
    if (!req || !out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    out->fd = -1;
    qwm_frame_reply_t rep;
    memset(&rep, 0, sizeof(rep));
    int fd = -1;
    int rc = client_rpc(c, QWM_OP_CAPTURE_TILE, req, sizeof(*req), &rep, sizeof(rep), &fd);
    if (rc != QWM_OK) {
        if (fd >= 0) close(fd);
        out->meta = rep;
        return rc;
    }
    return map_frame_view(fd, &rep, out);
}

void qwm_frame_view_unmap(qwm_frame_view_t *view) {
    if (!view) return;
    if (view->pixels && view->map_size > 0u) {
        munmap((void *)(uintptr_t)view->pixels, view->map_size);
    }
    if (view->fd >= 0) {
        close(view->fd);
    }
    view->pixels = NULL;
    view->map_size = 0u;
    view->fd = -1;
}

int qwm_client_input_inject(qwm_client_t *c, const qwm_input_req_t *req, qwm_input_reply_t *out) {
    if (!req || !out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    return client_rpc(c, QWM_OP_INPUT_INJECT, req, sizeof(*req), out, sizeof(*out), NULL);
}

int qwm_client_act_and_wait_settle(qwm_client_t *c,
                                   const qwm_settle_req_t *req,
                                   qwm_settle_reply_t *out,
                                   qwm_frame_view_t *out_frame) {
    if (!req || !out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    if (out_frame) {
        memset(out_frame, 0, sizeof(*out_frame));
        out_frame->fd = -1;
    }
    int fd = -1;
    int rc = client_rpc(c, QWM_OP_ACT_AND_WAIT_SETTLE, req, sizeof(*req), out, sizeof(*out), &fd);
    if (rc == QWM_OK && out_frame && fd >= 0 && out->frame.byte_size > 0u) {
        return map_frame_view(fd, &out->frame, out_frame);
    }
    if (fd >= 0) close(fd);
    return rc;
}

int qwm_client_get_anchors(qwm_client_t *c, const qwm_anchors_req_t *req, qwm_anchors_reply_t *out) {
    if (!req || !out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    return client_rpc(c, QWM_OP_GET_ANCHORS, req, sizeof(*req), out, sizeof(*out), NULL);
}

int qwm_client_click_anchor(qwm_client_t *c, const qwm_click_anchor_req_t *req, qwm_click_anchor_reply_t *out) {
    if (!req || !out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    return client_rpc(c, QWM_OP_CLICK_ANCHOR, req, sizeof(*req), out, sizeof(*out), NULL);
}

int qwm_client_policy_set_mask(qwm_client_t *c, const qwm_policy_mask_req_t *req, qwm_policy_reply_t *out) {
    if (!req || !out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    return client_rpc(c, QWM_OP_POLICY_SET_MASK, req, sizeof(*req), out, sizeof(*out), NULL);
}

int qwm_client_policy_clear_mask(qwm_client_t *c, uint32_t window_id, qwm_policy_reply_t *out) {
    if (!out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    qwm_policy_mask_req_t req;
    memset(&req, 0, sizeof(req));
    req.window_id = window_id;
    return client_rpc(c, QWM_OP_POLICY_CLEAR_MASK, &req, sizeof(req), out, sizeof(*out), NULL);
}

int qwm_client_policy_add_secret(qwm_client_t *c, const char *secret, qwm_policy_reply_t *out) {
    if (!secret || !out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    qwm_policy_secret_req_t req;
    memset(&req, 0, sizeof(req));
    size_t slen = strlen(secret);
    if (slen == 0u || slen >= QWM_MAX_SECRET_LEN) return QWM_ERR_INVAL;
    req.len = (uint32_t)slen;
    memcpy(req.secret, secret, slen);
    return client_rpc(c, QWM_OP_POLICY_ADD_SECRET, &req, sizeof(req), out, sizeof(*out), NULL);
}

int qwm_client_takeover_start(qwm_client_t *c, const qwm_takeover_req_t *req, qwm_takeover_reply_t *out) {
    if (!req || !out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    return client_rpc(c, QWM_OP_TAKEOVER_START, req, sizeof(*req), out, sizeof(*out), NULL);
}

int qwm_client_takeover_stop(qwm_client_t *c, qwm_takeover_reply_t *out) {
    if (!out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    return client_rpc(c, QWM_OP_TAKEOVER_STOP, NULL, 0u, out, sizeof(*out), NULL);
}

int qwm_client_takeover_status(qwm_client_t *c, qwm_takeover_reply_t *out) {
    if (!out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    return client_rpc(c, QWM_OP_TAKEOVER_STATUS, NULL, 0u, out, sizeof(*out), NULL);
}

int qwm_client_snapshot_save(qwm_client_t *c, const qwm_snapshot_req_t *req, qwm_snapshot_reply_t *out) {
    if (!req || !out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    return client_rpc(c, QWM_OP_SNAPSHOT_SAVE, req, sizeof(*req), out, sizeof(*out), NULL);
}

int qwm_client_snapshot_restore(qwm_client_t *c, const qwm_snapshot_req_t *req, qwm_snapshot_reply_t *out) {
    if (!req || !out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    return client_rpc(c, QWM_OP_SNAPSHOT_RESTORE, req, sizeof(*req), out, sizeof(*out), NULL);
}

int qwm_client_snapshot_branch(qwm_client_t *c, const qwm_snapshot_req_t *req, qwm_snapshot_reply_t *out) {
    if (!req || !out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    return client_rpc(c, QWM_OP_SNAPSHOT_BRANCH, req, sizeof(*req), out, sizeof(*out), NULL);
}

int qwm_client_snapshot_status(qwm_client_t *c, qwm_snapshot_reply_t *out) {
    if (!out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    return client_rpc(c, QWM_OP_SNAPSHOT_STATUS, NULL, 0u, out, sizeof(*out), NULL);
}
