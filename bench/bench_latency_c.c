/*
 * bench/bench_latency_c.c — In-process libqwm.a C benchmark measuring pure
 * input -> XDamage -> MIT-SHM -> Agent redacted memfd readback latency (zero CLI spawn overhead).
 */
#include "qwm/qwm_client.h"
#include "sys/qwm_sys.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int cmp_dbl(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

static double pct(double *arr, int n, double p) {
    int idx = (int)((p / 100.0) * (double)n + 0.999999) - 1;
    if (idx < 0) idx = 0;
    if (idx >= n) idx = n - 1;
    return arr[idx];
}

int main(int argc, char **argv) {
    if (argc < 4) return 2;
    const char *sock = argv[1];
    uint32_t wid = (uint32_t)strtoul(argv[2], NULL, 0);
    int samples = atoi(argv[3]);
    if (samples < 1) samples = 30;
    if (samples > 500) samples = 500;

    qwm_client_t *c = qwm_client_connect(sock);
    if (!c) return 1;

    double total_ms[500];
    double first_dmg_ms[500];
    double settle_30_ms[500];

    /* Warmup */
    for (int i = 0; i < 3; i++) {
        qwm_settle_req_t req;
        memset(&req, 0, sizeof(req));
        req.action.window_id = wid;
        req.action.kind = QWM_INPUT_POINTER_BUTTON;
        req.action.x = 40; req.action.y = 40; req.action.button = 1u; req.action.press = 2u;
        req.quiet_window_ms = 0u; req.timeout_ms = 500u; req.capture_frame = 1u;
        qwm_settle_reply_t rep;
        qwm_frame_view_t fv;
        if (qwm_client_act_and_wait_settle(c, &req, &rep, &fv) == QWM_OK) {
            qwm_frame_view_unmap(&fv);
        }
    }

    for (int i = 0; i < samples; i++) {
        qwm_settle_req_t req;
        memset(&req, 0, sizeof(req));
        req.action.window_id = wid;
        req.action.kind = QWM_INPUT_POINTER_BUTTON;
        req.action.x = 40; req.action.y = 40; req.action.button = 1u; req.action.press = 2u;
        req.quiet_window_ms = 0u;
        req.timeout_ms = 500u;
        req.capture_frame = 1u;

        qwm_settle_reply_t rep;
        qwm_frame_view_t fv;
        uint64_t t0 = qwm_now_ns();
        int rc = qwm_client_act_and_wait_settle(c, &req, &rep, &fv);
        volatile uint32_t sample_px = (rc == QWM_OK && fv.pixels) ? fv.pixels[0] : 0u;
        (void)sample_px;
        uint64_t t1 = qwm_now_ns();
        qwm_frame_view_unmap(&fv);

        total_ms[i] = (double)(t1 - t0) / 1e6;
        first_dmg_ms[i] = (rep.first_change_ns >= rep.start_ns)
                          ? (double)(rep.first_change_ns - rep.start_ns) / 1e6 : 0.0;
    }

    for (int i = 0; i < samples; i++) {
        qwm_settle_req_t req;
        memset(&req, 0, sizeof(req));
        req.action.window_id = wid;
        req.action.kind = QWM_INPUT_POINTER_BUTTON;
        req.action.x = 40; req.action.y = 40; req.action.button = 1u; req.action.press = 2u;
        req.quiet_window_ms = 30u;
        req.timeout_ms = 500u;
        req.capture_frame = 1u;

        qwm_settle_reply_t rep;
        qwm_frame_view_t fv;
        uint64_t t0 = qwm_now_ns();
        int rc = qwm_client_act_and_wait_settle(c, &req, &rep, &fv);
        volatile uint32_t sample_px = (rc == QWM_OK && fv.pixels) ? fv.pixels[0] : 0u;
        (void)sample_px;
        uint64_t t1 = qwm_now_ns();
        qwm_frame_view_unmap(&fv);
        settle_30_ms[i] = (double)(t1 - t0) / 1e6;
    }

    qsort(total_ms, (size_t)samples, sizeof(double), cmp_dbl);
    qsort(first_dmg_ms, (size_t)samples, sizeof(double), cmp_dbl);
    qsort(settle_30_ms, (size_t)samples, sizeof(double), cmp_dbl);

    double mean_t = 0.0;
    for (int i = 0; i < samples; i++) mean_t += total_ms[i];
    mean_t /= (double)samples;

    printf("{\"samples\":%d,\"input_to_changed_frame_p50_ms\":%.3f,\"input_to_changed_frame_p99_ms\":%.3f,"
           "\"input_to_changed_frame_mean_ms\":%.3f,\"first_damage_p50_ms\":%.3f,"
           "\"settle_30ms_total_p50_ms\":%.3f,\"settle_30ms_total_p99_ms\":%.3f}\n",
           samples,
           pct(total_ms, samples, 50.0), pct(total_ms, samples, 99.0), mean_t,
           pct(first_dmg_ms, samples, 50.0),
           pct(settle_30_ms, samples, 50.0), pct(settle_30_ms, samples, 99.0));

    qwm_client_close(c);
    return 0;
}
