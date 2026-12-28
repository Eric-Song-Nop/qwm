/*
 * src/x11/qwm_x11.c — Lightweight libxcb Zero-DE WM, XComposite, MIT-SHM,
 * XDamage (zero-idle-wakeup NON_EMPTY mode), XSync, and XI2/MPX input backend.
 */
#include "x11/qwm_x11.h"
#include "core/qwm_core.h"
#include "sys/qwm_sys.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>

#include <xcb/composite.h>
#include <xcb/damage.h>
#include <xcb/shm.h>
#include <xcb/sync.h>
#include <xcb/xfixes.h>
#include <xcb/xinput.h>
#include <xcb/xtest.h>
#include <xcb/xcb_icccm.h>
#include <xcb/xcb_ewmh.h>
#include <xcb/xcb_keysyms.h>

struct qwm_x11_ctx {
    xcb_connection_t   *conn;
    xcb_screen_t       *screen;
    xcb_window_t        root;
    xcb_key_symbols_t  *keysyms;
    xcb_ewmh_connection_t ewmh;
    uint32_t            ewmh_ok;

    uint8_t             damage_event_base;
    uint8_t             xinput_opcode;
    uint32_t            shm_ok;
    uint32_t            mpx_ok;
    uint32_t            sync_ok;
    uint32_t            xtest_ok;

    /* Reusable MIT-SHM staging segment */
    int                 shm_id;
    xcb_shm_seg_t       shm_seg;
    void               *shm_ptr;
    size_t              shm_cap;

    /* Fallback heap staging buffer (only used if MIT-SHM unavailable) */
    uint32_t           *fallback_buf;
    size_t              fallback_cap;

    /* Managed windows */
    qwm_x11_win_t       wins[QWM_MAX_WINDOWS];
    uint64_t            z_epoch;

    /* XI2/MPX virtual master pairs */
    qwm_x11_mpx_pair_t  mpx_pairs[QWM_MAX_INPUT_SLOTS];

    qwm_x11_callbacks_t cbs;
};

static void copy_str_safe(char *dst, size_t dst_cap, const char *src, size_t src_len) {
    if (dst_cap == 0u) return;
    if (!src || src_len == 0u) {
        dst[0] = '\0';
        return;
    }
    size_t n = (src_len < dst_cap - 1u) ? src_len : (dst_cap - 1u);
    for (size_t i = 0u; i < n; i++) {
        unsigned char c = (unsigned char)src[i];
        dst[i] = (c >= 0x20u && c < 0x7Fu && c != '"' && c != '\\') ? (char)c : ' ';
    }
    dst[n] = '\0';
}

static void shm_release(qwm_x11_ctx_t *x) {
    if (!x) return;
    if (x->shm_seg != 0u && x->conn) {
        xcb_shm_detach(x->conn, x->shm_seg);
        x->shm_seg = 0u;
    }
    if (x->shm_ptr && x->shm_ptr != (void *)-1) {
        qwm_redact_zero_buffer((uint8_t *)x->shm_ptr, x->shm_cap);
        shmdt(x->shm_ptr);
        x->shm_ptr = NULL;
    }
    if (x->shm_id >= 0) {
        shmctl(x->shm_id, IPC_RMID, NULL);
        x->shm_id = -1;
    }
    x->shm_cap = 0u;
}

static int shm_ensure_cap(qwm_x11_ctx_t *x, size_t needed) {
    if (!x->shm_ok) return QWM_ERR_UNSUPPORTED;
    if (needed == 0u) return QWM_ERR_INVAL;
    if (x->shm_ptr && x->shm_cap >= needed) return QWM_OK;

    shm_release(x);
    size_t alloc_sz = needed;
    if (alloc_sz < 4096u) alloc_sz = 4096u;

    int id = shmget(IPC_PRIVATE, alloc_sz, IPC_CREAT | 0600);
    if (id < 0) return QWM_ERR_NOMEM;
    void *ptr = shmat(id, NULL, 0);
    if (ptr == (void *)-1) {
        shmctl(id, IPC_RMID, NULL);
        return QWM_ERR_NOMEM;
    }
    /* Mark for automatic kernel removal once all processes detach */
    shmctl(id, IPC_RMID, NULL);

    xcb_shm_seg_t seg = xcb_generate_id(x->conn);
    xcb_void_cookie_t ck = xcb_shm_attach_checked(x->conn, seg, (uint32_t)id, 0u);
    xcb_generic_error_t *err = xcb_request_check(x->conn, ck);
    if (err) {
        free(err);
        shmdt(ptr);
        x->shm_ok = 0u;
        return QWM_ERR_UNSUPPORTED;
    }
    x->shm_id = -1; /* already IPC_RMID */
    x->shm_seg = seg;
    x->shm_ptr = ptr;
    x->shm_cap = alloc_sz;
    return QWM_OK;
}

static void win_refresh_props(qwm_x11_ctx_t *x, qwm_x11_win_t *w) {
    if (!x || !w || w->wid == 0u) return;

    /* Title: prefer _NET_WM_NAME then WM_NAME */
    w->title[0] = '\0';
    if (x->ewmh_ok) {
        xcb_ewmh_get_utf8_strings_reply_t nr;
        if (xcb_ewmh_get_wm_name_reply(&x->ewmh, xcb_ewmh_get_wm_name(&x->ewmh, w->wid), &nr, NULL)) {
            copy_str_safe(w->title, sizeof(w->title), nr.strings, nr.strings_len);
            xcb_ewmh_get_utf8_strings_reply_wipe(&nr);
        }
    }
    if (w->title[0] == '\0') {
        xcb_icccm_get_text_property_reply_t tr;
        if (xcb_icccm_get_wm_name_reply(x->conn, xcb_icccm_get_wm_name(x->conn, w->wid), &tr, NULL)) {
            copy_str_safe(w->title, sizeof(w->title), tr.name, tr.name_len);
            xcb_icccm_get_text_property_reply_wipe(&tr);
        }
    }

    /* WM_CLASS */
    w->wm_class[0] = '\0';
    xcb_icccm_get_wm_class_reply_t cr;
    if (xcb_icccm_get_wm_class_reply(x->conn, xcb_icccm_get_wm_class(x->conn, w->wid), &cr, NULL)) {
        if (cr.class_name && cr.class_name[0] != '\0') {
            copy_str_safe(w->wm_class, sizeof(w->wm_class), cr.class_name, strlen(cr.class_name));
        } else if (cr.instance_name) {
            copy_str_safe(w->wm_class, sizeof(w->wm_class), cr.instance_name, strlen(cr.instance_name));
        }
        xcb_icccm_get_wm_class_reply_wipe(&cr);
    }

    /* WM_TRANSIENT_FOR (popups/dialogs) */
    xcb_window_t trans = XCB_NONE;
    if (xcb_icccm_get_wm_transient_for_reply(x->conn, xcb_icccm_get_wm_transient_for(x->conn, w->wid), &trans, NULL)) {
        w->transient_for = trans;
    } else {
        w->transient_for = XCB_NONE;
    }
}

