#ifndef QWM_TYPES_H
#define QWM_TYPES_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QWM_PROTO_MAGIC       0x51574D31u /* "QWM1" */
#define QWM_PROTO_VERSION     1u
#define QWM_HDR_SIZE          24u

#define QWM_MAX_DIM           16384u
#define QWM_BPP               4u
#define QWM_MAX_PAYLOAD_BYTES 65536u
#define QWM_MAX_FDS           2u
#ifndef QWM_MAX_WINDOWS
#define QWM_MAX_WINDOWS       64u
#endif
#ifndef QWM_MAX_MASKS
#define QWM_MAX_MASKS         32u
#endif
#ifndef QWM_MAX_SECRETS
#define QWM_MAX_SECRETS       16u
#endif
#ifndef QWM_MAX_SECRET_LEN
#define QWM_MAX_SECRET_LEN    64u
#endif
#define QWM_MAX_ANCHORS       128u
#ifndef QWM_MAX_INPUT_SLOTS
#define QWM_MAX_INPUT_SLOTS   16u
#endif
#ifndef QWM_MAX_HANDLES
#define QWM_MAX_HANDLES       64u
#endif
#define QWM_MAX_TILE_WINS     16u
#define QWM_REDACT_FILL_PIXEL 0xFF000000u /* Opaque black (BGRA/ARGB) */

typedef enum qwm_status {
    QWM_OK                =  0,
    QWM_ERR_INVAL         = -1,
    QWM_ERR_PROTO         = -2,
    QWM_ERR_OVERFLOW      = -3,
    QWM_ERR_EPERM         = -4,
    QWM_ERR_NOENT         = -5,
    QWM_ERR_PRIVACY_STALE = -6,
    QWM_ERR_OCCLUDED      = -7,
    QWM_ERR_STALE_ANCHOR  = -8,
    QWM_ERR_UNSUPPORTED   = -9,
    QWM_ERR_BUSY          = -10,
    QWM_ERR_NOMEM         = -11,
    QWM_ERR_IO            = -12,
    QWM_ERR_X11           = -13
} qwm_status_t;

typedef enum qwm_channel_role {
    QWM_CHAN_NONE   = 0,
    QWM_CHAN_AGENT  = 1,
    QWM_CHAN_HUMAN  = 2,
    QWM_CHAN_POLICY = 3
} qwm_channel_role_t;

typedef enum qwm_buf_class {
    QWM_BUF_NONE           = 0,
    QWM_BUF_AGENT_REDACTED = 1,
    QWM_BUF_HUMAN_RAW      = 2
} qwm_buf_class_t;

typedef enum qwm_handle_state {
    QWM_HANDLE_UNUSED    = 0,
    QWM_HANDLE_ALLOCATED = 1,
    QWM_HANDLE_MAPPED    = 2,
    QWM_HANDLE_RETIRED   = 3
} qwm_handle_state_t;

typedef enum qwm_settle_outcome {
    QWM_SETTLE_PENDING        = 0,
    QWM_SETTLE_OBSERVED_QUIET = 1, /* Pixel quiet observed (NOT proof of app logical completion) */
    QWM_SETTLE_NO_CHANGE      = 2, /* Zero XDamage observed before timeout */
    QWM_SETTLE_TIMEOUT        = 3, /* Damage observed, never stayed quiet for quiet_window_ms */
    QWM_SETTLE_WINDOW_GONE    = 4  /* Target window destroyed/unmapped during wait */
} qwm_settle_outcome_t;

typedef enum qwm_focus_mode {
    QWM_FOCUS_UNKNOWN         = 0,
    QWM_FOCUS_MPX             = 1,
    QWM_FOCUS_FALLBACK_SINGLE = 2
} qwm_focus_mode_t;

typedef enum qwm_redact_fail_policy {
    QWM_FAIL_REJECT    = 0, /* Reject frame export with QWM_ERR_PRIVACY_STALE */
    QWM_FAIL_FULL_MASK = 1  /* Expand mask to entire window (fail-closed) */
} qwm_redact_fail_policy_t;

typedef enum qwm_input_kind {
    QWM_INPUT_NOOP           = 0,
    QWM_INPUT_POINTER_MOVE   = 1,
    QWM_INPUT_POINTER_BUTTON = 2, /* press + release click or explicit press/release */
    QWM_INPUT_KEY            = 3,
    QWM_INPUT_TEXT_ASCII     = 4,
    QWM_INPUT_SCROLL         = 5
} qwm_input_kind_t;

/* Reply flags */
#define QWM_FLAG_REDACTED       (1u << 0)
#define QWM_FLAG_FULL_MASKED    (1u << 1)
#define QWM_FLAG_FOCUS_DEGRADED (1u << 2)
#define QWM_FLAG_SHM_FALLBACK   (1u << 3)
#define QWM_FLAG_SYNC_FALLBACK  (1u << 4)

typedef struct qwm_rect {
    int32_t  x;
    int32_t  y;
    uint32_t w;
    uint32_t h;
} qwm_rect_t;

typedef struct qwm_u32_rect {
    uint32_t x;
    uint32_t y;
    uint32_t w;
    uint32_t h;
} qwm_u32_rect_t;

typedef struct qwm_win_geom {
    uint32_t window_id;
    int32_t  x;
    int32_t  y;
    uint32_t w;
    uint32_t h;
    uint32_t mapped;
    uint32_t z_index; /* Higher z_index is closer to front */
} qwm_win_geom_t;

#ifdef __cplusplus
}
#endif

#endif /* QWM_TYPES_H */
