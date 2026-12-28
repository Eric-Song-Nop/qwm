#ifndef QWM_EXT_H
#define QWM_EXT_H

#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#include "qwm/qwm_types.h"
#include "qwm/qwm_proto.h"
#include "core/qwm_core.h"
#include "x11/qwm_x11.h"

/* 1. On-demand human takeover sidecar (WebRTC / live raw stream) */
typedef struct qwm_takeover_state {
    uint32_t active;
    uint32_t port;
    uint32_t fps;
    pid_t    pid;
    char     url[96];
} qwm_takeover_state_t;

void qwm_takeover_init(qwm_takeover_state_t *st);
int  qwm_takeover_start(qwm_takeover_state_t *st,
                        const char *human_sock,
                        const char *scripts_dir,
                        const qwm_takeover_req_t *req);
int  qwm_takeover_stop(qwm_takeover_state_t *st);
void qwm_takeover_refresh(qwm_takeover_state_t *st);

/* 2. Semantic Anchor Fusion (X11 Z-order + hit-test + AT-SPI2 + CDP) */
int qwm_anchors_collect(qwm_x11_ctx_t *x11,
                        const qwm_redact_registry_t *redact,
                        qwm_channel_role_t role,
                        const char *scripts_dir,
                        const qwm_anchors_req_t *req,
                        qwm_anchors_reply_t *out);

/* 3. Snapshot / Hibernate / Restore / Speculative Branching (CRIU / KVM) */
int qwm_snapshot_probe(qwm_snapshot_reply_t *out);
int qwm_snapshot_save(const char *state_dir, const qwm_snapshot_req_t *req, qwm_snapshot_reply_t *out);
int qwm_snapshot_restore(const char *state_dir, const qwm_snapshot_req_t *req, qwm_snapshot_reply_t *out);
int qwm_snapshot_branch(const char *state_dir, const qwm_snapshot_req_t *req, qwm_snapshot_reply_t *out);

#endif /* QWM_EXT_H */