static void win_free_pixmap(qwm_x11_ctx_t *x, qwm_x11_win_t *w) {
    if (w->pixmap != XCB_NONE) {
        xcb_free_pixmap(x->conn, w->pixmap);
        w->pixmap = XCB_NONE;
    }
}

static void win_refresh_pixmap(qwm_x11_ctx_t *x, qwm_x11_win_t *w) {
    win_free_pixmap(x, w);
    if (!w->mapped || w->w == 0u || w->h == 0u) return;
    xcb_pixmap_t pm = xcb_generate_id(x->conn);
    xcb_void_cookie_t ck = xcb_composite_name_window_pixmap_checked(x->conn, w->wid, pm);
    xcb_generic_error_t *err = xcb_request_check(x->conn, ck);
    if (err) {
        free(err);
        w->pixmap = XCB_NONE;
    } else {
        w->pixmap = pm;
    }
}

static void win_refresh_geom(qwm_x11_ctx_t *x, qwm_x11_win_t *w) {
    xcb_get_geometry_reply_t *gr = xcb_get_geometry_reply(x->conn, xcb_get_geometry(x->conn, w->wid), NULL);
    if (!gr) return;
    int32_t nx = gr->x;
    int32_t ny = gr->y;
    uint32_t nw = gr->width;
    uint32_t nh = gr->height;
    free(gr);

    xcb_translate_coordinates_reply_t *tr = xcb_translate_coordinates_reply(
        x->conn, xcb_translate_coordinates(x->conn, w->wid, x->root, 0, 0), NULL);
    if (tr) {
        nx = tr->dst_x;
        ny = tr->dst_y;
        free(tr);
    }

    int changed = (nx != w->x || ny != w->y || nw != w->w || nh != w->h);
    w->x = nx;
    w->y = ny;
    w->w = nw;
    w->h = nh;
    if (changed) {
        w->geom_epoch += 1u;
        if (w->mapped) {
            win_refresh_pixmap(x, w);
        }
        if (x->cbs.on_geom_change) {
            x->cbs.on_geom_change(x->cbs.userdata, w->wid, w->geom_epoch);
        }
    }
}

qwm_x11_win_t *qwm_x11_find_win(qwm_x11_ctx_t *x, uint32_t wid) {
    if (!x || wid == 0u) return NULL;
    for (uint32_t i = 0u; i < QWM_MAX_WINDOWS; i++) {
        if (x->wins[i].in_use && x->wins[i].wid == wid) {
            return &x->wins[i];
        }
    }
    return NULL;
}

qwm_x11_win_t *qwm_x11_first_mapped(qwm_x11_ctx_t *x) {
    if (!x) return NULL;
    qwm_x11_win_t *best = NULL;
    for (uint32_t i = 0u; i < QWM_MAX_WINDOWS; i++) {
        if (x->wins[i].in_use && x->wins[i].mapped && x->wins[i].w > 0u && x->wins[i].h > 0u) {
            if (!best || x->wins[i].z_index >= best->z_index) {
                best = &x->wins[i];
            }
        }
    }
    return best;
}

static qwm_x11_win_t *win_manage(qwm_x11_ctx_t *x, xcb_window_t wid) {
    if (wid == XCB_NONE || wid == x->root) return NULL;
    qwm_x11_win_t *existing = qwm_x11_find_win(x, wid);
    if (existing) return existing;

    xcb_get_window_attributes_reply_t *ar = xcb_get_window_attributes_reply(
        x->conn, xcb_get_window_attributes(x->conn, wid), NULL);
    if (!ar) return NULL;
    if (ar->_class == XCB_WINDOW_CLASS_INPUT_ONLY) {
        free(ar);
        return NULL;
    }
    uint32_t mapped = (ar->map_state == XCB_MAP_STATE_VIEWABLE) ? 1u : 0u;
    uint32_t override_redir = ar->override_redirect ? 1u : 0u;
    free(ar);

    qwm_x11_win_t *slot = NULL;
    for (uint32_t i = 0u; i < QWM_MAX_WINDOWS; i++) {
        if (!x->wins[i].in_use) {
            slot = &x->wins[i];
            break;
        }
    }
    if (!slot) return NULL;

    memset(slot, 0, sizeof(*slot));
    slot->in_use = 1u;
    slot->wid = wid;
    slot->mapped = mapped;
    slot->override_redirect = override_redir;
    slot->geom_epoch = 1u;
    slot->focus_mode = x->mpx_ok ? QWM_FOCUS_MPX : QWM_FOCUS_FALLBACK_SINGLE;

    /* Subscribe to structure/property changes on client window */
    uint32_t ev_mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_change_window_attributes(x->conn, wid, XCB_CW_EVENT_MASK, &ev_mask);

    /* Redirect window offscreen (Manual) for occluded capture */
    xcb_composite_redirect_window(x->conn, wid, XCB_COMPOSITE_REDIRECT_MANUAL);

    /* Create XDamage object in NON_EMPTY mode:
     * While idle, we do NOT subtract damage, so X11 sends at most 1 event and
     * then 0 wakeups even if the app continuously repaints! */
    slot->damage = xcb_generate_id(x->conn);
    xcb_damage_create(x->conn, slot->damage, wid, XCB_DAMAGE_REPORT_LEVEL_NON_EMPTY);

    win_refresh_geom(x, slot);
    win_refresh_props(x, slot);
    if (slot->mapped) {
        win_refresh_pixmap(x, slot);
    }
    x->z_epoch += 1u;
    xcb_flush(x->conn);
    return slot;
}

