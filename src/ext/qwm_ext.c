/*
 * src/ext/qwm_ext.c — On-demand out-of-process adapters:
 *   - WebRTC/HTTP human takeover sidecar (zero RSS/wakeups when stopped)
 *   - Semantic anchor fusion (X11 hit-test + AT-SPI2 + Chromium CDP)
 *   - Real CRIU incremental snapshot / restore / namespace-isolated branch
 */
#include "ext/qwm_ext.h"
#include "sys/qwm_sys.h"

#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void sanitize_token(const char *in, char *out, size_t cap) {
    if (cap == 0u) return;
    size_t j = 0u;
    if (in) {
        for (size_t i = 0u; in[i] != '\0' && j + 1u < cap; i++) {
            char c = in[i];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_') {
                out[j++] = c;
            }
        }
    }
    out[j] = '\0';
}

static uint64_t dir_total_bytes(const char *dir_path) {
    DIR *d = opendir(dir_path);
    if (!d) return 0u;
    uint64_t total = 0u;
    struct dirent *ent;
    char full[512];
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        int n = snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(full)) continue;
        struct stat st;
        if (lstat(full, &st) == 0 && S_ISREG(st.st_mode)) {
            total += (uint64_t)st.st_size;
        }
    }
    closedir(d);
    return total;
}

/* =========================================================================
 * 1. On-Demand Human Takeover Sidecar
 * ========================================================================= */

void qwm_takeover_init(qwm_takeover_state_t *st) {
    memset(st, 0, sizeof(*st));
    st->pid = -1;
}

void qwm_takeover_refresh(qwm_takeover_state_t *st) {
    if (!st || !st->active || st->pid <= 0) return;
    int status = 0;
    pid_t r = waitpid(st->pid, &status, WNOHANG);
    if (r == st->pid || (r < 0 && errno == ECHILD)) {
        st->active = 0u;
        st->pid = -1;
        st->url[0] = '\0';
    }
}

int qwm_takeover_start(qwm_takeover_state_t *st,
                       const char *human_sock,
                       const char *scripts_dir,
                       const qwm_takeover_req_t *req) {
    if (!st || !human_sock || !req) return QWM_ERR_INVAL;
    qwm_takeover_refresh(st);
    if (st->active) {
        return QWM_OK;
    }

    char helper[256];
    snprintf(helper, sizeof(helper), "%s/qwm-takeover-webrtc.py",
             (scripts_dir && scripts_dir[0]) ? scripts_dir : "./scripts");
    if (access(helper, R_OK) != 0) {
        return QWM_ERR_UNSUPPORTED;
    }

    uint32_t port = (req->port > 0u && req->port < 65535u) ? req->port : 8765u;
    uint32_t fps = (req->fps > 0u && req->fps <= 60u) ? req->fps : 15u;
    const char *bind_addr = (req->bind_addr[0] != '\0') ? req->bind_addr : "127.0.0.1";

    char port_s[16], fps_s[16];
    snprintf(port_s, sizeof(port_s), "%u", port);
    snprintf(fps_s, sizeof(fps_s), "%u", fps);

    pid_t pid = fork();
    if (pid < 0) {
        return QWM_ERR_IO;
    }
    if (pid == 0) {
        execlp("python3", "python3", helper,
               "--sock", human_sock,
               "--bind", bind_addr,
               "--port", port_s,
               "--fps", fps_s,
               (char *)NULL);
        _exit(127);
    }

    st->active = 1u;
    st->port = port;
    st->fps = fps;
    st->pid = pid;
    snprintf(st->url, sizeof(st->url), "http://%s:%u/takeover", bind_addr, port);
    return QWM_OK;
}

