#ifndef QWM_PROTO_H
#define QWM_PROTO_H

#include <stdint.h>
#include "qwm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum qwm_opcode {
    QWM_OP_PING               = 0x01,
    QWM_OP_GET_STATS          = 0x02,
    QWM_OP_LIST_WINDOWS       = 0x03,
    QWM_OP_CAPTURE_WINDOW     = 0x04,
    QWM_OP_CAPTURE_TILE       = 0x05,
    QWM_OP_INPUT_INJECT       = 0x06,
    QWM_OP_ACT_AND_WAIT_SETTLE = 0x07,
    QWM_OP_GET_ANCHORS        = 0x08,
    QWM_OP_CLICK_ANCHOR       = 0x09,

    /* Policy-only opcodes (policy.sock) */
    QWM_OP_POLICY_SET_MASK    = 0x10,
    QWM_OP_POLICY_CLEAR_MASK  = 0x11,
    QWM_OP_POLICY_ADD_SECRET  = 0x12,
    QWM_OP_POLICY_SET_MODE    = 0x13,

    /* Human / Policy takeover opcodes */
    QWM_OP_TAKEOVER_START     = 0x20,
    QWM_OP_TAKEOVER_STOP      = 0x21,
    QWM_OP_TAKEOVER_STATUS    = 0x22,

    /* Policy snapshot / speculative branch opcodes */
    QWM_OP_SNAPSHOT_SAVE      = 0x30,
    QWM_OP_SNAPSHOT_RESTORE   = 0x31,
    QWM_OP_SNAPSHOT_BRANCH    = 0x32,
    QWM_OP_SNAPSHOT_STATUS    = 0x33,

    /* Reply bit */
    QWM_OP_REPLY_BIT          = 0x8000
} qwm_opcode_t;

/* Fixed 24-byte little-endian message header */
typedef struct qwm_msg_hdr {
    uint32_t magic;
    uint16_t version;
    uint16_t opcode;
    uint32_t flags;
    uint32_t req_id;
    uint32_t payload_len;
    uint32_t fd_count;
} qwm_msg_hdr_t;

/* Generic status reply prefix */
typedef struct qwm_reply_base {
    int32_t  status;
    uint32_t flags;
} qwm_reply_base_t;

/* Stats reply */
typedef struct qwm_stats_reply {
    int32_t  status;
    uint32_t flags;
    uint64_t epoll_wakeups;
    uint64_t x11_events;
    uint64_t damage_events;
    uint64_t ipc_requests;
    uint64_t frames_captured_agent;
    uint64_t frames_captured_human;
    uint64_t redact_rejects;
    uint64_t redact_full_masks;
    uint64_t mpx_inputs;
    uint64_t single_focus_fallbacks;
    uint64_t anchor_occluded_aborts;
    uint64_t anchor_stale_aborts;
    uint32_t active_observers;
    uint32_t pending_settles;
    uint32_t takeover_active;
    uint32_t managed_windows;
    uint32_t timer_armed;
    uint32_t shm_available;
    uint32_t mpx_available;
    uint32_t sync_available;
} qwm_stats_reply_t;

/* Window info entry */
typedef struct qwm_win_info {
    uint32_t window_id;
    uint32_t transient_for;
    int32_t  x;
    int32_t  y;
    uint32_t w;
    uint32_t h;
    uint32_t z_index;
    uint32_t mapped;
    uint32_t focus_mode;
    uint32_t sensitive;
    uint64_t geom_epoch;
    uint64_t damage_seq;
    char     title[64];
    char     wm_class[32];
} qwm_win_info_t;

typedef struct qwm_list_windows_reply {
    int32_t  status;
    uint32_t flags;
    uint32_t count;
    uint32_t reserved;
    qwm_win_info_t windows[QWM_MAX_WINDOWS];
} qwm_list_windows_reply_t;

/* Capture window request & reply (reply carries 1 memfd via SCM_RIGHTS) */
typedef struct qwm_capture_req {
    uint32_t window_id; /* 0 = first mapped window */
    uint32_t flags;
} qwm_capture_req_t;

typedef struct qwm_frame_reply {
    int32_t  status;
    uint32_t flags;
    uint32_t window_id;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t bpp;
    uint32_t masks_applied;
    uint64_t byte_size;
    uint64_t geom_epoch;
    uint64_t policy_epoch;
    uint64_t damage_seq;
    uint64_t capture_ns;
    uint32_t copy_count;
    uint32_t buf_class;
} qwm_frame_reply_t;

/* Tile capture request */
typedef struct qwm_tile_req {
    uint32_t count;
    uint32_t cols;
    uint32_t tile_w;
    uint32_t tile_h;
    uint32_t window_ids[QWM_MAX_TILE_WINS];
} qwm_tile_req_t;

/* Input action */
typedef struct qwm_input_req {
    uint32_t window_id;
    uint32_t slot_id;     /* 0..QWM_MAX_INPUT_SLOTS-1 virtual agent device */
    uint32_t kind;        /* qwm_input_kind_t */
    int32_t  x;           /* window-relative x */
    int32_t  y;           /* window-relative y */
    uint32_t button;      /* 1=left, 2=middle, 3=right */
    uint32_t keysym;      /* X11 keysym for QWM_INPUT_KEY */
    uint32_t press;       /* 1=press, 0=release, 2=click/tap */
    uint32_t text_len;
    char     text[64];    /* ASCII text for QWM_INPUT_TEXT_ASCII */
} qwm_input_req_t;