static void win_unmanage(qwm_x11_ctx_t *x, uint32_t wid, uint64_t now_ns) {
    qwm_x11_win_t *w = qwm_x11_find_win(x, wid);
    if (!w) return;
    win_free_pixmap(x, w);
    if (w->damage != XCB_NONE) {
        xcb_damage_destroy(x->conn, w->damage);
        w->damage = XCB_NONE;
    }
    w->in_use = 0u;
    w->mapped = 0u;
    w->wid = 0u;
    x->z_epoch += 1u;
    if (x->cbs.on_window_gone) {
        x->cbs.on_window_gone(x->cbs.userdata, wid, now_ns);
    }
}

void qwm_x11_refresh_zorder(qwm_x11_ctx_t *x) {
    if (!x) return;
    xcb_query_tree_reply_t *qr = xcb_query_tree_reply(
        x->conn, xcb_query_tree(x->conn, x->root), NULL);
    if (!qr) return;
    xcb_window_t *children = xcb_query_tree_children(qr);
    int n = xcb_query_tree_children_length(qr);
    for (int i = 0; i < n; i++) {
        qwm_x11_win_t *w = qwm_x11_find_win(x, children[i]);
        if (!w) {
            w = win_manage(x, children[i]);
        }
        if (w) {
            w->z_index = (uint32_t)(i + 1);
            win_refresh_geom(x, w);
        }
    }
    free(qr);
}

static void query_mpx_master_ids(qwm_x11_ctx_t *x, const char *name_prefix,
                                 uint16_t *out_ptr, uint16_t *out_kbd) {
    *out_ptr = 0u;
    *out_kbd = 0u;
    xcb_input_xi_query_device_reply_t *qr = xcb_input_xi_query_device_reply(
        x->conn, xcb_input_xi_query_device(x->conn, XCB_INPUT_DEVICE_ALL_MASTER), NULL);
    if (!qr) return;
    size_t plen = strlen(name_prefix);
    xcb_input_xi_device_info_iterator_t it = xcb_input_xi_query_device_infos_iterator(qr);
    for (; it.rem > 0; xcb_input_xi_device_info_next(&it)) {
        xcb_input_xi_device_info_t *info = it.data;
        const char *dname = xcb_input_xi_device_info_name(info);
        int dlen = xcb_input_xi_device_info_name_length(info);
        if (dname && (size_t)dlen >= plen && memcmp(dname, name_prefix, plen) == 0) {
            if (info->type == XCB_INPUT_DEVICE_TYPE_MASTER_POINTER) {
                *out_ptr = (uint16_t)info->deviceid;
            } else if (info->type == XCB_INPUT_DEVICE_TYPE_MASTER_KEYBOARD) {
                *out_kbd = (uint16_t)info->deviceid;
            }
        }
    }
    free(qr);
}

uint32_t qwm_x11_ensure_mpx_slot(qwm_x11_ctx_t *x, uint32_t slot_id) {
    if (!x || !x->mpx_ok || slot_id >= QWM_MAX_INPUT_SLOTS) return 0u;
    if (x->mpx_pairs[slot_id].active) {
        return x->mpx_pairs[slot_id].master_ptr_id;
    }

    char name[32];
    int nlen = snprintf(name, sizeof(name), "qwm-slot-%u", slot_id);
    if (nlen <= 0 || (size_t)nlen >= sizeof(name)) return 0u;

    /* Check if master already exists from earlier */
    uint16_t pid = 0u, kid = 0u;
    query_mpx_master_ids(x, name, &pid, &kid);
    if (pid == 0u || kid == 0u) {
        /* Build XIAddMaster hierarchy change */
        size_t padded_name = ((size_t)nlen + 3u) & ~3u;
        size_t change_bytes = sizeof(xcb_input_add_master_t) + padded_name;
        uint8_t buf[64];
        if (change_bytes > sizeof(buf)) return 0u;
        memset(buf, 0, sizeof(buf));
        xcb_input_add_master_t *am = (xcb_input_add_master_t *)buf;
        am->type = XCB_INPUT_HIERARCHY_CHANGE_TYPE_ADD_MASTER;
        am->len = (uint16_t)(change_bytes / 4u);
        am->name_len = (uint16_t)nlen;
        am->send_core = 0u;
        am->enable = 1u;
        memcpy(buf + sizeof(xcb_input_add_master_t), name, (size_t)nlen);

        xcb_void_cookie_t ck = xcb_input_xi_change_hierarchy_checked(
            x->conn, 1u, (const xcb_input_hierarchy_change_t *)buf);
        xcb_generic_error_t *err = xcb_request_check(x->conn, ck);
        if (err) {
            free(err);
            return 0u;
        }
        query_mpx_master_ids(x, name, &pid, &kid);
    }

    if (pid != 0u && kid != 0u) {
        x->mpx_pairs[slot_id].active = 1u;
        x->mpx_pairs[slot_id].master_ptr_id = pid;
        x->mpx_pairs[slot_id].master_kbd_id = kid;
        return pid;
    }
    return 0u;
}

