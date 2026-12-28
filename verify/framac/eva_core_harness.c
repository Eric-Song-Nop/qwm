/*
 * verify/framac/eva_core_harness.c — Whole-core Frama-C Eva RTE harness
 * Drives all production src/core/*.c functions over non-deterministic intervals.
 */
#include <stdint.h>
#include <stddef.h>
#include "__fc_builtin.h"
#include "core/qwm_core.h"

static uint32_t test_pixels[16 * 16];

int main(void) {
    /* 1. Protocol encode/decode */
    qwm_msg_hdr_t hdr = {
        .magic = QWM_PROTO_MAGIC,
        .version = QWM_PROTO_VERSION,
        .opcode = (uint16_t)Frama_C_unsigned_int_interval(0u, 0x40u),
        .flags = 0u,
        .req_id = Frama_C_unsigned_int_interval(0u, 1000u),
        .payload_len = Frama_C_unsigned_int_interval(0u, 70000u),
        .fd_count = Frama_C_unsigned_int_interval(0u, 4u)
    };
    uint8_t wire[QWM_HDR_SIZE] = {0};
    int enc_rc = qwm_proto_encode_hdr(&hdr, wire);
    qwm_msg_hdr_t dec;
    if (enc_rc == QWM_OK) {
        (void)qwm_proto_decode_hdr(wire, QWM_HDR_SIZE, QWM_CHAN_AGENT, &dec);
        (void)qwm_proto_validate_frame_len(dec.payload_len, dec.fd_count,
                                           (size_t)QWM_HDR_SIZE + (size_t)dec.payload_len);
    }

    /* 2. Geometry layout, pixel offset, clipping, tiling, hit-test */
    uint32_t stride = 0u;
    uint64_t bytes = 0u;
    uint32_t w = Frama_C_unsigned_int_interval(0u, 20000u);
    uint32_t h = Frama_C_unsigned_int_interval(0u, 20000u);
    if (qwm_geom_calc_frame_layout(w, h, QWM_BPP, &stride, &bytes) == QWM_OK) {
        uint64_t off = 0u;
        uint32_t x = Frama_C_unsigned_int_interval(0u, 20000u);
        uint32_t y = Frama_C_unsigned_int_interval(0u, 20000u);
        (void)qwm_geom_pixel_offset(x, y, w, h, stride, QWM_BPP, &off);
    }

    qwm_rect_t r_wide = {
        .x = Frama_C_interval(-100, 100),
        .y = Frama_C_interval(-100, 100),
        .w = Frama_C_unsigned_int_interval(0u, 128u),
        .h = Frama_C_unsigned_int_interval(0u, 128u)
    };
    qwm_u32_rect_t clipped;
    (void)qwm_geom_clip_rect(r_wide, 16u, 16u, &clipped);

    qwm_rect_t r_neg = { .x = -4, .y = -4, .w = 8u, .h = 8u };
    qwm_rect_t r = {
        .x = Frama_C_interval(0, 4),
        .y = Frama_C_interval(0, 4),
        .w = Frama_C_unsigned_int_interval(4u, 8u),
        .h = Frama_C_unsigned_int_interval(4u, 8u)
    };

    uint32_t aw = 0u, ah = 0u;
    uint64_t ab = 0u;
    (void)qwm_geom_tile_layout(
        Frama_C_unsigned_int_interval(0u, 20u),
        Frama_C_unsigned_int_interval(0u, 8u),
        Frama_C_unsigned_int_interval(0u, 4096u),
        Frama_C_unsigned_int_interval(0u, 4096u),
        &aw, &ah, &ab);
    uint32_t tx = 0u, ty = 0u;
    (void)qwm_geom_tile_slot_pos(
        Frama_C_unsigned_int_interval(0u, 20u),
        Frama_C_unsigned_int_interval(1u, 8u), 320u, 240u, &tx, &ty);

    qwm_win_geom_t wins[2] = {
        { 1u, 0, 0, 100u, 100u, 1u, 1u },
        { 2u, 20, 20, 50u, 50u, 1u, 2u }
    };
    (void)qwm_geom_hit_test(wins, 2u, Frama_C_interval(-10, 120), Frama_C_interval(-10, 120));

    /* 3. Redaction & text scrubbing */
    qwm_redact_registry_t reg;
    qwm_redact_init(&reg);
    (void)qwm_redact_set_mask(&reg, 1u, 10u, r, 1u, 1000000ULL, QWM_FAIL_FULL_MASK);
    (void)qwm_redact_set_mask(&reg, 2u, 10u, r_neg, 1u, 1000000ULL, QWM_FAIL_FULL_MASK);
    const char sec[] = "SECRET";
    (void)qwm_redact_add_secret(&reg, sec, 6u);
    uint32_t applied = 0u, full_m = 0u;
    (void)qwm_redact_apply_frame(&reg, 10u,
        Frama_C_unsigned_int_interval(1u, 2u),
        Frama_C_unsigned_int_interval(0u, 2000000u),
        test_pixels, 16u, 16u, &applied, &full_m);
    char txt[32] = "token=SECRET-123";
    (void)qwm_redact_scrub_text(&reg, txt, 32u);
    qwm_redact_zero_buffer((uint8_t *)txt, 32u);

    /* 4. State machines */
    qwm_handle_table_t htbl;
    qwm_handles_init(&htbl);
    uint32_t hidx = 0u;
    uint64_t hgen = 0u;
    if (qwm_handle_alloc(&htbl, QWM_BUF_AGENT_REDACTED, 10u, 4096u, &hidx, &hgen) == QWM_OK) {
        if (qwm_handle_map(&htbl, hidx, hgen, QWM_CHAN_AGENT) == QWM_OK) {
            (void)qwm_handle_unmap(&htbl, hidx, hgen);
        }
        (void)qwm_handle_free(&htbl, hidx, hgen);
    }

    qwm_idle_fsm_t idle;
    qwm_idle_init(&idle);
    (void)qwm_idle_should_arm_timer(&idle);
    (void)qwm_idle_should_capture_on_damage(&idle);
    (void)qwm_idle_is_quiescent(&idle);

    qwm_input_router_t router;
    qwm_input_router_init(&router, 1u);
    (void)qwm_input_bind_slot(&router, 0u, 10u, 100u, QWM_FOCUS_MPX);
    uint32_t dev_out = 0u;
    qwm_focus_mode_t mode_out = QWM_FOCUS_UNKNOWN;
    (void)qwm_input_route(&router, 0u, 100u, &dev_out, &mode_out);
    qwm_input_release_window(&router, 100u);

    qwm_settle_fsm_t sfsm;
    if (qwm_settle_arm(&sfsm, 100u, 1000000ULL, 50u, 500u) == QWM_OK) {
        (void)qwm_settle_on_damage(&sfsm, 100u, 2000000ULL);
        (void)qwm_settle_next_deadline_ns(&sfsm);
        (void)qwm_settle_on_tick(&sfsm, 60000000ULL);
    }
    return 0;
}
