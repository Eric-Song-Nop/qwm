/*
 * examples/minimal_c_client.c — Minimal C17 client demonstrating qwm IPC/SHM protocol:
 *   1. Connect to agent.sock (libc-only, zero X11 dependency)
 *   2. List managed windows
 *   3. Inject click + act_and_wait_settle with sealed memfd frame capture
 *   4. Query semantic anchors and perform pre-injection-verified click
 *
 * Build: gcc -std=c17 -Iinclude examples/minimal_c_client.c build/libqwm.a -o minimal_client -lrt
 */
#include "qwm/qwm_client.h"
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    const char *sock = (argc > 1) ? argv[1] : "/tmp/qwm/agent.sock";
    qwm_client_t *c = qwm_client_connect(sock);
    if (!c) {
        fprintf(stderr, "Failed to connect to %s\n", sock);
        return 1;
    }

    qwm_list_windows_reply_t wl;
    if (qwm_client_list_windows(c, &wl) != QWM_OK || wl.count == 0u) {
        fprintf(stderr, "No mapped windows found.\n");
        qwm_client_close(c);
        return 1;
    }
    uint32_t wid = wl.windows[0].window_id;
    printf("Target window %u (%ux%u title='%s')\n",
           wid, wl.windows[0].w, wl.windows[0].h, wl.windows[0].title);

    /* Demand-driven act_and_wait_settle with sealed RO memfd capture */
    qwm_settle_req_t sreq;
    memset(&sreq, 0, sizeof(sreq));
    sreq.action.window_id = wid;
    sreq.action.slot_id   = 0u;
    sreq.action.kind      = QWM_INPUT_POINTER_BUTTON;
    sreq.action.x         = 40;
    sreq.action.y         = 40;
    sreq.action.button    = 1u;
    sreq.action.press     = 2u;
    sreq.quiet_window_ms  = 40u;
    sreq.timeout_ms       = 1000u;
    sreq.capture_frame    = 1u;

    qwm_settle_reply_t srep;
    qwm_frame_view_t view;
    if (qwm_client_act_and_wait_settle(c, &sreq, &srep, &view) == QWM_OK) {
        printf("Settle outcome=%u damage=%u frame=%ux%u top_left_pixel=0x%08x\n",
               srep.outcome, srep.damage_count, view.meta.width, view.meta.height,
               view.pixels ? view.pixels[0] : 0u);
        qwm_frame_view_unmap(&view);
    }

    /* Semantic anchor query + pre-injection verified click */
    qwm_anchors_req_t areq = { .window_id = wid, .cdp_port = 0u };
    qwm_anchors_reply_t arep;
    if (qwm_client_get_anchors(c, &areq, &arep) == QWM_OK && arep.count > 0u) {
        const qwm_anchor_t *a = &arep.anchors[0];
        qwm_click_anchor_req_t creq = {
            .window_id           = a->window_id,
            .root_x              = a->click_x,
            .root_y              = a->click_y,
            .expected_geom_epoch = a->geom_epoch,
            .expected_z_epoch    = a->z_epoch,
            .button              = 1u,
            .slot_id             = 0u
        };
        qwm_click_anchor_reply_t crep;
        int crc = qwm_client_click_anchor(c, &creq, &crep);
        printf("Verified anchor click status=%d hit_wid=%u\n", crc, crep.hit_window_id);
    }

    qwm_client_close(c);
    return 0;
}
