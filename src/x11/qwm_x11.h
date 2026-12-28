#ifndef QWM_X11_H
#define QWM_X11_H

#include <stdint.h>
#include <stddef.h>
#include <xcb/xcb.h>
#include <xcb/damage.h>
#include <xcb/shm.h>
#include "qwm/qwm_types.h"
#include "qwm/qwm_proto.h"

typedef struct qwm_x11_win {
    uint32_t           in_use;
    xcb_window_t       wid;
    xcb_window_t       transient_for;
    xcb_pixmap_t       pixmap;
    xcb_damage_damage_t damage;
    int32_t            x;
    int32_t            y;
    uint32_t           w;
    uint32_t           h;
    uint32_t           z_index;
    uint32_t           mapped;
    uint32_t           override_redirect;
    uint32_t           damage_dirty; /* 1 = damage received & NOT subtracted (suppresses idle wakeups!) */
    qwm_focus_mode_t   focus_mode;
    uint64_t           geom_epoch;
    uint64_t           damage_seq;
    char               title[64];
    char               wm_class[32];
} qwm_x11_win_t;

typedef struct qwm_x11_mpx_pair {
    uint32_t active;
    uint16_t master_ptr_id;
    uint16_t master_kbd_id;
} qwm_x11_mpx_pair_t;

typedef struct qwm_x11_ctx qwm_x11_ctx_t;

typedef struct qwm_x11_callbacks {
    void *userdata;
    void (*on_damage)(void *ud, uint32_t wid, uint64_t now_ns);
    void (*on_window_gone)(void *ud, uint32_t wid, uint64_t now_ns);
    void (*on_geom_change)(void *ud, uint32_t wid, uint64_t new_geom_epoch);
    int  (*should_subtract_damage)(void *ud, uint32_t wid);
} qwm_x11_callbacks_t;

qwm_x11_ctx_t *qwm_x11_open(const char *display_name, const qwm_x11_callbacks_t *cbs);
void           qwm_x11_close(qwm_x11_ctx_t *x);

int            qwm_x11_fd(const qwm_x11_ctx_t *x);
uint32_t       qwm_x11_shm_available(const qwm_x11_ctx_t *x);
uint32_t       qwm_x11_mpx_available(const qwm_x11_ctx_t *x);
uint32_t       qwm_x11_sync_available(const qwm_x11_ctx_t *x);
uint64_t       qwm_x11_z_epoch(const qwm_x11_ctx_t *x);
uint32_t       qwm_x11_managed_count(const qwm_x11_ctx_t *x);

/* Process all queued X11 events (non-blocking) */
uint64_t       qwm_x11_poll_events(qwm_x11_ctx_t *x, uint64_t *out_damage_cnt);

/* Refresh Z-order & geometry from X server */
void           qwm_x11_refresh_zorder(qwm_x11_ctx_t *x);

/* Window lookup & enumeration */
qwm_x11_win_t *qwm_x11_find_win(qwm_x11_ctx_t *x, uint32_t wid);
qwm_x11_win_t *qwm_x11_first_mapped(qwm_x11_ctx_t *x);
uint32_t       qwm_x11_list_windows(qwm_x11_ctx_t *x, qwm_win_info_t *out, uint32_t max_out);
uint32_t       qwm_x11_collect_geoms(qwm_x11_ctx_t *x, qwm_win_geom_t *out, uint32_t max_out);

/* Demand-only damage arming (subtract pending damage so next repaint triggers event) */
void           qwm_x11_arm_damage(qwm_x11_ctx_t *x, uint32_t wid);

/* XSync / round-trip barrier */
void           qwm_x11_sync_barrier(qwm_x11_ctx_t *x);

/* Capture single window into caller-provided RGBA32 buffer (or internal reusable MIT-SHM) */
int qwm_x11_capture_window_pixels(qwm_x11_ctx_t *x,
                                  uint32_t wid,
                                  uint32_t **out_pixels,
                                  uint32_t *out_w,
                                  uint32_t *out_h,
                                  uint32_t *out_stride,
                                  uint64_t *out_bytes,
                                  uint32_t *out_shm_fallback);

/* Ensure MPX device pair exists for slot_id; returns master pointer device id or 0 */
uint32_t qwm_x11_ensure_mpx_slot(qwm_x11_ctx_t *x, uint32_t slot_id);

/* Input injection (MPX targeted or explicit single-focus fallback) */
int qwm_x11_inject_input(qwm_x11_ctx_t *x,
                         const qwm_input_req_t *req,
                         uint32_t mpx_device_id,
                         qwm_focus_mode_t mode,
                         qwm_focus_mode_t *out_effective_mode);

#endif /* QWM_X11_H */