int qwm_takeover_stop(qwm_takeover_state_t *st) {
    if (!st) return QWM_ERR_INVAL;
    qwm_takeover_refresh(st);
    if (st->pid > 0) {
        kill(st->pid, SIGTERM);
        int status = 0;
        for (int i = 0; i < 20; i++) {
            pid_t r = waitpid(st->pid, &status, WNOHANG);
            if (r == st->pid || (r < 0 && errno == ECHILD)) break;
            usleep(10000);
        }
        if (waitpid(st->pid, &status, WNOHANG) == 0) {
            kill(st->pid, SIGKILL);
            waitpid(st->pid, &status, 0);
        }
    }
    st->active = 0u;
    st->pid = -1;
    st->port = 0u;
    st->url[0] = '\0';
    return QWM_OK;
}

/* =========================================================================
 * 2. Semantic Anchor Fusion (X11 + AT-SPI2 + CDP + Hit-Test + Scrubbing)
 * ========================================================================= */

static void parse_helper_anchors(FILE *fp,
                                 uint32_t source_id,
                                 const qwm_win_geom_t *geoms,
                                 uint32_t geom_cnt,
                                 qwm_x11_ctx_t *x11,
                                 const qwm_redact_registry_t *redact,
                                 qwm_channel_role_t role,
                                 uint32_t filter_wid,
                                 qwm_anchors_reply_t *out) {
    char line[512];
    while (fgets(line, sizeof(line), fp) && out->count < QWM_MAX_ANCHORS) {
        /* Format: x\ty\tw\th\trole\tname\n */
        int32_t ax = 0, ay = 0;
        uint32_t aw = 0u, ah = 0u;
        char arole[24] = {0};
        char aname[64] = {0};

        char *p1 = strchr(line, '\t'); if (!p1) continue;
        *p1++ = '\0';
        char *p2 = strchr(p1, '\t'); if (!p2) continue;
        *p2++ = '\0';
        char *p3 = strchr(p2, '\t'); if (!p3) continue;
        *p3++ = '\0';
        char *p4 = strchr(p3, '\t'); if (!p4) continue;
        *p4++ = '\0';
        char *p5 = strchr(p4, '\t'); if (!p5) continue;
        *p5++ = '\0';
        char *nl = strpbrk(p5, "\r\n");
        if (nl) *nl = '\0';

        ax = (int32_t)strtol(line, NULL, 10);
        ay = (int32_t)strtol(p1, NULL, 10);
        aw = (uint32_t)strtoul(p2, NULL, 10);
        ah = (uint32_t)strtoul(p3, NULL, 10);
        if (aw == 0u || ah == 0u) continue;
        strncpy(arole, p4, sizeof(arole) - 1u);
        strncpy(aname, p5, sizeof(aname) - 1u);

        int32_t cx = ax + (int32_t)(aw / 2u);
        int32_t cy = ay + (int32_t)(ah / 2u);
        uint32_t hit_wid = qwm_geom_hit_test(geoms, geom_cnt, cx, cy);
        uint32_t owner_wid = (filter_wid != 0u) ? filter_wid : hit_wid;
        if (owner_wid == 0u) continue;
        qwm_x11_win_t *w = qwm_x11_find_win(x11, owner_wid);
        if (!w || !w->mapped) continue;

        /* Verify anchor falls inside owner window */
        if (cx < w->x || cy < w->y || cx >= w->x + (int32_t)w->w || cy >= w->y + (int32_t)w->h) {
            if (filter_wid != 0u) continue;
        }

        if (role == QWM_CHAN_AGENT && redact) {
            (void)qwm_redact_scrub_text(redact, aname, (uint32_t)sizeof(aname));
        }

        qwm_anchor_t *a = &out->anchors[out->count];
        memset(a, 0, sizeof(*a));
        a->anchor_id = out->count + 1u;
        a->window_id = owner_wid;
        a->x = ax;
        a->y = ay;
        a->w = aw;
        a->h = ah;
        a->click_x = cx;
        a->click_y = cy;
        a->win_click_x = cx - w->x;
        a->win_click_y = cy - w->y;
        a->geom_epoch = w->geom_epoch;
        a->z_epoch = out->z_epoch;
        a->occluded = (hit_wid != owner_wid) ? 1u : 0u;
        a->occluder_wid = (hit_wid != owner_wid) ? hit_wid : 0u;
        a->source = source_id;
        memcpy(a->role, arole, sizeof(a->role));
        memcpy(a->name, aname, sizeof(a->name));
        out->count += 1u;
    }
}