qwm_x11_ctx_t *qwm_x11_open(const char *display_name, const qwm_x11_callbacks_t *cbs) {
    int screen_num = 0;
    xcb_connection_t *conn = xcb_connect(display_name, &screen_num);
    if (!conn || xcb_connection_has_error(conn)) {
        if (conn) xcb_disconnect(conn);
        return NULL;
    }

    const xcb_setup_t *setup = xcb_get_setup(conn);
    xcb_screen_iterator_t iter = xcb_setup_roots_iterator(setup);
    for (int i = 0; i < screen_num && iter.rem > 0; i++) {
        xcb_screen_next(&iter);
    }
    if (!iter.data) {
        xcb_disconnect(conn);
        return NULL;
    }

    qwm_x11_ctx_t *x = calloc(1u, sizeof(*x));
    if (!x) {
        xcb_disconnect(conn);
        return NULL;
    }
    x->conn = conn;
    x->screen = iter.data;
    x->root = iter.data->root;
    x->shm_id = -1;
    x->z_epoch = 1u;
    if (cbs) x->cbs = *cbs;

    /* Probe required & optional X11 extensions */
    const xcb_query_extension_reply_t *comp_ext = xcb_get_extension_data(conn, &xcb_composite_id);
    if (!comp_ext || !comp_ext->present) {
        qwm_x11_close(x);
        return NULL;
    }
    xcb_composite_query_version_reply_t *cv = xcb_composite_query_version_reply(
        conn, xcb_composite_query_version(conn, 0, 4), NULL);
    free(cv);

    const xcb_query_extension_reply_t *dmg_ext = xcb_get_extension_data(conn, &xcb_damage_id);
    if (!dmg_ext || !dmg_ext->present) {
        qwm_x11_close(x);
        return NULL;
    }
    x->damage_event_base = dmg_ext->first_event;
    xcb_damage_query_version_reply_t *dv = xcb_damage_query_version_reply(
        conn, xcb_damage_query_version(conn, 1, 1), NULL);
    free(dv);

    const xcb_query_extension_reply_t *fix_ext = xcb_get_extension_data(conn, &xcb_xfixes_id);
    if (fix_ext && fix_ext->present) {
        xcb_xfixes_query_version_reply_t *fv = xcb_xfixes_query_version_reply(
            conn, xcb_xfixes_query_version(conn, 5, 0), NULL);
        free(fv);
    }

    const xcb_query_extension_reply_t *shm_ext = xcb_get_extension_data(conn, &xcb_shm_id);
    if (shm_ext && shm_ext->present) {
        xcb_shm_query_version_reply_t *sv = xcb_shm_query_version_reply(
            conn, xcb_shm_query_version(conn), NULL);
        if (sv) {
            x->shm_ok = 1u;
            free(sv);
        }
    }

    const xcb_query_extension_reply_t *xi_ext = xcb_get_extension_data(conn, &xcb_input_id);
    if (xi_ext && xi_ext->present) {
        x->xinput_opcode = xi_ext->major_opcode;
        xcb_input_xi_query_version_reply_t *xiv = xcb_input_xi_query_version_reply(
            conn, xcb_input_xi_query_version(conn, 2, 2), NULL);
        if (xiv && xiv->major_version >= 2u) {
            x->mpx_ok = 1u;
        }
        free(xiv);
    }

    const xcb_query_extension_reply_t *sync_ext = xcb_get_extension_data(conn, &xcb_sync_id);
    if (sync_ext && sync_ext->present) {
        xcb_sync_initialize_reply_t *syv = xcb_sync_initialize_reply(
            conn, xcb_sync_initialize(conn, 3, 1), NULL);
        if (syv) {
            x->sync_ok = 1u;
            free(syv);
        }
    }

    const xcb_query_extension_reply_t *xt_ext = xcb_get_extension_data(conn, &xcb_test_id);
    if (xt_ext && xt_ext->present) {
        x->xtest_ok = 1u;
    }

    x->keysyms = xcb_key_symbols_alloc(conn);

    xcb_intern_atom_cookie_t *ewmh_ck = xcb_ewmh_init_atoms(conn, &x->ewmh);
    if (ewmh_ck && xcb_ewmh_init_atoms_replies(&x->ewmh, ewmh_ck, NULL)) {
        x->ewmh_ok = 1u;
    }

    /* Register as lightweight Zero-DE WM on root */
    uint32_t root_mask = XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT |
                         XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
                         XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_void_cookie_t rc = xcb_change_window_attributes_checked(
        conn, x->root, XCB_CW_EVENT_MASK, &root_mask);
    xcb_generic_error_t *rerr = xcb_request_check(conn, rc);
    if (rerr) {
        /* Another WM may exist; still subscribe to SUBSTRUCTURE_NOTIFY */
        free(rerr);
        uint32_t fallback_mask = XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
        xcb_change_window_attributes(conn, x->root, XCB_CW_EVENT_MASK, &fallback_mask);
    }

    /* Manual Composite redirect on root subwindows so occluded windows keep backing pixmaps */
    xcb_composite_redirect_subwindows(conn, x->root, XCB_COMPOSITE_REDIRECT_MANUAL);
    xcb_flush(conn);

    /* Adopt existing windows */
    qwm_x11_refresh_zorder(x);
    return x;
}

void qwm_x11_close(qwm_x11_ctx_t *x) {
    if (!x) return;
    /* Clean up MPX master devices we created */
    for (uint32_t i = 0u; i < QWM_MAX_INPUT_SLOTS; i++) {
        if (x->mpx_pairs[i].active) {
            xcb_input_remove_master_t rm;
            memset(&rm, 0, sizeof(rm));
            rm.type = XCB_INPUT_HIERARCHY_CHANGE_TYPE_REMOVE_MASTER;
            rm.len = (uint16_t)(sizeof(rm) / 4u);
            rm.deviceid = x->mpx_pairs[i].master_ptr_id;
            rm.return_mode = XCB_INPUT_CHANGE_MODE_FLOAT;
            xcb_input_xi_change_hierarchy(x->conn, 1u, (const xcb_input_hierarchy_change_t *)&rm);
            x->mpx_pairs[i].active = 0u;
        }
    }
    for (uint32_t i = 0u; i < QWM_MAX_WINDOWS; i++) {
        if (x->wins[i].in_use) {
            win_free_pixmap(x, &x->wins[i]);
            if (x->wins[i].damage != XCB_NONE) {
                xcb_damage_destroy(x->conn, x->wins[i].damage);
            }
        }
    }
    shm_release(x);
    if (x->fallback_buf) {
        qwm_redact_zero_buffer((uint8_t *)x->fallback_buf, x->fallback_cap);
        free(x->fallback_buf);
    }
    if (x->ewmh_ok) xcb_ewmh_connection_wipe(&x->ewmh);
    if (x->keysyms) xcb_key_symbols_free(x->keysyms);
    if (x->conn) xcb_disconnect(x->conn);
    free(x);
}

