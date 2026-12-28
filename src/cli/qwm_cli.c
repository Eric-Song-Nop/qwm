/*
 * src/cli/qwm_cli.c — Minimal C17 CLI client for qwm (libc-only, zero X11 deps)
 */
#include "qwm/qwm_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int write_ppm(const char *path, const qwm_frame_view_t *v) {
    if (!path || !v || !v->pixels || v->meta.width == 0u || v->meta.height == 0u) {
        return -1;
    }
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    fprintf(fp, "P6\n%u %u\n255\n", v->meta.width, v->meta.height);
    size_t count = (size_t)v->meta.width * (size_t)v->meta.height;
    for (size_t i = 0u; i < count; i++) {
        uint32_t px = v->pixels[i]; /* X11 ZPixmap BGRA little-endian: B=0..7, G=8..15, R=16..23 */
        uint8_t rgb[3] = {
            (uint8_t)((px >> 16) & 0xFFu),
            (uint8_t)((px >> 8) & 0xFFu),
            (uint8_t)(px & 0xFFu)
        };
        if (fwrite(rgb, 1u, 3u, fp) != 3u) {
            fclose(fp);
            return -1;
        }
    }
    fclose(fp);
    return 0;
}

static const char *settle_outcome_name(uint32_t o) {
    switch (o) {
        case QWM_SETTLE_OBSERVED_QUIET: return "OBSERVED_QUIET";
        case QWM_SETTLE_NO_CHANGE:      return "NO_CHANGE";
        case QWM_SETTLE_TIMEOUT:        return "TIMEOUT";
        case QWM_SETTLE_WINDOW_GONE:    return "WINDOW_GONE";
        default:                        return "PENDING";
    }
}

static void usage(void) {
    fprintf(stderr,
        "Usage: qwm [--sock PATH] <command> [args...]\n"
        "Commands:\n"
        "  ping | stats | windows\n"
        "  capture [--win ID] [--out FILE.ppm]\n"
        "  tile --wins ID1,ID2,... [--cols N] [--w W] [--h H] [--out FILE.ppm]\n"
        "  input --win ID [--slot N] [--click X,Y | --move X,Y | --text STR | --key SYM]\n"
        "  settle --win ID --quiet-ms MS --timeout-ms MS [--click X,Y | --text STR | --noop] [--capture FILE.ppm]\n"
        "  anchors [--win ID] [--cdp-port PORT]\n"
        "  click-anchor --win ID --x RX --y RY --geom-epoch G --z-epoch Z [--slot N]\n"
        "  policy-mask --win ID --mask-id M --rect X,Y,W,H [--ttl-ms MS] [--fail reject|full]\n"
        "  policy-clear --win ID\n"
        "  policy-secret --secret STR\n"
        "  takeover-start [--port P] [--fps F] | takeover-stop | takeover-status\n"
        "  snapshot-save --pid PID --id ID [--base BASE] [--incremental]\n"
        "  snapshot-restore --id ID\n"
        "  snapshot-branch --base BASE --id ID [--workdir DIR] [--cmd CMD]\n"
        "  snapshot-status\n");
}