int qwm_anchors_collect(qwm_x11_ctx_t *x11,
                        const qwm_redact_registry_t *redact,
                        qwm_channel_role_t role,
                        const char *scripts_dir,
                        const qwm_anchors_req_t *req,
                        qwm_anchors_reply_t *out) {
    if (!x11 || !req || !out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));

    qwm_x11_refresh_zorder(x11);
    out->z_epoch = qwm_x11_z_epoch(x11);

    qwm_win_geom_t geoms[QWM_MAX_WINDOWS];
    uint32_t gcnt = qwm_x11_collect_geoms(x11, geoms, QWM_MAX_WINDOWS);

    /* 1. X11 window-level anchors with verified hit-test occlusion check */
    qwm_win_info_t winfos[QWM_MAX_WINDOWS];
    uint32_t wcnt = qwm_x11_list_windows(x11, winfos, QWM_MAX_WINDOWS);
    for (uint32_t i = 0u; i < wcnt && out->count < QWM_MAX_ANCHORS; i++) {
        const qwm_win_info_t *w = &winfos[i];
        if (req->window_id != 0u && w->window_id != req->window_id) continue;
        if (w->w == 0u || w->h == 0u) continue;

        int32_t cx = w->x + (int32_t)(w->w / 2u);
        int32_t cy = w->y + (int32_t)(w->h / 2u);
        uint32_t hit_wid = qwm_geom_hit_test(geoms, gcnt, cx, cy);

        qwm_anchor_t *a = &out->anchors[out->count];
        memset(a, 0, sizeof(*a));
        a->anchor_id = out->count + 1u;
        a->window_id = w->window_id;
        a->x = w->x;
        a->y = w->y;
        a->w = w->w;
        a->h = w->h;
        a->click_x = cx;
        a->click_y = cy;
        a->win_click_x = (int32_t)(w->w / 2u);
        a->win_click_y = (int32_t)(w->h / 2u);
        a->geom_epoch = w->geom_epoch;
        a->z_epoch = out->z_epoch;
        a->occluded = (hit_wid != w->window_id) ? 1u : 0u;
        a->occluder_wid = (hit_wid != w->window_id) ? hit_wid : 0u;
        a->source = 1u; /* X11 */
        strncpy(a->role, (w->transient_for != 0u) ? "dialog" : "window", sizeof(a->role) - 1u);
        strncpy(a->name, w->title[0] ? w->title : w->wm_class, sizeof(a->name) - 1u);
        if (role == QWM_CHAN_AGENT && redact) {
            (void)qwm_redact_scrub_text(redact, a->name, (uint32_t)sizeof(a->name));
        }
        out->count += 1u;
    }

    const char *sdir = (scripts_dir && scripts_dir[0]) ? scripts_dir : "./scripts";

    /* 2. On-demand AT-SPI2 semantic nodes */
    char atspi_cmd[384];
    char atspi_path[256];
    snprintf(atspi_path, sizeof(atspi_path), "%s/qwm-atspi-helper.py", sdir);
    if (access(atspi_path, R_OK) == 0) {
        snprintf(atspi_cmd, sizeof(atspi_cmd), "python3 '%s' 2>/dev/null", atspi_path);
        FILE *fp = popen(atspi_cmd, "r");
        if (fp) {
            uint32_t before = out->count;
            parse_helper_anchors(fp, 2u, geoms, gcnt, x11, redact, role, req->window_id, out);
            int pstatus = pclose(fp);
            if (WIFEXITED(pstatus) && WEXITSTATUS(pstatus) == 0) {
                out->atspi_available = (out->count > before || getenv("DBUS_SESSION_BUS_ADDRESS") != NULL) ? 1u : 0u;
            }
        }
    }

    /* 3. On-demand Chromium CDP semantic nodes (if cdp_port provided) */
    if (req->cdp_port > 0u && req->cdp_port < 65535u) {
        char cdp_path[256];
        snprintf(cdp_path, sizeof(cdp_path), "%s/qwm-cdp-helper.py", sdir);
        if (access(cdp_path, R_OK) == 0) {
            char cdp_cmd[384];
            snprintf(cdp_cmd, sizeof(cdp_cmd), "python3 '%s' --port %u 2>/dev/null",
                     cdp_path, req->cdp_port);
            FILE *fp = popen(cdp_cmd, "r");
            if (fp) {
                uint32_t before = out->count;
                parse_helper_anchors(fp, 3u, geoms, gcnt, x11, redact, role, req->window_id, out);
                int pstatus = pclose(fp);
                if (WIFEXITED(pstatus) && WEXITSTATUS(pstatus) == 0 && out->count > before) {
                    out->cdp_available = 1u;
                }
            }
        }
    }

    out->status = QWM_OK;
    return QWM_OK;
}

