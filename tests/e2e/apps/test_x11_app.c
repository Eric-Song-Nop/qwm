/*
 * tests/e2e/apps/test_x11_app.c — Minimal deterministic libxcb GUI test app
 * Supports modes for E2E & 6-dim benchmarks:
 *   --title STR --x X --y Y --w W --h H --color 0xRRGGBB
 *   --mode static|animate|reactive|delayed|selfdestruct|form|sensitive
 *   --delay-ms N --interval-ms N --log FILE --transient WID
 *   --sensitive-rect X,Y,W,H --sensitive-color 0xRRGGBB
 */
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <xcb/xcb.h>
#include <xcb/xcb_icccm.h>
#include <xcb/xcb_keysyms.h>

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void draw_rect(xcb_connection_t *c, xcb_window_t w, xcb_gcontext_t gc,
                      uint32_t color, int16_t x, int16_t y, uint16_t rw, uint16_t rh) {
    xcb_change_gc(c, gc, XCB_GC_FOREGROUND, &color);
    xcb_rectangle_t r = { x, y, rw, rh };
    xcb_poly_fill_rectangle(c, w, gc, 1u, &r);
}

int main(int argc, char **argv) {
    const char *title = "qwm-test-app";
    const char *mode = "static";
    const char *log_path = NULL;
    int32_t x = 10, y = 10;
    uint32_t w = 240u, h = 180u;
    uint32_t base_color = 0x00204080u;
    uint32_t alt_color  = 0x0020D040u;
    uint32_t sens_color = 0x00FF00FFu;
    int has_sens = 0;
    int32_t sx = 0, sy = 0;
    uint32_t sw = 0u, sh = 0u;
    uint32_t delay_ms = 120u;
    uint32_t interval_ms = 30u;
    uint32_t transient_wid = 0u;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--title") == 0 && i + 1 < argc) title = argv[++i];
        else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) mode = argv[++i];
        else if (strcmp(argv[i], "--log") == 0 && i + 1 < argc) log_path = argv[++i];
        else if (strcmp(argv[i], "--x") == 0 && i + 1 < argc) x = (int32_t)strtol(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--y") == 0 && i + 1 < argc) y = (int32_t)strtol(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--w") == 0 && i + 1 < argc) w = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--h") == 0 && i + 1 < argc) h = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--color") == 0 && i + 1 < argc) base_color = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--alt-color") == 0 && i + 1 < argc) alt_color = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--delay-ms") == 0 && i + 1 < argc) delay_ms = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--interval-ms") == 0 && i + 1 < argc) interval_ms = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--transient") == 0 && i + 1 < argc) transient_wid = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (strcmp(argv[i], "--sensitive-rect") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%d,%d,%u,%u", &sx, &sy, &sw, &sh) == 4) has_sens = 1;
        } else if (strcmp(argv[i], "--sensitive-color") == 0 && i + 1 < argc) {
            sens_color = (uint32_t)strtoul(argv[++i], NULL, 0);
        }
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    int scr_num = 0;
    xcb_connection_t *c = xcb_connect(NULL, &scr_num);
    if (!c || xcb_connection_has_error(c)) return 1;

    const xcb_setup_t *setup = xcb_get_setup(c);
    xcb_screen_t *scr = xcb_setup_roots_iterator(setup).data;
    xcb_key_symbols_t *ksyms = xcb_key_symbols_alloc(c);

    xcb_window_t win = xcb_generate_id(c);
    uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK;
    uint32_t vals[2] = {
        base_color,
        XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY |
        XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
        XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE
    };
    xcb_create_window(c, XCB_COPY_FROM_PARENT, win, scr->root,
                      (int16_t)x, (int16_t)y, (uint16_t)w, (uint16_t)h, 0u,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, scr->root_visual, mask, vals);

    xcb_icccm_set_wm_name(c, win, XCB_ATOM_STRING, 8u, (uint32_t)strlen(title), title);
    char cls_buf[96];
    int clen = snprintf(cls_buf, sizeof(cls_buf), "qwmtest%cQwmTest", '\0');
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8u, (uint32_t)clen, cls_buf);
    if (transient_wid != 0u) {
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_TRANSIENT_FOR,
                            XCB_ATOM_WINDOW, 32u, 1u, &transient_wid);
    }

    xcb_gcontext_t gc = xcb_generate_id(c);
    xcb_create_gc(c, gc, win, XCB_GC_FOREGROUND, &base_color);

    xcb_map_window(c, win);
    /* Explicitly position window */
    uint32_t cfg[2] = { (uint32_t)x, (uint32_t)y };
    xcb_configure_window(c, win, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, cfg);
    xcb_flush(c);

    printf("%u\n", (unsigned)win);
    fflush(stdout);

    FILE *logf = log_path ? fopen(log_path, "w") : NULL;
    uint32_t cur_color = base_color;
    uint32_t clicks = 0u;
    char typed[256] = {0};
    size_t typed_len = 0u;

    uint64_t pending_paint_at = 0u;
    uint32_t pending_paints_left = 0u;
    uint64_t destruct_at = 0u;
    uint64_t next_anim_at = (strcmp(mode, "animate") == 0) ? (now_ms() + interval_ms) : 0u;
    uint32_t anim_tick = 0u;

    /* Initial paint */
    draw_rect(c, win, gc, cur_color, 0, 0, (uint16_t)w, (uint16_t)h);
    if (has_sens) draw_rect(c, win, gc, sens_color, (int16_t)sx, (int16_t)sy, (uint16_t)sw, (uint16_t)sh);
    xcb_flush(c);

    int xfd = xcb_get_file_descriptor(c);
    while (!g_stop) {
        uint64_t t = now_ms();
        int timeout = -1;
        if (next_anim_at > 0u) {
            int rem = (next_anim_at > t) ? (int)(next_anim_at - t) : 0;
            if (timeout < 0 || rem < timeout) timeout = rem;
        }
        if (pending_paint_at > 0u) {
            int rem = (pending_paint_at > t) ? (int)(pending_paint_at - t) : 0;
            if (timeout < 0 || rem < timeout) timeout = rem;
        }
        if (destruct_at > 0u) {
            int rem = (destruct_at > t) ? (int)(destruct_at - t) : 0;
            if (timeout < 0 || rem < timeout) timeout = rem;
        }

        struct pollfd pfd = { .fd = xfd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1u, timeout);
        if (pr < 0) break;

        t = now_ms();
        if (destruct_at > 0u && t >= destruct_at) {
            xcb_destroy_window(c, win);
            xcb_flush(c);
            break;
        }
        if (next_anim_at > 0u && t >= next_anim_at) {
            anim_tick += 1u;
            cur_color = (anim_tick & 1u) ? alt_color : base_color;
            draw_rect(c, win, gc, cur_color, 0, 0, (uint16_t)w, (uint16_t)h);
            xcb_flush(c);
            next_anim_at = t + interval_ms;
        }
        if (pending_paint_at > 0u && t >= pending_paint_at) {
            cur_color = (cur_color == base_color) ? alt_color : base_color;
            draw_rect(c, win, gc, cur_color, 0, 0, (uint16_t)w, (uint16_t)h);
            if (has_sens) draw_rect(c, win, gc, sens_color, (int16_t)sx, (int16_t)sy, (uint16_t)sw, (uint16_t)sh);
            xcb_flush(c);
            if (pending_paints_left > 1u) {
                pending_paints_left -= 1u;
                pending_paint_at = t + 30u;
            } else {
                pending_paints_left = 0u;
                pending_paint_at = 0u;
            }
        }

        xcb_generic_event_t *ev;
        while ((ev = xcb_poll_for_event(c)) != NULL) {
            uint8_t rt = (uint8_t)(ev->response_type & 0x7Fu);
            if (rt == XCB_EXPOSE) {
                draw_rect(c, win, gc, cur_color, 0, 0, (uint16_t)w, (uint16_t)h);
                if (has_sens) draw_rect(c, win, gc, sens_color, (int16_t)sx, (int16_t)sy, (uint16_t)sw, (uint16_t)sh);
                xcb_flush(c);
            } else if (rt == XCB_CONFIGURE_NOTIFY) {
                xcb_configure_notify_event_t *cn = (xcb_configure_notify_event_t *)ev;
                w = cn->width;
                h = cn->height;
                draw_rect(c, win, gc, cur_color, 0, 0, (uint16_t)w, (uint16_t)h);
                if (has_sens) draw_rect(c, win, gc, sens_color, (int16_t)sx, (int16_t)sy, (uint16_t)sw, (uint16_t)sh);
                xcb_flush(c);
            } else if (rt == XCB_BUTTON_PRESS) {
                xcb_button_press_event_t *bp = (xcb_button_press_event_t *)ev;
                clicks += 1u;
                if (logf) {
                    fprintf(logf, "CLICK %u %d %d\n", clicks, (int)bp->event_x, (int)bp->event_y);
                    fflush(logf);
                }
                if (strcmp(mode, "reactive") == 0 || strcmp(mode, "form") == 0) {
                    if (bp->event_x >= 0 && bp->event_x < (int16_t)(w / 2u)) {
                        cur_color = (cur_color == base_color) ? alt_color : base_color;
                        draw_rect(c, win, gc, cur_color, 0, 0, (uint16_t)w, (uint16_t)h);
                        xcb_flush(c);
                    }
                } else if (strcmp(mode, "delayed") == 0) {
                    pending_paint_at = now_ms() + delay_ms;
                    pending_paints_left = 2u;
                } else if (strcmp(mode, "selfdestruct") == 0) {
                    destruct_at = now_ms() + delay_ms;
                }
            } else if (rt == XCB_KEY_PRESS) {
                xcb_key_press_event_t *kp = (xcb_key_press_event_t *)ev;
                int col = (kp->state & XCB_MOD_MASK_SHIFT) ? 1 : 0;
                xcb_keysym_t ks = xcb_key_symbols_get_keysym(ksyms, kp->detail, col);
                if (ks >= 0x20u && ks < 0x7Fu && typed_len + 1u < sizeof(typed)) {
                    typed[typed_len++] = (char)ks;
                    typed[typed_len] = '\0';
                    if (logf) {
                        fprintf(logf, "KEY %c TEXT %s\n", (char)ks, typed);
                        fflush(logf);
                    }
                }
                if (strcmp(mode, "form") == 0 || strcmp(mode, "reactive") == 0) {
                    cur_color = (cur_color == base_color) ? alt_color : base_color;
                    draw_rect(c, win, gc, cur_color, 0, 0, (uint16_t)w, (uint16_t)h);
                    xcb_flush(c);
                }
            }
            free(ev);
        }
    }

    if (logf) {
        fprintf(logf, "FINAL clicks=%u text=%s\n", clicks, typed);
        fclose(logf);
    }
    xcb_key_symbols_free(ksyms);
    xcb_disconnect(c);
    return 0;
}