int qwm_x11_fd(const qwm_x11_ctx_t *x) {
    return x && x->conn ? xcb_get_file_descriptor(x->conn) : -1;
}
uint32_t qwm_x11_shm_available(const qwm_x11_ctx_t *x)  { return x ? x->shm_ok : 0u; }
uint32_t qwm_x11_mpx_available(const qwm_x11_ctx_t *x)  { return x ? x->mpx_ok : 0u; }
uint32_t qwm_x11_sync_available(const qwm_x11_ctx_t *x) { return x ? x->sync_ok : 0u; }
uint64_t qwm_x11_z_epoch(const qwm_x11_ctx_t *x)        { return x ? x->z_epoch : 0u; }

uint32_t qwm_x11_managed_count(const qwm_x11_ctx_t *x) {
    if (!x) return 0u;
    uint32_t c = 0u;
    for (uint32_t i = 0u; i < QWM_MAX_WINDOWS; i++) {
        if (x->wins[i].in_use && x->wins[i].mapped) c++;
    }
    return c;
}

void qwm_x11_arm_damage(qwm_x11_ctx_t *x, uint32_t wid) {
    qwm_x11_win_t *w = qwm_x11_find_win(x, wid);
    if (!w || w->damage == XCB_NONE) return;
    xcb_damage_subtract(x->conn, w->damage, XCB_NONE, XCB_NONE);
    w->damage_dirty = 0u;
    xcb_flush(x->conn);
}

void qwm_x11_sync_barrier(qwm_x11_ctx_t *x) {
    if (!x || !x->conn) return;
    xcb_flush(x->conn);
    /* Synchronous X11 round-trip guarantees all prior requests were processed by X server */
    xcb_get_input_focus_reply_t *r = xcb_get_input_focus_reply(
        x->conn, xcb_get_input_focus(x->conn), NULL);
    free(r);
}

uint64_t qwm_x11_poll_events(qwm_x11_ctx_t *x, uint64_t *out_damage_cnt) {
    if (!x || !x->conn) return 0u;
    uint64_t count = 0u;
    uint64_t dmg_cnt = 0u;
    xcb_generic_event_t *ev;

    while ((ev = xcb_poll_for_event(x->conn)) != NULL) {
        count += 1u;
        uint8_t rtype = (uint8_t)(ev->response_type & 0x7Fu);
        uint64_t now_ns = qwm_now_ns();

        if (rtype == (uint8_t)(x->damage_event_base + XCB_DAMAGE_NOTIFY)) {
            xcb_damage_notify_event_t *de = (xcb_damage_notify_event_t *)ev;
            qwm_x11_win_t *w = qwm_x11_find_win(x, de->drawable);
            if (w) {
                w->damage_seq += 1u;
                dmg_cnt += 1u;
                /* Demand-only damage subtraction!
                 * If idle (should_subtract_damage == 0), leave damage non-empty so
                 * X11 suppresses all subsequent DamageNotify events -> 0 idle wakeups! */
                int want_sub = (x->cbs.should_subtract_damage != NULL)
                               ? x->cbs.should_subtract_damage(x->cbs.userdata, w->wid)
                               : 0;
                if (want_sub) {
                    xcb_damage_subtract(x->conn, w->damage, XCB_NONE, XCB_NONE);
                    xcb_flush(x->conn);
                    w->damage_dirty = 0u;
                } else {
                    w->damage_dirty = 1u;
                }
                if (x->cbs.on_damage) {
                    x->cbs.on_damage(x->cbs.userdata, w->wid, now_ns);
                }
            }
        } else if (rtype == XCB_MAP_REQUEST) {
            xcb_map_request_event_t *mr = (xcb_map_request_event_t *)ev;
            xcb_map_window(x->conn, mr->window);
            qwm_x11_win_t *w = win_manage(x, mr->window);
            if (w) {
                w->mapped = 1u;
                win_refresh_geom(x, w);
                win_refresh_pixmap(x, w);
            }
            x->z_epoch += 1u;
            xcb_flush(x->conn);
        } else if (rtype == XCB_CONFIGURE_REQUEST) {
            xcb_configure_request_event_t *cr = (xcb_configure_request_event_t *)ev;
            uint32_t vals[7];
            uint32_t idx = 0u;
            uint16_t mask = 0u;
            if (cr->value_mask & XCB_CONFIG_WINDOW_X) { mask |= XCB_CONFIG_WINDOW_X; vals[idx++] = (uint32_t)(int32_t)cr->x; }
            if (cr->value_mask & XCB_CONFIG_WINDOW_Y) { mask |= XCB_CONFIG_WINDOW_Y; vals[idx++] = (uint32_t)(int32_t)cr->y; }
            if (cr->value_mask & XCB_CONFIG_WINDOW_WIDTH) { mask |= XCB_CONFIG_WINDOW_WIDTH; vals[idx++] = cr->width; }
            if (cr->value_mask & XCB_CONFIG_WINDOW_HEIGHT) { mask |= XCB_CONFIG_WINDOW_HEIGHT; vals[idx++] = cr->height; }
            if (cr->value_mask & XCB_CONFIG_WINDOW_BORDER_WIDTH) { mask |= XCB_CONFIG_WINDOW_BORDER_WIDTH; vals[idx++] = cr->border_width; }
            if (cr->value_mask & XCB_CONFIG_WINDOW_SIBLING) { mask |= XCB_CONFIG_WINDOW_SIBLING; vals[idx++] = cr->sibling; }
            if (cr->value_mask & XCB_CONFIG_WINDOW_STACK_MODE) { mask |= XCB_CONFIG_WINDOW_STACK_MODE; vals[idx++] = cr->stack_mode; }
            xcb_configure_window(x->conn, cr->window, mask, vals);
            xcb_flush(x->conn);
        } else if (rtype == XCB_MAP_NOTIFY) {
            xcb_map_notify_event_t *mn = (xcb_map_notify_event_t *)ev;
            qwm_x11_win_t *w = win_manage(x, mn->window);
            if (w) {
                w->mapped = 1u;
                win_refresh_geom(x, w);
                win_refresh_pixmap(x, w);
                win_refresh_props(x, w);
            }
            x->z_epoch += 1u;
        } else if (rtype == XCB_UNMAP_NOTIFY) {
            xcb_unmap_notify_event_t *un = (xcb_unmap_notify_event_t *)ev;
            qwm_x11_win_t *w = qwm_x11_find_win(x, un->window);
            if (w) {
                w->mapped = 0u;
                win_free_pixmap(x, w);
                x->z_epoch += 1u;
                if (x->cbs.on_window_gone) {
                    x->cbs.on_window_gone(x->cbs.userdata, w->wid, now_ns);
                }
            }
        } else if (rtype == XCB_DESTROY_NOTIFY) {
            xcb_destroy_notify_event_t *dn = (xcb_destroy_notify_event_t *)ev;
            win_unmanage(x, dn->window, now_ns);
        } else if (rtype == XCB_CONFIGURE_NOTIFY) {
            xcb_configure_notify_event_t *cn = (xcb_configure_notify_event_t *)ev;
            qwm_x11_win_t *w = qwm_x11_find_win(x, cn->window);
            if (w) {
                win_refresh_geom(x, w);
                x->z_epoch += 1u;
            }
        } else if (rtype == XCB_PROPERTY_NOTIFY) {
            xcb_property_notify_event_t *pn = (xcb_property_notify_event_t *)ev;
            qwm_x11_win_t *w = qwm_x11_find_win(x, pn->window);
            if (w) win_refresh_props(x, w);
        }
        free(ev);
    }

    if (out_damage_cnt) *out_damage_cnt = dmg_cnt;
    return count;
}