typedef struct qwm_input_reply {
    int32_t  status;
    uint32_t flags;
    uint32_t focus_mode;
    uint32_t slot_id;
    uint64_t inject_ns;
} qwm_input_reply_t;

/* act_and_wait_settle request & reply */
typedef struct qwm_settle_req {
    qwm_input_req_t action;
    uint32_t quiet_window_ms;
    uint32_t timeout_ms;
    uint32_t capture_frame; /* 1 = also return sealed memfd of settled frame */
    uint32_t reserved;
} qwm_settle_req_t;

typedef struct qwm_settle_reply {
    int32_t  status;
    uint32_t flags;
    uint32_t outcome;       /* qwm_settle_outcome_t */
    uint32_t damage_count;
    uint64_t start_ns;
    uint64_t first_change_ns;
    uint64_t last_change_ns;
    uint64_t done_ns;
    qwm_frame_reply_t frame; /* populated if capture_frame == 1 && status == QWM_OK */
} qwm_settle_reply_t;

/* Privacy policy requests (policy.sock only) */
typedef struct qwm_policy_mask_req {
    uint32_t window_id;
    uint32_t mask_id;
    int32_t  x;
    int32_t  y;
    uint32_t w;
    uint32_t h;
    uint32_t ttl_ms;        /* 0 = non-expiring until geometry change or clear */
    uint32_t fail_policy;   /* qwm_redact_fail_policy_t */
    uint32_t relative;      /* 1 = window-relative coords */
    uint32_t reserved;
} qwm_policy_mask_req_t;

typedef struct qwm_policy_secret_req {
    uint32_t len;
    char     secret[QWM_MAX_SECRET_LEN];
} qwm_policy_secret_req_t;

typedef struct qwm_policy_reply {
    int32_t  status;
    uint32_t flags;
    uint64_t policy_epoch;
    uint32_t active_masks;
    uint32_t active_secrets;
} qwm_policy_reply_t;

/* Semantic Anchor structures */
typedef struct qwm_anchor {
    uint32_t anchor_id;
    uint32_t window_id;
    int32_t  x;          /* root-relative */
    int32_t  y;
    uint32_t w;
    uint32_t h;
    int32_t  click_x;    /* root-relative center */
    int32_t  click_y;
    int32_t  win_click_x;/* window-relative center */
    int32_t  win_click_y;
    uint64_t geom_epoch;
    uint64_t z_epoch;
    uint32_t occluded;   /* 1 if hit-test says another window is on top */
    uint32_t occluder_wid;
    uint32_t source;     /* 1=X11, 2=AT-SPI2, 3=CDP */
    uint32_t reserved;
    char     role[24];
    char     name[64];   /* Scrubbed for agent.sock */
} qwm_anchor_t;

typedef struct qwm_anchors_req {
    uint32_t window_id;  /* 0 = all visible windows */
    uint32_t cdp_port;   /* 0 = skip CDP */
} qwm_anchors_req_t;

typedef struct qwm_anchors_reply {
    int32_t  status;
    uint32_t flags;
    uint32_t count;
    uint32_t atspi_available;
    uint32_t cdp_available;
    uint32_t reserved;
    uint64_t z_epoch;
    qwm_anchor_t anchors[QWM_MAX_ANCHORS];
} qwm_anchors_reply_t;

typedef struct qwm_click_anchor_req {
    uint32_t window_id;
    int32_t  root_x;
    int32_t  root_y;
    uint64_t expected_geom_epoch;
    uint64_t expected_z_epoch;
    uint32_t button;
    uint32_t slot_id;
} qwm_click_anchor_req_t;

typedef struct qwm_click_anchor_reply {
    int32_t  status;
    uint32_t flags;
    uint32_t hit_window_id;
    uint32_t reserved;
    uint64_t current_geom_epoch;
    uint64_t current_z_epoch;
} qwm_click_anchor_reply_t;

/* Human takeover (on-demand WebRTC/stream) */
typedef struct qwm_takeover_req {
    uint32_t port;       /* 0 = default 8765 */
    uint32_t fps;        /* 0 = default 15 */
    char     bind_addr[32];
} qwm_takeover_req_t;

typedef struct qwm_takeover_reply {
    int32_t  status;
    uint32_t flags;
    uint32_t active;
    uint32_t port;
    int32_t  sidecar_pid;
    uint32_t reserved;
    char     url[96];
} qwm_takeover_reply_t;

/* Snapshot / Restore / Speculative Branch */
typedef struct qwm_snapshot_req {
    int32_t  target_pid;      /* PID to checkpoint (or 0 for managed child) */
    uint32_t incremental;     /* 1 = use pre-dump/track-mem delta */
    char     snap_id[48];
    char     base_id[48];     /* parent snapshot ID for incremental or branch */
    char     workdir[128];    /* CoW overlay workdir for branch isolation */
    char     cmd[128];        /* optional branch probe command */
} qwm_snapshot_req_t;

typedef struct qwm_snapshot_reply {
    int32_t  status;
    uint32_t flags;
    int32_t  restored_pid;
    uint32_t backend;         /* 1=CRIU, 2=QEMU/KVM */
    uint64_t dump_bytes;
    uint64_t delta_bytes;
    uint64_t elapsed_us;
    char     detail[128];
} qwm_snapshot_reply_t;

#ifdef __cplusplus
}
#endif

#endif /* QWM_PROTO_H */
