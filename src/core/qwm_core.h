#ifndef QWM_CORE_H
#define QWM_CORE_H

/*
 * Pure C17 Verified Core API
 * - Zero syscalls, zero X11 calls, zero heap allocation.
 * - Mechanically verified by Frama-C (WP + Eva) and CBMC.
 */

#include <stdint.h>
#include <stddef.h>
#include "qwm/qwm_types.h"
#include "qwm/qwm_proto.h"

/* =========================================================================
 * 1. Protocol Framing & Bounds Validation (src/core/qwm_proto.c)
 * ========================================================================= */

int qwm_proto_opcode_allowed(uint16_t opcode, qwm_channel_role_t role);

int qwm_proto_encode_hdr(const qwm_msg_hdr_t *hdr, uint8_t out[QWM_HDR_SIZE]);

int qwm_proto_decode_hdr(const uint8_t in[QWM_HDR_SIZE],
                         size_t in_len,
                         qwm_channel_role_t role,
                         qwm_msg_hdr_t *out);

int qwm_proto_validate_frame_len(uint32_t payload_len,
                                 uint32_t fd_count,
                                 size_t total_received);

/* =========================================================================
 * 2. Geometry, Framebuffer Arithmetic, Clipping, Tiling & Hit-Test
 *    (src/core/qwm_geom.c)
 * ========================================================================= */

int qwm_geom_calc_frame_layout(uint32_t w,
                               uint32_t h,
                               uint32_t bpp,
                               uint32_t *out_stride,
                               uint64_t *out_bytes);

int qwm_geom_pixel_offset(uint32_t x,
                          uint32_t y,
                          uint32_t w,
                          uint32_t h,
                          uint32_t stride,
                          uint32_t bpp,
                          uint64_t *out_offset);

int qwm_geom_clip_rect(qwm_rect_t rect,
                       uint32_t bounds_w,
                       uint32_t bounds_h,
                       qwm_u32_rect_t *out_clipped);

int qwm_geom_tile_layout(uint32_t count,
                         uint32_t cols,
                         uint32_t tile_w,
                         uint32_t tile_h,
                         uint32_t *out_atlas_w,
                         uint32_t *out_atlas_h,
                         uint64_t *out_bytes);

int qwm_geom_tile_slot_pos(uint32_t index,
                           uint32_t cols,
                           uint32_t tile_w,
                           uint32_t tile_h,
                           uint32_t *out_x,
                           uint32_t *out_y);

/* Hit-test: returns window_id of topmost mapped window covering (px, py), or 0. */
uint32_t qwm_geom_hit_test(const qwm_win_geom_t *wins,
                           uint32_t count,
                           int32_t px,
                           int32_t py);

/* =========================================================================
 * 3. Privacy Redaction Engine (src/core/qwm_redact.c)
 * ========================================================================= */

typedef struct qwm_mask_entry {
    uint32_t active;
    uint32_t mask_id;
    uint32_t window_id;
    qwm_rect_t rect;
    uint64_t policy_epoch;
    uint64_t geom_epoch;
    uint64_t expires_at_ns; /* 0 = no time expiry */
    qwm_redact_fail_policy_t fail_policy;
} qwm_mask_entry_t;

typedef struct qwm_secret_entry {
    uint32_t active;
    uint32_t len;
    char     bytes[QWM_MAX_SECRET_LEN];
} qwm_secret_entry_t;

typedef struct qwm_redact_registry {
    uint64_t policy_epoch;
    uint32_t mask_overflow;
    qwm_mask_entry_t   masks[QWM_MAX_MASKS];
    qwm_secret_entry_t secrets[QWM_MAX_SECRETS];
} qwm_redact_registry_t;

typedef enum qwm_redact_decision {
    QWM_REDACT_DECISION_ALLOW      = 0, /* Apply clipped masks (possibly 0 if non-sensitive) */
    QWM_REDACT_DECISION_FULL_MASK  = 1, /* Fail-closed: black out entire frame */
    QWM_REDACT_DECISION_REJECT     = 2  /* Fail-closed: reject frame output */
} qwm_redact_decision_t;

void qwm_redact_init(qwm_redact_registry_t *reg);

int qwm_redact_set_mask(qwm_redact_registry_t *reg,
                        uint32_t mask_id,
                        uint32_t window_id,
                        qwm_rect_t rect,
                        uint64_t geom_epoch,
                        uint64_t expires_at_ns,
                        qwm_redact_fail_policy_t fail_policy);

int qwm_redact_clear_window(qwm_redact_registry_t *reg, uint32_t window_id);

int qwm_redact_add_secret(qwm_redact_registry_t *reg, const char *secret, uint32_t len);

qwm_redact_decision_t qwm_redact_evaluate(const qwm_redact_registry_t *reg,
                                          uint32_t window_id,
                                          uint64_t current_geom_epoch,
                                          uint64_t now_ns,
                                          uint32_t *out_active_masks);

int qwm_redact_fill_rect_u32(uint32_t *pixels,
                             uint32_t frame_w,
                             uint32_t frame_h,
                             qwm_u32_rect_t clip,
                             uint32_t fill_pixel);