uint32_t qwm_x11_list_windows(qwm_x11_ctx_t *x, qwm_win_info_t *out, uint32_t max_out) {
    if (!x || !out || max_out == 0u) return 0u;
    qwm_x11_refresh_zorder(x);
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < QWM_MAX_WINDOWS && n < max_out; i++) {
        if (!x->wins[i].in_use || !x->wins[i].mapped) continue;
        const qwm_x11_win_t *w = &x->wins[i];
        qwm_win_info_t *dst = &out[n++];
        memset(dst, 0, sizeof(*dst));
        dst->window_id = w->wid;
        dst->transient_for = w->transient_for;
        dst->x = w->x;
        dst->y = w->y;
        dst->w = w->w;
        dst->h = w->h;
        dst->z_index = w->z_index;
        dst->mapped = w->mapped;
        dst->focus_mode = (uint32_t)w->focus_mode;
        dst->geom_epoch = w->geom_epoch;
        dst->damage_seq = w->damage_seq;
        memcpy(dst->title, w->title, sizeof(dst->title));
        memcpy(dst->wm_class, w->wm_class, sizeof(dst->wm_class));
    }
    return n;
}

uint32_t qwm_x11_collect_geoms(qwm_x11_ctx_t *x, qwm_win_geom_t *out, uint32_t max_out) {
    if (!x || !out || max_out == 0u) return 0u;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < QWM_MAX_WINDOWS && n < max_out; i++) {
        if (!x->wins[i].in_use || !x->wins[i].mapped) continue;
        out[n].window_id = x->wins[i].wid;
        out[n].x = x->wins[i].x;
        out[n].y = x->wins[i].y;
        out[n].w = x->wins[i].w;
        out[n].h = x->wins[i].h;
        out[n].mapped = x->wins[i].mapped;
        out[n].z_index = x->wins[i].z_index;
        n++;
    }
    return n;
}

int qwm_x11_capture_window_pixels(qwm_x11_ctx_t *x,
                                  uint32_t wid,
                                  uint32_t **out_pixels,
                                  uint32_t *out_w,
                                  uint32_t *out_h,
                                  uint32_t *out_stride,
                                  uint64_t *out_bytes,
                                  uint32_t *out_shm_fallback) {
    if (!x || !out_pixels || !out_w || !out_h || !out_stride || !out_bytes) {
        return QWM_ERR_INVAL;
    }
    *out_pixels = NULL;
    if (out_shm_fallback) *out_shm_fallback = 0u;

    qwm_x11_win_t *w = (wid == 0u) ? qwm_x11_first_mapped(x) : qwm_x11_find_win(x, wid);
    if (!w) {
        qwm_x11_refresh_zorder(x);
        w = (wid == 0u) ? qwm_x11_first_mapped(x) : qwm_x11_find_win(x, wid);
    }
    if (!w || !w->mapped) return QWM_ERR_NOENT;

    win_refresh_geom(x, w);
    if (w->w == 0u || w->h == 0u) return QWM_ERR_NOENT;

    uint32_t stride = 0u;
    uint64_t bytes = 0u;
    int rc = qwm_geom_calc_frame_layout(w->w, w->h, QWM_BPP, &stride, &bytes);
    if (rc != QWM_OK) return rc;

    if (w->pixmap == XCB_NONE) {
        win_refresh_pixmap(x, w);
    }
    xcb_drawable_t drawable = (w->pixmap != XCB_NONE) ? (xcb_drawable_t)w->pixmap : (xcb_drawable_t)w->wid;

    /* Try MIT-SHM fast path (Copy #1: X server -> reusable SHM segment) */
    if (x->shm_ok && shm_ensure_cap(x, (size_t)bytes) == QWM_OK) {
        /* Clear stale bytes before reuse */
        qwm_redact_zero_buffer((uint8_t *)x->shm_ptr, (size_t)bytes);
        xcb_generic_error_t *err = NULL;
        xcb_shm_get_image_reply_t *ir = xcb_shm_get_image_reply(
            x->conn,
            xcb_shm_get_image(x->conn, drawable, 0, 0, (uint16_t)w->w, (uint16_t)w->h,
                              ~0u, XCB_IMAGE_FORMAT_Z_PIXMAP, x->shm_seg, 0u),
            &err);
        if (err && w->pixmap != XCB_NONE) {
            /* Pixmap may have been invalidated by a concurrent resize; refresh once */
            free(err);
            err = NULL;
            free(ir);
            win_refresh_geom(x, w);
            win_refresh_pixmap(x, w);
            rc = qwm_geom_calc_frame_layout(w->w, w->h, QWM_BPP, &stride, &bytes);
            if (rc != QWM_OK || shm_ensure_cap(x, (size_t)bytes) != QWM_OK) {
                return QWM_ERR_X11;
            }
            drawable = (w->pixmap != XCB_NONE) ? (xcb_drawable_t)w->pixmap : (xcb_drawable_t)w->wid;
            ir = xcb_shm_get_image_reply(
                x->conn,
                xcb_shm_get_image(x->conn, drawable, 0, 0, (uint16_t)w->w, (uint16_t)w->h,
                                  ~0u, XCB_IMAGE_FORMAT_Z_PIXMAP, x->shm_seg, 0u),
                &err);
        }
        if (ir && !err) {
            free(ir);
            *out_pixels = (uint32_t *)x->shm_ptr;
            *out_w = w->w;
            *out_h = w->h;
            *out_stride = stride;
            *out_bytes = bytes;
            return QWM_OK;
        }
        free(err);
        free(ir);
    }

    /* Fallback: xcb_get_image (still reads offscreen Composite pixmap!) */
    if (out_shm_fallback) *out_shm_fallback = 1u;
    xcb_generic_error_t *err = NULL;
    xcb_get_image_reply_t *gi = xcb_get_image_reply(
        x->conn,
        xcb_get_image(x->conn, XCB_IMAGE_FORMAT_Z_PIXMAP, drawable,
                      0, 0, (uint16_t)w->w, (uint16_t)w->h, ~0u),
        &err);
    if (err || !gi) {
        free(err);
        free(gi);
        return QWM_ERR_NOENT;
    }
    int dlen = xcb_get_image_data_length(gi);
    if (dlen < 0 || (uint64_t)dlen < bytes) {
        free(gi);
        return QWM_ERR_X11;
    }
    if (x->fallback_cap < (size_t)bytes) {
        uint32_t *nb = realloc(x->fallback_buf, (size_t)bytes);
        if (!nb) {
            free(gi);
            return QWM_ERR_NOMEM;
        }
        x->fallback_buf = nb;
        x->fallback_cap = (size_t)bytes;
    }
    memcpy(x->fallback_buf, xcb_get_image_data(gi), (size_t)bytes);
    free(gi);

    *out_pixels = x->fallback_buf;
    *out_w = w->w;
    *out_h = w->h;
    *out_stride = stride;
    *out_bytes = bytes;
    return QWM_OK;
}

