#ifndef QWM_CLIENT_H
#define QWM_CLIENT_H

/*
 * Minimal C17 Client Library API for qwm (libc-only, zero X11 dependencies).
 */

#include <stdint.h>
#include <stddef.h>
#include "qwm/qwm_types.h"
#include "qwm/qwm_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct qwm_client qwm_client_t;

typedef struct qwm_frame_view {
    int               fd;
    const uint32_t   *pixels;    /* Read-only mmap of sealed memfd */
    size_t            map_size;
    qwm_frame_reply_t meta;
} qwm_frame_view_t;

qwm_client_t *qwm_client_connect(const char *sock_path);
void          qwm_client_close(qwm_client_t *c);

int qwm_client_ping(qwm_client_t *c);
int qwm_client_get_stats(qwm_client_t *c, qwm_stats_reply_t *out);
int qwm_client_list_windows(qwm_client_t *c, qwm_list_windows_reply_t *out);

int  qwm_client_capture_window(qwm_client_t *c, uint32_t window_id, qwm_frame_view_t *out);
int  qwm_client_capture_tile(qwm_client_t *c, const qwm_tile_req_t *req, qwm_frame_view_t *out);
void qwm_frame_view_unmap(qwm_frame_view_t *view);

int qwm_client_input_inject(qwm_client_t *c, const qwm_input_req_t *req, qwm_input_reply_t *out);
int qwm_client_act_and_wait_settle(qwm_client_t *c,
                                   const qwm_settle_req_t *req,
                                   qwm_settle_reply_t *out,
                                   qwm_frame_view_t *out_frame);

int qwm_client_get_anchors(qwm_client_t *c, const qwm_anchors_req_t *req, qwm_anchors_reply_t *out);
int qwm_client_click_anchor(qwm_client_t *c, const qwm_click_anchor_req_t *req, qwm_click_anchor_reply_t *out);

/* Policy channel operations */
int qwm_client_policy_set_mask(qwm_client_t *c, const qwm_policy_mask_req_t *req, qwm_policy_reply_t *out);
int qwm_client_policy_clear_mask(qwm_client_t *c, uint32_t window_id, qwm_policy_reply_t *out);
int qwm_client_policy_add_secret(qwm_client_t *c, const char *secret, qwm_policy_reply_t *out);

/* Human takeover operations */
int qwm_client_takeover_start(qwm_client_t *c, const qwm_takeover_req_t *req, qwm_takeover_reply_t *out);
int qwm_client_takeover_stop(qwm_client_t *c, qwm_takeover_reply_t *out);
int qwm_client_takeover_status(qwm_client_t *c, qwm_takeover_reply_t *out);

/* Snapshot / Restore / Branch operations */
int qwm_client_snapshot_save(qwm_client_t *c, const qwm_snapshot_req_t *req, qwm_snapshot_reply_t *out);
int qwm_client_snapshot_restore(qwm_client_t *c, const qwm_snapshot_req_t *req, qwm_snapshot_reply_t *out);
int qwm_client_snapshot_branch(qwm_client_t *c, const qwm_snapshot_req_t *req, qwm_snapshot_reply_t *out);
int qwm_client_snapshot_status(qwm_client_t *c, qwm_snapshot_reply_t *out);

#ifdef __cplusplus
}
#endif

#endif /* QWM_CLIENT_H */