int qwm_redact_apply_frame(const qwm_redact_registry_t *reg,
                           uint32_t window_id,
                           uint64_t current_geom_epoch,
                           uint64_t now_ns,
                           uint32_t *pixels,
                           uint32_t frame_w,
                           uint32_t frame_h,
                           uint32_t *out_masks_applied,
                           uint32_t *out_full_masked);

void qwm_redact_zero_buffer(uint8_t *buf, size_t len);

/* Scrub any registered secret substring from NUL-terminated text buffer in-place */
uint32_t qwm_redact_scrub_text(const qwm_redact_registry_t *reg,
                               char *text,
                               uint32_t buf_cap);

/* =========================================================================
 * 4. Formal State Machines: Handles, Idle/Observers, Input Ownership,
 *    Settle Wait, and Snapshot Lifecycle (src/core/qwm_state.c)
 * ========================================================================= */

/* 4.1 Handle lifecycle */
typedef struct qwm_handle_slot {
    qwm_handle_state_t state;
    qwm_buf_class_t    buf_class;
    uint32_t           refcount;
    uint32_t           owner_wid;
    uint64_t           generation;
    uint64_t           byte_size;
} qwm_handle_slot_t;

typedef struct qwm_handle_table {
    qwm_handle_slot_t slots[QWM_MAX_HANDLES];
    uint64_t          next_generation;
} qwm_handle_table_t;

void qwm_handles_init(qwm_handle_table_t *tbl);
int  qwm_handle_alloc(qwm_handle_table_t *tbl, qwm_buf_class_t cls, uint32_t wid, uint64_t byte_size, uint32_t *out_idx, uint64_t *out_gen);
int  qwm_handle_map(qwm_handle_table_t *tbl, uint32_t idx, uint64_t gen, qwm_channel_role_t role);
int  qwm_handle_unmap(qwm_handle_table_t *tbl, uint32_t idx, uint64_t gen);
int  qwm_handle_free(qwm_handle_table_t *tbl, uint32_t idx, uint64_t gen);

/* 4.2 Observer & Zero-Idle-Wakeup FSM */
typedef struct qwm_idle_fsm {
    uint32_t active_observers;
    uint32_t pending_settles;
    uint32_t takeover_active;
    uint64_t next_deadline_ns; /* 0 = disarmed */
} qwm_idle_fsm_t;

void qwm_idle_init(qwm_idle_fsm_t *fsm);
int  qwm_idle_should_arm_timer(const qwm_idle_fsm_t *fsm);
int  qwm_idle_should_capture_on_damage(const qwm_idle_fsm_t *fsm);
int  qwm_idle_is_quiescent(const qwm_idle_fsm_t *fsm);

/* 4.3 Multi-device Input Ownership FSM */
typedef struct qwm_input_slot {
    uint32_t         in_use;
    uint32_t         device_id;
    uint32_t         bound_window_id;
    qwm_focus_mode_t focus_mode;
} qwm_input_slot_t;

typedef struct qwm_input_router {
    qwm_input_slot_t slots[QWM_MAX_INPUT_SLOTS];
    uint32_t         mpx_supported;
    uint64_t         mpx_dispatches;
    uint64_t         single_focus_fallbacks;
} qwm_input_router_t;

void qwm_input_router_init(qwm_input_router_t *r, uint32_t mpx_supported);
int  qwm_input_bind_slot(qwm_input_router_t *r, uint32_t slot_id, uint32_t device_id, uint32_t window_id, qwm_focus_mode_t mode);
int  qwm_input_route(qwm_input_router_t *r, uint32_t slot_id, uint32_t target_window_id, uint32_t *out_device_id, qwm_focus_mode_t *out_mode);
void qwm_input_release_window(qwm_input_router_t *r, uint32_t window_id);

/* 4.4 act_and_wait_settle FSM */
typedef enum qwm_settle_phase {
    QWM_SP_IDLE       = 0,
    QWM_SP_ARMED      = 1,
    QWM_SP_QUIET_WAIT = 2,
    QWM_SP_DONE       = 3
} qwm_settle_phase_t;

typedef struct qwm_settle_fsm {
    qwm_settle_phase_t   phase;
    qwm_settle_outcome_t outcome;
    uint32_t             window_id;
    uint32_t             damage_count;
    uint64_t             quiet_window_ns;
    uint64_t             timeout_ns;
    uint64_t             start_ns;
    uint64_t             first_change_ns;
    uint64_t             last_change_ns;
    uint64_t             done_ns;
} qwm_settle_fsm_t;

int      qwm_settle_arm(qwm_settle_fsm_t *s, uint32_t window_id, uint64_t now_ns, uint32_t quiet_window_ms, uint32_t timeout_ms);
int      qwm_settle_on_damage(qwm_settle_fsm_t *s, uint32_t window_id, uint64_t now_ns);
int      qwm_settle_on_window_gone(qwm_settle_fsm_t *s, uint32_t window_id, uint64_t now_ns);
int      qwm_settle_on_tick(qwm_settle_fsm_t *s, uint64_t now_ns);
uint64_t qwm_settle_next_deadline_ns(const qwm_settle_fsm_t *s);

#endif /* QWM_CORE_H */