static xcb_keycode_t keysym_to_keycode(qwm_x11_ctx_t *x, xcb_keysym_t ks, uint16_t *out_state) {
    *out_state = 0u;
    if (!x->keysyms) return 0u;
    xcb_keycode_t *kcs = xcb_key_symbols_get_keycode(x->keysyms, ks);
    if (!kcs) return 0u;
    xcb_keycode_t kc = kcs[0];
    free(kcs);
    /* Determine whether Shift modifier is required by checking unshifted column 0 vs shifted column 1 */
    xcb_keysym_t col0 = xcb_key_symbols_get_keysym(x->keysyms, kc, 0);
    xcb_keysym_t col1 = xcb_key_symbols_get_keysym(x->keysyms, kc, 1);
    if (col0 != ks && col1 == ks) {
        *out_state = XCB_MOD_MASK_SHIFT;
    } else if (ks >= 'A' && ks <= 'Z') {
        *out_state = XCB_MOD_MASK_SHIFT;
    }
    return kc;
}

static void send_targeted_button(qwm_x11_ctx_t *x, const qwm_x11_win_t *w,
                                 int32_t lx, int32_t ly, uint8_t button, uint8_t press) {
    xcb_button_press_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.response_type = press ? XCB_BUTTON_PRESS : XCB_BUTTON_RELEASE;
    ev.detail = button;
    ev.time = XCB_CURRENT_TIME;
    ev.root = x->root;
    ev.event = w->wid;
    ev.child = XCB_NONE;
    ev.root_x = (int16_t)(w->x + lx);
    ev.root_y = (int16_t)(w->y + ly);
    ev.event_x = (int16_t)lx;
    ev.event_y = (int16_t)ly;
    ev.state = press ? 0u : (uint16_t)(XCB_BUTTON_MASK_1 << (button > 0u ? button - 1u : 0u));
    ev.same_screen = 1u;
    uint32_t mask = press ? XCB_EVENT_MASK_BUTTON_PRESS : XCB_EVENT_MASK_BUTTON_RELEASE;
    xcb_send_event(x->conn, 0u, w->wid, mask, (const char *)&ev);
}

static void send_targeted_key(qwm_x11_ctx_t *x, const qwm_x11_win_t *w,
                              xcb_keycode_t kc, uint16_t state, uint8_t press) {
    xcb_key_press_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.response_type = press ? XCB_KEY_PRESS : XCB_KEY_RELEASE;
    ev.detail = kc;
    ev.time = XCB_CURRENT_TIME;
    ev.root = x->root;
    ev.event = w->wid;
    ev.child = XCB_NONE;
    ev.root_x = (int16_t)(w->x + (int32_t)(w->w / 2u));
    ev.root_y = (int16_t)(w->y + (int32_t)(w->h / 2u));
    ev.event_x = (int16_t)(w->w / 2u);
    ev.event_y = (int16_t)(w->h / 2u);
    ev.state = state;
    ev.same_screen = 1u;
    uint32_t mask = press ? XCB_EVENT_MASK_KEY_PRESS : XCB_EVENT_MASK_KEY_RELEASE;
    xcb_send_event(x->conn, 0u, w->wid, mask, (const char *)&ev);
}