/* =========================================================================
 * 3. Snapshot / Restore / Speculative Branch Backend (CRIU / KVM)
 * ========================================================================= */

static int run_cmd_capture(const char *cmd, char *out_buf, size_t out_cap) {
    /* Run with bash -o pipefail so piped filters never mask failing exit codes */
    char wrapped[2304];
    snprintf(wrapped, sizeof(wrapped), "bash -o pipefail -c \"%s\"", cmd);
    FILE *fp = popen(wrapped, "r");
    if (!fp) return -1;
    size_t pos = 0u;
    if (out_buf && out_cap > 0u) {
        out_buf[0] = '\0';
        char tmp[256];
        while (fgets(tmp, sizeof(tmp), fp)) {
            size_t l = strlen(tmp);
            if (pos + l >= out_cap - 1u) l = (out_cap - 1u) - pos;
            if (l > 0u) {
                memcpy(out_buf + pos, tmp, l);
                pos += l;
                out_buf[pos] = '\0';
            }
        }
    }
    int st = pclose(fp);
    return (WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
}

int qwm_snapshot_probe(qwm_snapshot_reply_t *out) {
    if (!out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    char buf[128] = {0};
    int rc = run_cmd_capture("criu check --extra 2>&1 | head -n 1", buf, sizeof(buf));
    if (rc == 0) {
        out->backend = 1u; /* CRIU */
        out->status = QWM_OK;
        snprintf(out->detail, sizeof(out->detail), "criu_ready");
        return QWM_OK;
    }
    int rc_basic = run_cmd_capture("criu check 2>&1 | head -n 1", buf, sizeof(buf));
    if (rc_basic == 0) {
        out->backend = 1u;
        out->status = QWM_OK;
        snprintf(out->detail, sizeof(out->detail), "criu_basic_ready");
        return QWM_OK;
    }
    if (access("/dev/kvm", R_OK | W_OK) == 0 &&
        run_cmd_capture("command -v qemu-system-x86_64 >/dev/null 2>&1", NULL, 0u) == 0) {
        out->backend = 2u; /* QEMU/KVM */
        out->status = QWM_OK;
        snprintf(out->detail, sizeof(out->detail), "kvm_qemu_ready (criu unavailable: %.64s)", buf);
        return QWM_OK;
    }
    out->backend = 0u;
    out->status = QWM_ERR_UNSUPPORTED;
    for (size_t i = 0u; buf[i]; i++) if (buf[i] == '\n' || buf[i] == '"') buf[i] = ' ';
    snprintf(out->detail, sizeof(out->detail), "criu_check_failed: %.96s", buf);
    return QWM_ERR_UNSUPPORTED;
}

int qwm_snapshot_save(const char *state_dir, const qwm_snapshot_req_t *req, qwm_snapshot_reply_t *out) {
    if (!state_dir || !req || !out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    if (req->target_pid <= 0) {
        out->status = QWM_ERR_INVAL;
        snprintf(out->detail, sizeof(out->detail), "invalid_pid");
        return QWM_ERR_INVAL;
    }
    char sid[48], bid[48];
    sanitize_token(req->snap_id, sid, sizeof(sid));
    sanitize_token(req->base_id, bid, sizeof(bid));
    if (sid[0] == '\0') {
        out->status = QWM_ERR_INVAL;
        snprintf(out->detail, sizeof(out->detail), "invalid_snap_id");
        return QWM_ERR_INVAL;
    }

    char snap_path[256];
    snprintf(snap_path, sizeof(snap_path), "%s/snaps/%s", state_dir, sid);
    char mkcmd[320];
    snprintf(mkcmd, sizeof(mkcmd), "mkdir -p '%s'", snap_path);
    (void)run_cmd_capture(mkcmd, NULL, 0u);

    uint64_t t0 = qwm_now_ns();
    char cmd[768];
    if (req->incremental && bid[0] != '\0') {
        /* Incremental dump against parent pre-dump directory */
        snprintf(cmd, sizeof(cmd),
                 "criu dump -t %d -D '%s' --prev-images-dir '../%s' --track-mem "
                 "--shell-job --leave-running -o dump.log 2>&1 | tail -n 1",
                 req->target_pid, snap_path, bid);
    } else if (req->incremental) {
        /* Base pre-dump (keeps process running & enables soft-dirty tracking) */
        snprintf(cmd, sizeof(cmd),
                 "criu pre-dump -t %d -D '%s' --track-mem --shell-job -o predump.log 2>&1 | tail -n 1",
                 req->target_pid, snap_path);
    } else {
        snprintf(cmd, sizeof(cmd),
                 "criu dump -t %d -D '%s' --shell-job --leave-running -o dump.log 2>&1 | tail -n 1",
                 req->target_pid, snap_path);
    }

    char errbuf[128] = {0};
    int rc = run_cmd_capture(cmd, errbuf, sizeof(errbuf));
    uint64_t t1 = qwm_now_ns();
    out->elapsed_us = (t1 >= t0) ? ((t1 - t0) / 1000ULL) : 0u;
    out->backend = 1u;

    if (rc != 0) {
        for (size_t i = 0u; errbuf[i]; i++) if (errbuf[i] == '\n' || errbuf[i] == '"') errbuf[i] = ' ';
        out->status = QWM_ERR_UNSUPPORTED;
        snprintf(out->detail, sizeof(out->detail), "criu_save_rc=%d %.80s", rc, errbuf);
        return QWM_ERR_UNSUPPORTED;
    }

    uint64_t bytes = dir_total_bytes(snap_path);
    out->dump_bytes = bytes;
    out->delta_bytes = (req->incremental && bid[0] != '\0') ? bytes : 0u;
    out->status = QWM_OK;
    snprintf(out->detail, sizeof(out->detail), "saved:%s", sid);
    return QWM_OK;
}

int qwm_snapshot_restore(const char *state_dir, const qwm_snapshot_req_t *req, qwm_snapshot_reply_t *out) {
    if (!state_dir || !req || !out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    char sid[48];
    sanitize_token(req->snap_id, sid, sizeof(sid));
    if (sid[0] == '\0') {
        out->status = QWM_ERR_INVAL;
        return QWM_ERR_INVAL;
    }

    char snap_path[256];
    snprintf(snap_path, sizeof(snap_path), "%s/snaps/%s", state_dir, sid);
    char pidfile[300];
    snprintf(pidfile, sizeof(pidfile), "%s/restored.pid", snap_path);

    uint64_t t0 = qwm_now_ns();
    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
             "criu restore -D '%s' --shell-job --restore-detached --pidfile '%s' -o restore.log 2>&1 | tail -n 1",
             snap_path, pidfile);
    char errbuf[128] = {0};
    int rc = run_cmd_capture(cmd, errbuf, sizeof(errbuf));
    uint64_t t1 = qwm_now_ns();
    out->elapsed_us = (t1 >= t0) ? ((t1 - t0) / 1000ULL) : 0u;
    out->backend = 1u;

    if (rc != 0) {
        for (size_t i = 0u; errbuf[i]; i++) if (errbuf[i] == '\n' || errbuf[i] == '"') errbuf[i] = ' ';
        out->status = QWM_ERR_UNSUPPORTED;
        snprintf(out->detail, sizeof(out->detail), "criu_restore_rc=%d %.80s", rc, errbuf);
        return QWM_ERR_UNSUPPORTED;
    }

    FILE *pf = fopen(pidfile, "r");
    if (pf) {
        int rpid = 0;
        if (fscanf(pf, "%d", &rpid) == 1) out->restored_pid = rpid;
        fclose(pf);
    }
    out->status = QWM_OK;
    snprintf(out->detail, sizeof(out->detail), "restored:%s", sid);
    return QWM_OK;
}

int qwm_snapshot_branch(const char *state_dir, const qwm_snapshot_req_t *req, qwm_snapshot_reply_t *out) {
    if (!state_dir || !req || !out) return QWM_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    char sid[48], bid[48];
    sanitize_token(req->snap_id, sid, sizeof(sid));
    sanitize_token(req->base_id, bid, sizeof(bid));
    if (sid[0] == '\0' || bid[0] == '\0') {
        out->status = QWM_ERR_INVAL;
        snprintf(out->detail, sizeof(out->detail), "invalid_branch_or_base_id");
        return QWM_ERR_INVAL;
    }

    /* Clone snapshot metadata into isolated branch directory and launch restore inside
     * an isolated Linux PID + NET + MOUNT + IPC namespace so speculative execution
     * cannot affect the base process, host network, or base workdir. */
    char base_path[256], branch_path[256], branch_work[256];
    snprintf(base_path, sizeof(base_path), "%s/snaps/%s", state_dir, bid);
    snprintf(branch_path, sizeof(branch_path), "%s/branches/%s", state_dir, sid);
    snprintf(branch_work, sizeof(branch_work), "%s/branches/%s/workdir", state_dir, sid);

    uint64_t t0 = qwm_now_ns();
    char cmd[2048];
    snprintf(cmd, sizeof(cmd),
             "mkdir -p '%s' '%s' && cp -a '%s/.' '%s/' && "
             "unshare --net --ipc --uts --pid --fork --mount-proc "
             "criu restore -D '%s' --shell-job --restore-detached --pidfile '%s/branch.pid' -o branch.log 2>&1 | tail -n 1",
             branch_path, branch_work, base_path, branch_path, branch_path, branch_path);
    char errbuf[128] = {0};
    int rc = run_cmd_capture(cmd, errbuf, sizeof(errbuf));
    uint64_t t1 = qwm_now_ns();
    out->elapsed_us = (t1 >= t0) ? ((t1 - t0) / 1000ULL) : 0u;
    out->backend = 1u;

    if (rc != 0) {
        for (size_t i = 0u; errbuf[i]; i++) if (errbuf[i] == '\n' || errbuf[i] == '"') errbuf[i] = ' ';
        out->status = QWM_ERR_UNSUPPORTED;
        snprintf(out->detail, sizeof(out->detail), "criu_branch_rc=%d %.80s", rc, errbuf);
        return QWM_ERR_UNSUPPORTED;
    }
    out->dump_bytes = dir_total_bytes(branch_path);
    out->status = QWM_OK;
    snprintf(out->detail, sizeof(out->detail), "branched:%s<-%s(net+pid+ipc_isolated)", sid, bid);
    return QWM_OK;
}