int main(int argc, char **argv) {
    const char *sock_path = getenv("QWM_SOCK");
    if (!sock_path || sock_path[0] == '\0') {
        sock_path = "/tmp/qwm/agent.sock";
    }

    int idx = 1;
    while (idx < argc && strcmp(argv[idx], "--sock") == 0) {
        if (idx + 1 >= argc) { usage(); return 2; }
        sock_path = argv[idx + 1];
        idx += 2;
    }
    if (idx >= argc) {
        usage();
        return 2;
    }
    const char *cmd = argv[idx++];

    qwm_client_t *c = qwm_client_connect(sock_path);
    if (!c) {
        fprintf(stderr, "{\"error\":\"connect_failed\",\"sock\":\"%s\"}\n", sock_path);
        return 1;
    }

    int exit_code = 0;

    if (strcmp(cmd, "ping") == 0) {
        int rc = qwm_client_ping(c);
        printf("{\"status\":%d}\n", rc);
        exit_code = (rc == QWM_OK) ? 0 : 1;
    } else if (strcmp(cmd, "stats") == 0) {
        qwm_stats_reply_t st;
        int rc = qwm_client_get_stats(c, &st);
        printf("{\"status\":%d,\"epoll_wakeups\":%llu,\"x11_events\":%llu,\"damage_events\":%llu,"
               "\"ipc_requests\":%llu,\"frames_agent\":%llu,\"frames_human\":%llu,"
               "\"redact_rejects\":%llu,\"redact_full_masks\":%llu,"
               "\"mpx_inputs\":%llu,\"single_focus_fallbacks\":%llu,"
               "\"anchor_occluded_aborts\":%llu,\"anchor_stale_aborts\":%llu,"
               "\"active_observers\":%u,\"pending_settles\":%u,\"takeover_active\":%u,"
               "\"managed_windows\":%u,\"timer_armed\":%u,\"shm\":%u,\"mpx\":%u,\"sync\":%u}\n",
               rc,
               (unsigned long long)st.epoll_wakeups,
               (unsigned long long)st.x11_events,
               (unsigned long long)st.damage_events,
               (unsigned long long)st.ipc_requests,
               (unsigned long long)st.frames_captured_agent,
               (unsigned long long)st.frames_captured_human,
               (unsigned long long)st.redact_rejects,
               (unsigned long long)st.redact_full_masks,
               (unsigned long long)st.mpx_inputs,
               (unsigned long long)st.single_focus_fallbacks,
               (unsigned long long)st.anchor_occluded_aborts,
               (unsigned long long)st.anchor_stale_aborts,
               st.active_observers, st.pending_settles, st.takeover_active,
               st.managed_windows, st.timer_armed,
               st.shm_available, st.mpx_available, st.sync_available);
        exit_code = (rc == QWM_OK) ? 0 : 1;
    } else if (strcmp(cmd, "windows") == 0) {
        qwm_list_windows_reply_t rep;
        int rc = qwm_client_list_windows(c, &rep);
        printf("{\"status\":%d,\"count\":%u,\"windows\":[", rc, rep.count);
        for (uint32_t i = 0u; i < rep.count && i < QWM_MAX_WINDOWS; i++) {
            const qwm_win_info_t *w = &rep.windows[i];
            if (i > 0u) printf(",");
            printf("{\"id\":%u,\"transient_for\":%u,\"x\":%d,\"y\":%d,\"w\":%u,\"h\":%u,"
                   "\"z\":%u,\"mapped\":%u,\"focus_mode\":%u,\"sensitive\":%u,"
                   "\"geom_epoch\":%llu,\"damage_seq\":%llu,\"title\":\"%s\",\"class\":\"%s\"}",
                   w->window_id, w->transient_for, w->x, w->y, w->w, w->h,
                   w->z_index, w->mapped, w->focus_mode, w->sensitive,
                   (unsigned long long)w->geom_epoch, (unsigned long long)w->damage_seq,
                   w->title, w->wm_class);
        }
        printf("]}\n");
        exit_code = (rc == QWM_OK) ? 0 : 1;
    } else if (strcmp(cmd, "capture") == 0) {
        uint32_t wid = 0u;
        const char *out_path = NULL;
        for (int i = idx; i < argc; i++) {
            if (strcmp(argv[i], "--win") == 0 && i + 1 < argc) wid = (uint32_t)strtoul(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_path = argv[++i];
        }
        qwm_frame_view_t v;
        int rc = qwm_client_capture_window(c, wid, &v);
        if (rc == QWM_OK && out_path) {
            (void)write_ppm(out_path, &v);
        }
        printf("{\"status\":%d,\"flags\":%u,\"window_id\":%u,\"w\":%u,\"h\":%u,\"stride\":%u,"
               "\"bytes\":%llu,\"masks_applied\":%u,\"copy_count\":%u,\"buf_class\":%u,"
               "\"geom_epoch\":%llu,\"policy_epoch\":%llu,\"damage_seq\":%llu}\n",
               rc, v.meta.flags, v.meta.window_id, v.meta.width, v.meta.height, v.meta.stride,
               (unsigned long long)v.meta.byte_size, v.meta.masks_applied, v.meta.copy_count,
               v.meta.buf_class, (unsigned long long)v.meta.geom_epoch,
               (unsigned long long)v.meta.policy_epoch, (unsigned long long)v.meta.damage_seq);
        qwm_frame_view_unmap(&v);
        exit_code = (rc == QWM_OK) ? 0 : 1;
    } else if (strcmp(cmd, "tile") == 0) {
        qwm_tile_req_t req;
        memset(&req, 0, sizeof(req));
        req.cols = 2u;
        req.tile_w = 320u;
        req.tile_h = 240u;
        const char *out_path = NULL;
        for (int i = idx; i < argc; i++) {
            if (strcmp(argv[i], "--wins") == 0 && i + 1 < argc) {
                char buf[256];
                strncpy(buf, argv[++i], sizeof(buf) - 1u);
                buf[sizeof(buf) - 1u] = '\0';
                char *tok = strtok(buf, ",");
                while (tok && req.count < QWM_MAX_TILE_WINS) {
                    req.window_ids[req.count++] = (uint32_t)strtoul(tok, NULL, 0);
                    tok = strtok(NULL, ",");
                }
            } else if (strcmp(argv[i], "--cols") == 0 && i + 1 < argc) req.cols = (uint32_t)strtoul(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--w") == 0 && i + 1 < argc) req.tile_w = (uint32_t)strtoul(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--h") == 0 && i + 1 < argc) req.tile_h = (uint32_t)strtoul(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_path = argv[++i];
        }
        qwm_frame_view_t v;
        int rc = qwm_client_capture_tile(c, &req, &v);
        if (rc == QWM_OK && out_path) (void)write_ppm(out_path, &v);
        printf("{\"status\":%d,\"w\":%u,\"h\":%u,\"bytes\":%llu,\"masks_applied\":%u,\"copy_count\":%u}\n",
               rc, v.meta.width, v.meta.height, (unsigned long long)v.meta.byte_size,
               v.meta.masks_applied, v.meta.copy_count);
        qwm_frame_view_unmap(&v);
        exit_code = (rc == QWM_OK) ? 0 : 1;
    } else if (strcmp(cmd, "input") == 0) {
        qwm_input_req_t req;
        memset(&req, 0, sizeof(req));
        req.button = 1u;
        req.press = 2u;
        for (int i = idx; i < argc; i++) {
            if (strcmp(argv[i], "--win") == 0 && i + 1 < argc) req.window_id = (uint32_t)strtoul(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--slot") == 0 && i + 1 < argc) req.slot_id = (uint32_t)strtoul(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--click") == 0 && i + 1 < argc) {
                req.kind = QWM_INPUT_POINTER_BUTTON;
                sscanf(argv[++i], "%d,%d", &req.x, &req.y);
            } else if (strcmp(argv[i], "--move") == 0 && i + 1 < argc) {
                req.kind = QWM_INPUT_POINTER_MOVE;
                sscanf(argv[++i], "%d,%d", &req.x, &req.y);
            } else if (strcmp(argv[i], "--text") == 0 && i + 1 < argc) {
                req.kind = QWM_INPUT_TEXT_ASCII;
                const char *s = argv[++i];
                size_t l = strlen(s);
                if (l >= sizeof(req.text)) l = sizeof(req.text) - 1u;
                memcpy(req.text, s, l);
                req.text_len = (uint32_t)l;
            } else if (strcmp(argv[i], "--key") == 0 && i + 1 < argc) {
                req.kind = QWM_INPUT_KEY;
                req.keysym = (uint32_t)strtoul(argv[++i], NULL, 0);
            }
        }
        qwm_input_reply_t rep;
        int rc = qwm_client_input_inject(c, &req, &rep);
        printf("{\"status\":%d,\"flags\":%u,\"focus_mode\":%u,\"slot_id\":%u,\"inject_ns\":%llu}\n",
               rc, rep.flags, rep.focus_mode, rep.slot_id, (unsigned long long)rep.inject_ns);
        exit_code = (rc == QWM_OK) ? 0 : 1;
    } else if (strcmp(cmd, "settle") == 0) {
        qwm_settle_req_t req;
        memset(&req, 0, sizeof(req));
        req.quiet_window_ms = 50u;
        req.timeout_ms = 1000u;
        req.action.button = 1u;
        req.action.press = 2u;
        const char *cap_path = NULL;
        for (int i = idx; i < argc; i++) {
            if (strcmp(argv[i], "--win") == 0 && i + 1 < argc) req.action.window_id = (uint32_t)strtoul(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--slot") == 0 && i + 1 < argc) req.action.slot_id = (uint32_t)strtoul(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--quiet-ms") == 0 && i + 1 < argc) req.quiet_window_ms = (uint32_t)strtoul(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) req.timeout_ms = (uint32_t)strtoul(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--click") == 0 && i + 1 < argc) {
                req.action.kind = QWM_INPUT_POINTER_BUTTON;
                sscanf(argv[++i], "%d,%d", &req.action.x, &req.action.y);
            } else if (strcmp(argv[i], "--text") == 0 && i + 1 < argc) {
                req.action.kind = QWM_INPUT_TEXT_ASCII;
                const char *s = argv[++i];
                size_t l = strlen(s);
                if (l >= sizeof(req.action.text)) l = sizeof(req.action.text) - 1u;
                memcpy(req.action.text, s, l);
                req.action.text_len = (uint32_t)l;
            } else if (strcmp(argv[i], "--noop") == 0) {
                req.action.kind = QWM_INPUT_NOOP;
            } else if (strcmp(argv[i], "--capture") == 0 && i + 1 < argc) {
                req.capture_frame = 1u;
                cap_path = argv[++i];
            }
        }
        qwm_settle_reply_t rep;
        qwm_frame_view_t fv;
        int rc = qwm_client_act_and_wait_settle(c, &req, &rep, req.capture_frame ? &fv : NULL);
        if (rc == QWM_OK && cap_path && fv.pixels) (void)write_ppm(cap_path, &fv);
        double first_ms = (rep.first_change_ns >= rep.start_ns && rep.first_change_ns > 0u)
                          ? (double)(rep.first_change_ns - rep.start_ns) / 1e6 : -1.0;
        double total_ms = (rep.done_ns >= rep.start_ns)
                          ? (double)(rep.done_ns - rep.start_ns) / 1e6 : -1.0;
        printf("{\"status\":%d,\"outcome\":\"%s\",\"outcome_code\":%u,\"damage_count\":%u,"
               "\"first_change_ms\":%.3f,\"total_ms\":%.3f}\n",
               rc, settle_outcome_name(rep.outcome), rep.outcome, rep.damage_count,
               first_ms, total_ms);
        if (req.capture_frame) qwm_frame_view_unmap(&fv);
        exit_code = (rc == QWM_OK) ? 0 : 1;
    } else if (strcmp(cmd, "anchors") == 0) {
        qwm_anchors_req_t req;
        memset(&req, 0, sizeof(req));
        for (int i = idx; i < argc; i++) {
            if (strcmp(argv[i], "--win") == 0 && i + 1 < argc) req.window_id = (uint32_t)strtoul(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--cdp-port") == 0 && i + 1 < argc) req.cdp_port = (uint32_t)strtoul(argv[++i], NULL, 0);
        }
        qwm_anchors_reply_t rep;
        int rc = qwm_client_get_anchors(c, &req, &rep);
        printf("{\"status\":%d,\"count\":%u,\"z_epoch\":%llu,\"atspi\":%u,\"cdp\":%u,\"anchors\":[",
               rc, rep.count, (unsigned long long)rep.z_epoch, rep.atspi_available, rep.cdp_available);
        for (uint32_t i = 0u; i < rep.count && i < QWM_MAX_ANCHORS; i++) {
            const qwm_anchor_t *a = &rep.anchors[i];
            if (i > 0u) printf(",");
            printf("{\"id\":%u,\"win\":%u,\"x\":%d,\"y\":%d,\"w\":%u,\"h\":%u,"
                   "\"click_x\":%d,\"click_y\":%d,\"geom_epoch\":%llu,\"z_epoch\":%llu,"
                   "\"occluded\":%u,\"occluder\":%u,\"source\":%u,\"role\":\"%s\",\"name\":\"%s\"}",
                   a->anchor_id, a->window_id, a->x, a->y, a->w, a->h,
                   a->click_x, a->click_y, (unsigned long long)a->geom_epoch,
                   (unsigned long long)a->z_epoch, a->occluded, a->occluder_wid,
                   a->source, a->role, a->name);
        }
        printf("]}\n");
        exit_code = (rc == QWM_OK) ? 0 : 1;
    } else if (strcmp(cmd, "click-anchor") == 0) {
        qwm_click_anchor_req_t req;
        memset(&req, 0, sizeof(req));
        req.button = 1u;
        for (int i = idx; i < argc; i++) {
            if (strcmp(argv[i], "--win") == 0 && i + 1 < argc) req.window_id = (uint32_t)strtoul(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--x") == 0 && i + 1 < argc) req.root_x = (int32_t)strtol(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--y") == 0 && i + 1 < argc) req.root_y = (int32_t)strtol(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--geom-epoch") == 0 && i + 1 < argc) req.expected_geom_epoch = strtoull(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--z-epoch") == 0 && i + 1 < argc) req.expected_z_epoch = strtoull(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--slot") == 0 && i + 1 < argc) req.slot_id = (uint32_t)strtoul(argv[++i], NULL, 0);
        }
        qwm_click_anchor_reply_t rep;
        int rc = qwm_client_click_anchor(c, &req, &rep);
        printf("{\"status\":%d,\"hit_window_id\":%u,\"current_geom_epoch\":%llu,\"current_z_epoch\":%llu}\n",
               rc, rep.hit_window_id, (unsigned long long)rep.current_geom_epoch,
               (unsigned long long)rep.current_z_epoch);
        exit_code = (rc == QWM_OK) ? 0 : 1;
    } else if (strcmp(cmd, "policy-mask") == 0) {
        qwm_policy_mask_req_t req;
        memset(&req, 0, sizeof(req));
        req.relative = 1u;
        req.fail_policy = QWM_FAIL_REJECT;
        for (int i = idx; i < argc; i++) {
            if (strcmp(argv[i], "--win") == 0 && i + 1 < argc) req.window_id = (uint32_t)strtoul(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--mask-id") == 0 && i + 1 < argc) req.mask_id = (uint32_t)strtoul(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--rect") == 0 && i + 1 < argc) sscanf(argv[++i], "%d,%d,%u,%u", &req.x, &req.y, &req.w, &req.h);
            else if (strcmp(argv[i], "--ttl-ms") == 0 && i + 1 < argc) req.ttl_ms = (uint32_t)strtoul(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--fail") == 0 && i + 1 < argc) {
                const char *fp = argv[++i];
                req.fail_policy = (strcmp(fp, "full") == 0) ? QWM_FAIL_FULL_MASK : QWM_FAIL_REJECT;
            }
        }
        qwm_policy_reply_t rep;
        int rc = qwm_client_policy_set_mask(c, &req, &rep);
        printf("{\"status\":%d,\"policy_epoch\":%llu,\"active_masks\":%u}\n",
               rc, (unsigned long long)rep.policy_epoch, rep.active_masks);
        exit_code = (rc == QWM_OK) ? 0 : 1;
    } else if (strcmp(cmd, "policy-clear") == 0) {
        uint32_t wid = 0u;
        for (int i = idx; i < argc; i++) {
            if (strcmp(argv[i], "--win") == 0 && i + 1 < argc) wid = (uint32_t)strtoul(argv[++i], NULL, 0);
        }
        qwm_policy_reply_t rep;
        int rc = qwm_client_policy_clear_mask(c, wid, &rep);
        printf("{\"status\":%d,\"policy_epoch\":%llu}\n", rc, (unsigned long long)rep.policy_epoch);
        exit_code = (rc == QWM_OK) ? 0 : 1;
    } else if (strcmp(cmd, "policy-secret") == 0) {
        const char *sec = NULL;
        for (int i = idx; i < argc; i++) {
            if (strcmp(argv[i], "--secret") == 0 && i + 1 < argc) sec = argv[++i];
        }
        qwm_policy_reply_t rep;
        int rc = qwm_client_policy_add_secret(c, sec, &rep);
        printf("{\"status\":%d,\"active_secrets\":%u}\n", rc, rep.active_secrets);
        exit_code = (rc == QWM_OK) ? 0 : 1;
    } else if (strcmp(cmd, "takeover-start") == 0) {
        qwm_takeover_req_t req;
        memset(&req, 0, sizeof(req));
        req.port = 8765u;
        req.fps = 15u;
        strcpy(req.bind_addr, "127.0.0.1");
        for (int i = idx; i < argc; i++) {
            if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) req.port = (uint32_t)strtoul(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) req.fps = (uint32_t)strtoul(argv[++i], NULL, 0);
        }
        qwm_takeover_reply_t rep;
        int rc = qwm_client_takeover_start(c, &req, &rep);
        printf("{\"status\":%d,\"active\":%u,\"port\":%u,\"pid\":%d,\"url\":\"%s\"}\n",
               rc, rep.active, rep.port, rep.sidecar_pid, rep.url);
        exit_code = (rc == QWM_OK) ? 0 : 1;
    } else if (strcmp(cmd, "takeover-stop") == 0) {
        qwm_takeover_reply_t rep;
        int rc = qwm_client_takeover_stop(c, &rep);
        printf("{\"status\":%d,\"active\":%u}\n", rc, rep.active);
        exit_code = (rc == QWM_OK) ? 0 : 1;
    } else if (strcmp(cmd, "takeover-status") == 0) {
        qwm_takeover_reply_t rep;
        int rc = qwm_client_takeover_status(c, &rep);
        printf("{\"status\":%d,\"active\":%u,\"port\":%u,\"pid\":%d,\"url\":\"%s\"}\n",
               rc, rep.active, rep.port, rep.sidecar_pid, rep.url);
        exit_code = (rc == QWM_OK) ? 0 : 1;
    } else if (strcmp(cmd, "snapshot-save") == 0 || strcmp(cmd, "snapshot-restore") == 0 ||
               strcmp(cmd, "snapshot-branch") == 0 || strcmp(cmd, "snapshot-status") == 0) {
        qwm_snapshot_req_t req;
        memset(&req, 0, sizeof(req));
        for (int i = idx; i < argc; i++) {
            if (strcmp(argv[i], "--pid") == 0 && i + 1 < argc) req.target_pid = (int32_t)strtol(argv[++i], NULL, 0);
            else if (strcmp(argv[i], "--id") == 0 && i + 1 < argc) strncpy(req.snap_id, argv[++i], sizeof(req.snap_id) - 1u);
            else if (strcmp(argv[i], "--base") == 0 && i + 1 < argc) strncpy(req.base_id, argv[++i], sizeof(req.base_id) - 1u);
            else if (strcmp(argv[i], "--workdir") == 0 && i + 1 < argc) strncpy(req.workdir, argv[++i], sizeof(req.workdir) - 1u);
            else if (strcmp(argv[i], "--cmd") == 0 && i + 1 < argc) strncpy(req.cmd, argv[++i], sizeof(req.cmd) - 1u);
            else if (strcmp(argv[i], "--incremental") == 0) req.incremental = 1u;
        }
        qwm_snapshot_reply_t rep;
        int rc;
        if (strcmp(cmd, "snapshot-save") == 0) rc = qwm_client_snapshot_save(c, &req, &rep);
        else if (strcmp(cmd, "snapshot-restore") == 0) rc = qwm_client_snapshot_restore(c, &req, &rep);
        else if (strcmp(cmd, "snapshot-branch") == 0) rc = qwm_client_snapshot_branch(c, &req, &rep);
        else rc = qwm_client_snapshot_status(c, &rep);
        printf("{\"status\":%d,\"backend\":%u,\"restored_pid\":%d,\"dump_bytes\":%llu,"
               "\"delta_bytes\":%llu,\"elapsed_us\":%llu,\"detail\":\"%s\"}\n",
               rc, rep.backend, rep.restored_pid, (unsigned long long)rep.dump_bytes,
               (unsigned long long)rep.delta_bytes, (unsigned long long)rep.elapsed_us, rep.detail);
        exit_code = (rc == QWM_OK) ? 0 : 1;
    } else {
        usage();
        exit_code = 2;
    }

    qwm_client_close(c);
    return exit_code;
}