static void send_xtest_fallback(qwm_x11_ctx_t *x, const qwm_x11_win_t *w, const qwm_input_req_t *req) {
    if (!x->xtest_ok) return;
    int16_t rx = (int16_t)(w->x + req->x);
    int16_t ry = (int16_t)(w->y + req->y);
    xcb_set_input_focus(x->conn, XCB_INPUT_FOCUS_POINTER_ROOT, w->wid, XCB_CURRENT_TIME);

    if (req->kind == QWM_INPUT_POINTER_MOVE) {
        xcb_test_fake_input(x->conn, XCB_MOTION_NOTIFY, 0u, XCB_CURRENT_TIME, x->root, rx, ry, 0u);
    } else if (req->kind == QWM_INPUT_POINTER_BUTTON) {
        uint8_t btn = (req->button >= 1u && req->button <= 5u) ? (uint8_t)req->button : 1u;
        xcb_test_fake_input(x->conn, XCB_MOTION_NOTIFY, 0u, XCB_CURRENT_TIME, x->root, rx, ry, 0u);
        if (req->press == 1u || req->press == 2u) {
            xcb_test_fake_input(x->conn, XCB_BUTTON_PRESS, btn, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0u);
        }
        if (req->press == 0u || req->press == 2u) {
            xcb_test_fake_input(x->conn, XCB_BUTTON_RELEASE, btn, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0u);
        }
    } else if (req->kind == QWM_INPUT_KEY) {
        uint16_t st = 0u;
        xcb_keycode_t kc = keysym_to_keycode(x, req->keysym, &st);
        if (kc != 0u) {
            xcb_test_fake_input(x->conn, XCB_KEY_PRESS, kc, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0u);
            xcb_test_fake_input(x->conn, XCB_KEY_RELEASE, kc, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0u);
        }
    } else if (req->kind == QWM_INPUT_TEXT_ASCII) {
        uint32_t len = (req->text_len < sizeof(req->text)) ? req->text_len : (uint32_t)(sizeof(req->text) - 1u);
        for (uint32_t i = 0u; i < len; i++) {
            uint16_t st = 0u;
            xcb_keycode_t kc = keysym_to_keycode(x, (uint8_t)req->text[i], &st);
            if (kc == 0u) continue;
            xcb_keycode_t shift_kc = (st & XCB_MOD_MASK_SHIFT) ? keysym_to_keycode(x, 0xFFE1u, &st) : 0u;
            if (shift_kc) xcb_test_fake_input(x->conn, XCB_KEY_PRESS, shift_kc, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0u);
            xcb_test_fake_input(x->conn, XCB_KEY_PRESS, kc, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0u);
            xcb_test_fake_input(x->conn, XCB_KEY_RELEASE, kc, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0u);
            if (shift_kc) xcb_test_fake_input(x->conn, XCB_KEY_RELEASE, shift_kc, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0u);
        }
    }
}

int qwm_x11_inject_input(qwm_x11_ctx_t *x,
                         const qwm_input_req_t *req,
                         uint32_t mpx_device_id,
                         qwm_focus_mode_t mode,
                         qwm_focus_mode_t *out_effective_mode) {
    if (!x || !req) return QWM_ERR_INVAL;
    if (req->kind == QWM_INPUT_NOOP) {
        if (out_effective_mode) *out_effective_mode = mode;
        return QWM_OK;
    }

    qwm_x11_win_t *w = qwm_x11_find_win(x, req->window_id);
    if (!w || !w->mapped) return QWM_ERR_NOENT;

    /* Check if this window explicitly requests single-focus fallback (e.g. Chromium
     * or legacy app that ignores synthetic XSendEvent, detected by WM_CLASS or mode). */
    int force_fallback = (mode == QWM_FOCUS_FALLBACK_SINGLE) ? 1 : 0;
    if (strstr(w->wm_class, "Chromium") != NULL || strstr(w->wm_class, "chromium") != NULL ||
        strstr(w->wm_class, "Google-chrome") != NULL || strstr(w->title, "SINGLE_FOCUS") != NULL) {
        force_fallback = 1;
        w->focus_mode = QWM_FOCUS_FALLBACK_SINGLE;
    }

    if (!force_fallback && x->mpx_ok && mpx_device_id != 0u && req->slot_id < QWM_MAX_INPUT_SLOTS &&
        x->mpx_pairs[req->slot_id].active) {
        /* True XI2/MPX independent master pointer & keyboard binding + targeted delivery */
        uint16_t ptr_id = x->mpx_pairs[req->slot_id].master_ptr_id;
        uint16_t kbd_id = x->mpx_pairs[req->slot_id].master_kbd_id;
        xcb_input_xi_set_client_pointer(x->conn, w->wid, ptr_id);
        xcb_input_xi_set_focus(x->conn, w->wid, XCB_CURRENT_TIME, kbd_id);

        if (req->kind == QWM_INPUT_POINTER_MOVE || req->kind == QWM_INPUT_POINTER_BUTTON) {
            xcb_input_xi_warp_pointer(x->conn, XCB_NONE, w->wid, 0, 0, 0u, 0u,
                                      (xcb_input_fp1616_t)(req->x << 16),
                                      (xcb_input_fp1616_t)(req->y << 16), ptr_id);
        }
        if (req->kind == QWM_INPUT_POINTER_BUTTON) {
            uint8_t btn = (req->button >= 1u && req->button <= 5u) ? (uint8_t)req->button : 1u;
            if (req->press == 1u || req->press == 2u) send_targeted_button(x, w, req->x, req->y, btn, 1u);
            if (req->press == 0u || req->press == 2u) send_targeted_button(x, w, req->x, req->y, btn, 0u);
        } else if (req->kind == QWM_INPUT_KEY) {
            uint16_t st = 0u;
            xcb_keycode_t kc = keysym_to_keycode(x, req->keysym, &st);
            if (kc != 0u) {
                send_targeted_key(x, w, kc, st, 1u);
                send_targeted_key(x, w, kc, st, 0u);
            }
        } else if (req->kind == QWM_INPUT_TEXT_ASCII) {
            uint32_t len = (req->text_len < sizeof(req->text)) ? req->text_len : (uint32_t)(sizeof(req->text) - 1u);
            for (uint32_t i = 0u; i < len; i++) {
                uint16_t st = 0u;
                xcb_keycode_t kc = keysym_to_keycode(x, (uint8_t)req->text[i], &st);
                if (kc != 0u) {
                    send_targeted_key(x, w, kc, st, 1u);
                    send_targeted_key(x, w, kc, st, 0u);
                }
            }
        }
        if (out_effective_mode) *out_effective_mode = QWM_FOCUS_MPX;
    } else {
        /* Explicit single-focus degraded fallback */
        send_xtest_fallback(x, w, req);
        if (out_effective_mode) *out_effective_mode = QWM_FOCUS_FALLBACK_SINGLE;
    }

    xcb_flush(x->conn);
    return QWM_OK;
}
