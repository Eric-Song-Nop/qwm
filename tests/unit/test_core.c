/*
 * tests/unit/test_core.c — Comprehensive unit tests for qwm verified core
 *
 * Covers normal, boundary, and fault paths for every function in:
 *   - src/core/qwm_proto.c
 *   - src/core/qwm_geom.c
 *   - src/core/qwm_redact.c
 *   - src/core/qwm_state.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "core/qwm_core.h"

static uint32_t g_tests_run    = 0u;
static uint32_t g_tests_failed = 0u;
static uint32_t g_checks_run   = 0u;

#define CHECK(expr) do {                                                     \
    g_checks_run++;                                                          \
    if (!(expr)) {                                                           \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);      \
        g_tests_failed++;                                                    \
        return;                                                              \
    }                                                                        \
} while (0)

#define RUN_TEST(fn) do {                                                    \
    uint32_t before_fail = g_tests_failed;                                   \
    g_tests_run++;                                                           \
    fn();                                                                    \
    if (g_tests_failed == before_fail) {                                     \
        printf("  [PASS] %s\n", #fn);                                        \
    } else {                                                                 \
        printf("  [FAIL] %s\n", #fn);                                        \
    }                                                                        \
} while (0)

/* =========================================================================
 * 1. qwm_proto.c tests
 * ========================================================================= */

static void test_proto_opcode_allowed_matrix(void) {
    const uint16_t common_ops[] = {
        QWM_OP_PING, QWM_OP_GET_STATS, QWM_OP_LIST_WINDOWS,
        QWM_OP_CAPTURE_WINDOW, QWM_OP_CAPTURE_TILE, QWM_OP_INPUT_INJECT,
        QWM_OP_ACT_AND_WAIT_SETTLE, QWM_OP_GET_ANCHORS, QWM_OP_CLICK_ANCHOR
    };
    for (size_t i = 0; i < sizeof(common_ops) / sizeof(common_ops[0]); i++) {
        CHECK(qwm_proto_opcode_allowed(common_ops[i], QWM_CHAN_AGENT) == 1);
        CHECK(qwm_proto_opcode_allowed(common_ops[i], QWM_CHAN_HUMAN) == 1);
        CHECK(qwm_proto_opcode_allowed(common_ops[i], QWM_CHAN_POLICY) == 1);
        CHECK(qwm_proto_opcode_allowed(common_ops[i], QWM_CHAN_NONE) == 0);
        CHECK(qwm_proto_opcode_allowed(common_ops[i], (qwm_channel_role_t)99) == 0);
    }

    const uint16_t takeover_ops[] = {
        QWM_OP_TAKEOVER_START, QWM_OP_TAKEOVER_STOP, QWM_OP_TAKEOVER_STATUS
    };
    for (size_t i = 0; i < sizeof(takeover_ops) / sizeof(takeover_ops[0]); i++) {
        CHECK(qwm_proto_opcode_allowed(takeover_ops[i], QWM_CHAN_AGENT) == 0);
        CHECK(qwm_proto_opcode_allowed(takeover_ops[i], QWM_CHAN_HUMAN) == 1);
        CHECK(qwm_proto_opcode_allowed(takeover_ops[i], QWM_CHAN_POLICY) == 1);
        CHECK(qwm_proto_opcode_allowed(takeover_ops[i], QWM_CHAN_NONE) == 0);
    }

    const uint16_t policy_ops[] = {
        QWM_OP_POLICY_SET_MASK, QWM_OP_POLICY_CLEAR_MASK,
        QWM_OP_POLICY_ADD_SECRET, QWM_OP_POLICY_SET_MODE,
        QWM_OP_SNAPSHOT_SAVE, QWM_OP_SNAPSHOT_RESTORE,
        QWM_OP_SNAPSHOT_BRANCH, QWM_OP_SNAPSHOT_STATUS
    };
    for (size_t i = 0; i < sizeof(policy_ops) / sizeof(policy_ops[0]); i++) {
        CHECK(qwm_proto_opcode_allowed(policy_ops[i], QWM_CHAN_AGENT) == 0);
        CHECK(qwm_proto_opcode_allowed(policy_ops[i], QWM_CHAN_HUMAN) == 0);
        CHECK(qwm_proto_opcode_allowed(policy_ops[i], QWM_CHAN_POLICY) == 1);
        CHECK(qwm_proto_opcode_allowed(policy_ops[i], QWM_CHAN_NONE) == 0);
    }

    /* Unknown opcodes denied across all roles */
    CHECK(qwm_proto_opcode_allowed(0x0000u, QWM_CHAN_POLICY) == 0);
    CHECK(qwm_proto_opcode_allowed(0x00FFu, QWM_CHAN_POLICY) == 0);
    CHECK(qwm_proto_opcode_allowed(0xFFFFu, QWM_CHAN_HUMAN) == 0);
}

static void test_proto_encode_decode_roundtrip_and_faults(void) {
    qwm_msg_hdr_t in_hdr = {
        .magic       = QWM_PROTO_MAGIC,
        .version     = QWM_PROTO_VERSION,
        .opcode      = QWM_OP_CAPTURE_WINDOW,
        .flags       = 0x12345678u,
        .req_id      = 0xDEADBEEFu,
        .payload_len = QWM_MAX_PAYLOAD_BYTES,
        .fd_count    = QWM_MAX_FDS
    };
    uint8_t wire[QWM_HDR_SIZE];
    memset(wire, 0xAA, sizeof(wire));

    CHECK(qwm_proto_encode_hdr(&in_hdr, wire) == QWM_OK);

    /* Explicit little-endian byte checks */
    CHECK(wire[0] == 0x31u && wire[1] == 0x4Du && wire[2] == 0x57u && wire[3] == 0x51u);
    CHECK(wire[4] == 0x01u && wire[5] == 0x00u);
    CHECK(wire[6] == (uint8_t)QWM_OP_CAPTURE_WINDOW && wire[7] == 0x00u);
    CHECK(wire[12] == 0xEFu && wire[13] == 0xBEu && wire[14] == 0xADu && wire[15] == 0xDEu);

    qwm_msg_hdr_t out_hdr;
    CHECK(qwm_proto_decode_hdr(wire, QWM_HDR_SIZE, QWM_CHAN_AGENT, &out_hdr) == QWM_OK);
    CHECK(out_hdr.magic == in_hdr.magic);
    CHECK(out_hdr.version == in_hdr.version);
    CHECK(out_hdr.opcode == in_hdr.opcode);
    CHECK(out_hdr.flags == in_hdr.flags);
    CHECK(out_hdr.req_id == in_hdr.req_id);
    CHECK(out_hdr.payload_len == in_hdr.payload_len);
    CHECK(out_hdr.fd_count == in_hdr.fd_count);

    /* Truncated buffer rejected */
    CHECK(qwm_proto_decode_hdr(wire, 0u, QWM_CHAN_AGENT, &out_hdr) == QWM_ERR_PROTO);
    CHECK(out_hdr.magic == 0u);
    CHECK(qwm_proto_decode_hdr(wire, QWM_HDR_SIZE - 1u, QWM_CHAN_AGENT, &out_hdr) == QWM_ERR_PROTO);

    /* Encode fault paths */
    qwm_msg_hdr_t bad = in_hdr;
    bad.magic = 0x11111111u;
    CHECK(qwm_proto_encode_hdr(&bad, wire) == QWM_ERR_PROTO);

    bad = in_hdr;
    bad.version = 2u;
    CHECK(qwm_proto_encode_hdr(&bad, wire) == QWM_ERR_PROTO);

    bad = in_hdr;
    bad.payload_len = QWM_MAX_PAYLOAD_BYTES + 1u;
    CHECK(qwm_proto_encode_hdr(&bad, wire) == QWM_ERR_PROTO);

    bad = in_hdr;
    bad.fd_count = QWM_MAX_FDS + 1u;
    CHECK(qwm_proto_encode_hdr(&bad, wire) == QWM_ERR_PROTO);

    /* Decode fault paths: bad magic, bad version, oversized payload/fd_count */
    CHECK(qwm_proto_encode_hdr(&in_hdr, wire) == QWM_OK);
    wire[0] ^= 0xFFu;
    CHECK(qwm_proto_decode_hdr(wire, QWM_HDR_SIZE, QWM_CHAN_AGENT, &out_hdr) == QWM_ERR_PROTO);

    CHECK(qwm_proto_encode_hdr(&in_hdr, wire) == QWM_OK);
    wire[4] = 9u;
    CHECK(qwm_proto_decode_hdr(wire, QWM_HDR_SIZE, QWM_CHAN_AGENT, &out_hdr) == QWM_ERR_PROTO);

    CHECK(qwm_proto_encode_hdr(&in_hdr, wire) == QWM_OK);
    wire[16] = 0x01u; wire[17] = 0x00u; wire[18] = 0x01u; wire[19] = 0x00u; /* 65537 */
    CHECK(qwm_proto_decode_hdr(wire, QWM_HDR_SIZE, QWM_CHAN_AGENT, &out_hdr) == QWM_ERR_PROTO);

    CHECK(qwm_proto_encode_hdr(&in_hdr, wire) == QWM_OK);
    wire[20] = (uint8_t)(QWM_MAX_FDS + 1u);
    CHECK(qwm_proto_decode_hdr(wire, QWM_HDR_SIZE, QWM_CHAN_AGENT, &out_hdr) == QWM_ERR_PROTO);

    /* Role authorization during decode: AGENT rejected on policy/takeover/snapshot */
    qwm_msg_hdr_t pol_hdr = in_hdr;
    pol_hdr.opcode = QWM_OP_POLICY_SET_MASK;
    CHECK(qwm_proto_encode_hdr(&pol_hdr, wire) == QWM_OK);
    CHECK(qwm_proto_decode_hdr(wire, QWM_HDR_SIZE, QWM_CHAN_AGENT, &out_hdr) == QWM_ERR_EPERM);
    CHECK(out_hdr.magic == 0u);
    CHECK(qwm_proto_decode_hdr(wire, QWM_HDR_SIZE, QWM_CHAN_HUMAN, &out_hdr) == QWM_ERR_EPERM);
    CHECK(qwm_proto_decode_hdr(wire, QWM_HDR_SIZE, QWM_CHAN_POLICY, &out_hdr) == QWM_OK);
    CHECK(qwm_proto_decode_hdr(wire, QWM_HDR_SIZE, QWM_CHAN_NONE, &out_hdr) == QWM_OK);

    /* Replies carry QWM_OP_REPLY_BIT and bypass request role filter */
    qwm_msg_hdr_t rep_hdr = in_hdr;
    rep_hdr.opcode = (uint16_t)(QWM_OP_POLICY_SET_MASK | QWM_OP_REPLY_BIT);
    CHECK(qwm_proto_encode_hdr(&rep_hdr, wire) == QWM_OK);
    CHECK(qwm_proto_decode_hdr(wire, QWM_HDR_SIZE, QWM_CHAN_AGENT, &out_hdr) == QWM_OK);
    CHECK(out_hdr.opcode == rep_hdr.opcode);
}

static void test_proto_validate_frame_len(void) {
    CHECK(qwm_proto_validate_frame_len(0u, 0u, QWM_HDR_SIZE) == QWM_OK);
    CHECK(qwm_proto_validate_frame_len(128u, 1u, QWM_HDR_SIZE + 128u) == QWM_OK);
    CHECK(qwm_proto_validate_frame_len(QWM_MAX_PAYLOAD_BYTES, QWM_MAX_FDS,
                                       QWM_HDR_SIZE + QWM_MAX_PAYLOAD_BYTES) == QWM_OK);

    /* Faults */
    CHECK(qwm_proto_validate_frame_len(QWM_MAX_PAYLOAD_BYTES + 1u, 0u,
                                       QWM_HDR_SIZE + QWM_MAX_PAYLOAD_BYTES + 1u) == QWM_ERR_PROTO);
    CHECK(qwm_proto_validate_frame_len(0u, QWM_MAX_FDS + 1u, QWM_HDR_SIZE) == QWM_ERR_PROTO);
    CHECK(qwm_proto_validate_frame_len(10u, 0u, QWM_HDR_SIZE + 9u) == QWM_ERR_PROTO);
    CHECK(qwm_proto_validate_frame_len(10u, 0u, QWM_HDR_SIZE + 11u) == QWM_ERR_PROTO);
    CHECK(qwm_proto_validate_frame_len(0u, 0u, 0u) == QWM_ERR_PROTO);
}

/* =========================================================================
 * 2. qwm_geom.c tests
 * ========================================================================= */

static void test_geom_frame_layout_and_pixel_offset(void) {
    uint32_t stride = 99u;
    uint64_t bytes = 99u;

    /* Normal */
    CHECK(qwm_geom_calc_frame_layout(1920u, 1080u, 4u, &stride, &bytes) == QWM_OK);
    CHECK(stride == 1920u * 4u);
    CHECK(bytes == (uint64_t)1920u * 1080u * 4u);

    /* Min & max boundaries */
    CHECK(qwm_geom_calc_frame_layout(1u, 1u, 4u, &stride, &bytes) == QWM_OK);
    CHECK(stride == 4u && bytes == 4u);
    CHECK(qwm_geom_calc_frame_layout(QWM_MAX_DIM, QWM_MAX_DIM, 4u, &stride, &bytes) == QWM_OK);
    CHECK(stride == QWM_MAX_DIM * 4u);
    CHECK(bytes == (uint64_t)QWM_MAX_DIM * (uint64_t)QWM_MAX_DIM * 4ULL);

    /* Faults */
    CHECK(qwm_geom_calc_frame_layout(0u, 10u, 4u, &stride, &bytes) == QWM_ERR_INVAL);
    CHECK(stride == 0u && bytes == 0u);
    CHECK(qwm_geom_calc_frame_layout(10u, 0u, 4u, &stride, &bytes) == QWM_ERR_INVAL);
    CHECK(qwm_geom_calc_frame_layout(10u, 10u, 3u, &stride, &bytes) == QWM_ERR_INVAL);
    CHECK(qwm_geom_calc_frame_layout(QWM_MAX_DIM + 1u, 10u, 4u, &stride, &bytes) == QWM_ERR_OVERFLOW);
    CHECK(stride == 0u && bytes == 0u);
    CHECK(qwm_geom_calc_frame_layout(10u, QWM_MAX_DIM + 1u, 4u, &stride, &bytes) == QWM_ERR_OVERFLOW);
    CHECK(qwm_geom_calc_frame_layout(UINT32_MAX, UINT32_MAX, 4u, &stride, &bytes) == QWM_ERR_OVERFLOW);

    /* Pixel offsets */
    uint64_t off = 123u;
    CHECK(qwm_geom_pixel_offset(0u, 0u, 100u, 50u, 400u, 4u, &off) == QWM_OK);
    CHECK(off == 0u);
    CHECK(qwm_geom_pixel_offset(99u, 49u, 100u, 50u, 400u, 4u, &off) == QWM_OK);
    CHECK(off == 49u * 400u + 99u * 4u);
    CHECK(qwm_geom_pixel_offset(QWM_MAX_DIM - 1u, QWM_MAX_DIM - 1u,
                                QWM_MAX_DIM, QWM_MAX_DIM, QWM_MAX_DIM * 4u, 4u, &off) == QWM_OK);
    CHECK(off + 4u == (uint64_t)QWM_MAX_DIM * (uint64_t)QWM_MAX_DIM * 4ULL);

    /* Pixel offset faults */
    CHECK(qwm_geom_pixel_offset(100u, 0u, 100u, 50u, 400u, 4u, &off) == QWM_ERR_INVAL);
    CHECK(off == 0u);
    CHECK(qwm_geom_pixel_offset(0u, 50u, 100u, 50u, 400u, 4u, &off) == QWM_ERR_INVAL);
    CHECK(qwm_geom_pixel_offset(0u, 0u, 100u, 50u, 404u, 4u, &off) == QWM_ERR_INVAL);
    CHECK(qwm_geom_pixel_offset(0u, 0u, 100u, 50u, 400u, 2u, &off) == QWM_ERR_INVAL);
    CHECK(qwm_geom_pixel_offset(0u, 0u, 0u, 50u, 0u, 4u, &off) == QWM_ERR_INVAL);
    CHECK(qwm_geom_pixel_offset(0u, 0u, QWM_MAX_DIM + 1u, 1u, (QWM_MAX_DIM + 1u) * 4u, 4u, &off) == QWM_ERR_OVERFLOW);
}

static void test_geom_clip_rect_negative_and_oob(void) {
    qwm_u32_rect_t c;

    /* Fully inside */
    qwm_rect_t r1 = { 10, 20, 30u, 40u };
    CHECK(qwm_geom_clip_rect(r1, 100u, 100u, &c) == QWM_OK);
    CHECK(c.x == 10u && c.y == 20u && c.w == 30u && c.h == 40u);

    /* Negative origin partially overlapping top-left */
    qwm_rect_t r2 = { -15, -25, 40u, 50u };
    CHECK(qwm_geom_clip_rect(r2, 100u, 100u, &c) == QWM_OK);
    CHECK(c.x == 0u && c.y == 0u && c.w == 25u && c.h == 25u);

    /* Extending beyond right/bottom */
    qwm_rect_t r3 = { 80, 90, 50u, 50u };
    CHECK(qwm_geom_clip_rect(r3, 100u, 100u, &c) == QWM_OK);
    CHECK(c.x == 80u && c.y == 90u && c.w == 20u && c.h == 10u);

    /* Oversized spanning entire bounds */
    qwm_rect_t r4 = { -100, -100, 500u, 500u };
    CHECK(qwm_geom_clip_rect(r4, 100u, 80u, &c) == QWM_OK);
    CHECK(c.x == 0u && c.y == 0u && c.w == 100u && c.h == 80u);

    /* Completely OOB negative (touching 0 edge) */
    qwm_rect_t r5 = { -50, 10, 50u, 20u };
    CHECK(qwm_geom_clip_rect(r5, 100u, 100u, &c) == QWM_OK);
    CHECK(c.w == 0u && c.h == 0u);

    /* Completely OOB positive */
    qwm_rect_t r6 = { 100, 10, 50u, 20u };
    CHECK(qwm_geom_clip_rect(r6, 100u, 100u, &c) == QWM_OK);
    CHECK(c.w == 0u && c.h == 0u);

    /* Extreme INT32_MIN + UINT32_MAX: must not overflow signed int */
    qwm_rect_t r7 = { INT32_MIN, INT32_MIN, UINT32_MAX, UINT32_MAX };
    CHECK(qwm_geom_clip_rect(r7, 64u, 32u, &c) == QWM_OK);
    CHECK(c.x == 0u && c.y == 0u && c.w == 64u && c.h == 32u);

    /* Zero bounds / zero rect */
    qwm_rect_t r8 = { 0, 0, 0u, 10u };
    CHECK(qwm_geom_clip_rect(r8, 100u, 100u, &c) == QWM_OK);
    CHECK(c.w == 0u && c.h == 0u);
    CHECK(qwm_geom_clip_rect(r1, 0u, 100u, &c) == QWM_OK);
    CHECK(c.w == 0u && c.h == 0u);
}

static void test_geom_tile_layout_and_overflow(void) {
    uint32_t aw = 0u, ah = 0u;
    uint64_t bytes = 0u;

    /* 5 windows, 2 cols -> 2x3 grid */
    CHECK(qwm_geom_tile_layout(5u, 2u, 320u, 240u, &aw, &ah, &bytes) == QWM_OK);
    CHECK(aw == 640u && ah == 720u && bytes == (uint64_t)640u * 720u * 4ULL);

    /* cols > count clamps effective columns to count */
    CHECK(qwm_geom_tile_layout(2u, 8u, 320u, 240u, &aw, &ah, &bytes) == QWM_OK);
    CHECK(aw == 640u && ah == 240u && bytes == (uint64_t)640u * 240u * 4ULL);

    /* Max tile count (16 tiles in 4x4 grid) */
    CHECK(qwm_geom_tile_layout(QWM_MAX_TILE_WINS, 4u, 4096u, 4096u, &aw, &ah, &bytes) == QWM_OK);
    CHECK(aw == QWM_MAX_DIM && ah == QWM_MAX_DIM);

    /* Horizontal & vertical atlas overflow (> QWM_MAX_DIM) */
    CHECK(qwm_geom_tile_layout(4u, 2u, 9000u, 1000u, &aw, &ah, &bytes) == QWM_ERR_OVERFLOW);
    CHECK(aw == 0u && ah == 0u && bytes == 0u);
    CHECK(qwm_geom_tile_layout(4u, 1u, 1000u, 5000u, &aw, &ah, &bytes) == QWM_ERR_OVERFLOW);
    CHECK(aw == 0u && ah == 0u && bytes == 0u);

    /* Invalid inputs */
    CHECK(qwm_geom_tile_layout(0u, 2u, 100u, 100u, &aw, &ah, &bytes) == QWM_ERR_INVAL);
    CHECK(qwm_geom_tile_layout(QWM_MAX_TILE_WINS + 1u, 2u, 100u, 100u, &aw, &ah, &bytes) == QWM_ERR_INVAL);
    CHECK(qwm_geom_tile_layout(2u, 0u, 100u, 100u, &aw, &ah, &bytes) == QWM_ERR_INVAL);
    CHECK(qwm_geom_tile_layout(2u, QWM_MAX_TILE_WINS + 1u, 100u, 100u, &aw, &ah, &bytes) == QWM_ERR_INVAL);
    CHECK(qwm_geom_tile_layout(2u, 2u, 0u, 100u, &aw, &ah, &bytes) == QWM_ERR_INVAL);
    CHECK(qwm_geom_tile_layout(2u, 2u, 100u, QWM_MAX_DIM + 1u, &aw, &ah, &bytes) == QWM_ERR_INVAL);

    /* Tile slot positions */
    uint32_t sx = 0u, sy = 0u;
    CHECK(qwm_geom_tile_slot_pos(0u, 2u, 320u, 240u, &sx, &sy) == QWM_OK);
    CHECK(sx == 0u && sy == 0u);
    CHECK(qwm_geom_tile_slot_pos(3u, 2u, 320u, 240u, &sx, &sy) == QWM_OK);
    CHECK(sx == 320u && sy == 240u);
    CHECK(qwm_geom_tile_slot_pos(4u, 2u, 320u, 240u, &sx, &sy) == QWM_OK);
    CHECK(sx == 0u && sy == 480u);

    /* Slot pos overflow & invalid */
    CHECK(qwm_geom_tile_slot_pos(1u, 2u, 9000u, 100u, &sx, &sy) == QWM_ERR_OVERFLOW);
    CHECK(qwm_geom_tile_slot_pos(2u, 1u, 100u, 6000u, &sx, &sy) == QWM_ERR_OVERFLOW);
    CHECK(qwm_geom_tile_slot_pos(QWM_MAX_TILE_WINS, 2u, 100u, 100u, &sx, &sy) == QWM_ERR_INVAL);
    CHECK(qwm_geom_tile_slot_pos(0u, 0u, 100u, 100u, &sx, &sy) == QWM_ERR_INVAL);
    CHECK(qwm_geom_tile_slot_pos(0u, 2u, 0u, 100u, &sx, &sy) == QWM_ERR_INVAL);
}

static void test_geom_hit_test_zorder_popups(void) {
    /* Null / empty */
    CHECK(qwm_geom_hit_test(NULL, 0u, 10, 10) == 0u);

    qwm_win_geom_t wins[6] = {
        /* Main app window at z=10 */
        { .window_id = 100u, .x = 0,   .y = 0,   .w = 800u, .h = 600u, .mapped = 1u, .z_index = 10u },
        /* Modal popup overlapping center at z=50 (stored BEFORE higher-z dropdown) */
        { .window_id = 200u, .x = 200, .y = 150, .w = 300u, .h = 200u, .mapped = 1u, .z_index = 50u },
        /* Background window stored AFTER popup, lower z=5 */
        { .window_id = 101u, .x = 100, .y = 100, .w = 500u, .h = 400u, .mapped = 1u, .z_index = 5u  },
        /* Unmapped overlay with highest z=99 (MUST be ignored) */
        { .window_id = 300u, .x = 0,   .y = 0,   .w = 800u, .h = 600u, .mapped = 0u, .z_index = 99u },
        /* Dropdown tooltip overlapping popup corner at z=80 */
        { .window_id = 201u, .x = 250, .y = 180, .w = 100u, .h = 50u,  .mapped = 1u, .z_index = 80u },
        /* Negative-coordinate offscreen/left-monitor popup */
        { .window_id = 400u, .x = -50, .y = -30, .w = 80u,  .h = 60u,  .mapped = 1u, .z_index = 60u }
    };

    /* Dropdown wins over popup and main window */
    CHECK(qwm_geom_hit_test(wins, 6u, 260, 190) == 201u);
    /* Popup wins outside dropdown */
    CHECK(qwm_geom_hit_test(wins, 6u, 210, 160) == 200u);
    /* Main window wins outside popup (background z=5 loses) */
    CHECK(qwm_geom_hit_test(wins, 6u, 120, 120) == 100u);
    /* Right/bottom edges are exclusive: (800, 10) misses window 100 */
    CHECK(qwm_geom_hit_test(wins, 6u, 800, 10) == 0u);
    CHECK(qwm_geom_hit_test(wins, 6u, 799, 599) == 100u);
    /* Negative coordinate popup wins at (-10, -10) and at overlap (10, 10) because z=60 > z=10 */
    CHECK(qwm_geom_hit_test(wins, 6u, -10, -10) == 400u);
    CHECK(qwm_geom_hit_test(wins, 6u, 10, 10) == 400u);
    /* Completely outside all windows */
    CHECK(qwm_geom_hit_test(wins, 6u, -100, -100) == 0u);
}

/* =========================================================================
 * 3. qwm_redact.c tests
 * ========================================================================= */

static void test_redact_masks_stale_policy_and_overflow(void) {
    qwm_redact_registry_t reg;
    qwm_redact_init(&reg);
    CHECK(reg.policy_epoch == 1u);
    CHECK(reg.mask_overflow == 0u);

    /* Invalid mask rejections */
    qwm_rect_t zero_r = { 0, 0, 0u, 10u };
    qwm_rect_t ok_r   = { 1, 1, 2u, 2u };
    CHECK(qwm_redact_set_mask(&reg, 1u, 0u, ok_r, 1u, 0u, QWM_FAIL_REJECT) == QWM_ERR_INVAL);
    CHECK(qwm_redact_set_mask(&reg, 1u, 10u, zero_r, 1u, 0u, QWM_FAIL_REJECT) == QWM_ERR_INVAL);
    CHECK(qwm_redact_set_mask(&reg, 1u, 10u, ok_r, 1u, 0u, (qwm_redact_fail_policy_t)9) == QWM_ERR_INVAL);

    /* Set valid mask on window 10 with geom_epoch=5, expires_at=1000 */
    CHECK(qwm_redact_set_mask(&reg, 1u, 10u, ok_r, 5u, 1000u, QWM_FAIL_REJECT) == QWM_OK);
    CHECK(reg.policy_epoch == 2u);

    /* Update same (window_id, mask_id) in-place */
    qwm_rect_t neg_r = { -1, 1, 3u, 2u }; /* clips to x=0..1, y=1..2 on 4x4 frame */
    CHECK(qwm_redact_set_mask(&reg, 1u, 10u, neg_r, 5u, 1000u, QWM_FAIL_REJECT) == QWM_OK);
    CHECK(reg.policy_epoch == 3u);

    uint32_t active = 0u;
    /* Exact expiry boundary (now_ns == expires_at_ns) is still valid */
    CHECK(qwm_redact_evaluate(&reg, 10u, 5u, 1000u, &active) == QWM_REDACT_DECISION_ALLOW);
    CHECK(active == 1u);

    /* Apply partial redaction on 4x4 frame */
    uint32_t px[16];
    for (uint32_t i = 0u; i < 16u; i++) {
        px[i] = 0x11223344u;
    }
    uint32_t applied = 0u, full = 0u;
    CHECK(qwm_redact_apply_frame(&reg, 10u, 5u, 1000u, px, 4u, 4u, &applied, &full) == QWM_OK);
    CHECK(applied == 1u && full == 0u);
    /* Clipped rect is x=[0,2), y=[1,3) -> rows 1 and 2, cols 0 and 1 */
    for (uint32_t y = 0u; y < 4u; y++) {
        for (uint32_t x = 0u; x < 4u; x++) {
            uint32_t expect = (x < 2u && y >= 1u && y < 3u)
                            ? QWM_REDACT_FILL_PIXEL : 0x11223344u;
            CHECK(px[y * 4u + x] == expect);
        }
    }

    /* Stale policy (expired: now_ns = 1001 > 1000) with FAIL_REJECT:
     * MUST return QWM_ERR_PRIVACY_STALE AND black out entire frame! */
    for (uint32_t i = 0u; i < 16u; i++) {
        px[i] = 0xAABBCCDDu;
    }
    CHECK(qwm_redact_evaluate(&reg, 10u, 5u, 1001u, &active) == QWM_REDACT_DECISION_REJECT);
    CHECK(qwm_redact_apply_frame(&reg, 10u, 5u, 1001u, px, 4u, 4u, &applied, &full)
          == QWM_ERR_PRIVACY_STALE);
    CHECK(full == 1u);
    for (uint32_t i = 0u; i < 16u; i++) {
        CHECK(px[i] == QWM_REDACT_FILL_PIXEL);
    }

    /* Stale geom_epoch with FAIL_FULL_MASK -> FULL_MASK and all pixels blacked out */
    CHECK(qwm_redact_set_mask(&reg, 2u, 20u, ok_r, 7u, 0u, QWM_FAIL_FULL_MASK) == QWM_OK);
    for (uint32_t i = 0u; i < 16u; i++) {
        px[i] = 0x55667788u;
    }
    CHECK(qwm_redact_evaluate(&reg, 20u, 8u, 500u, &active) == QWM_REDACT_DECISION_FULL_MASK);
    CHECK(qwm_redact_apply_frame(&reg, 20u, 8u, 500u, px, 4u, 4u, &applied, &full) == QWM_OK);
    CHECK(full == 1u && applied == 1u);
    for (uint32_t i = 0u; i < 16u; i++) {
        CHECK(px[i] == QWM_REDACT_FILL_PIXEL);
    }

    /* REJECT takes precedence over FULL_MASK when both are stale on same window */
    CHECK(qwm_redact_set_mask(&reg, 3u, 20u, ok_r, 7u, 0u, QWM_FAIL_REJECT) == QWM_OK);
    CHECK(qwm_redact_evaluate(&reg, 20u, 8u, 500u, &active) == QWM_REDACT_DECISION_REJECT);
    CHECK(active == 2u);

    /* Clear single window leaves other window intact */
    CHECK(qwm_redact_clear_window(&reg, 20u) == QWM_OK);
    CHECK(qwm_redact_evaluate(&reg, 20u, 8u, 500u, &active) == QWM_REDACT_DECISION_ALLOW);
    CHECK(active == 0u);
    CHECK(qwm_redact_evaluate(&reg, 10u, 5u, 500u, &active) == QWM_REDACT_DECISION_ALLOW);
    CHECK(active == 1u);

    /* Mask table overflow -> fail-closed FULL_MASK for ALL windows */
    CHECK(qwm_redact_clear_window(&reg, 0u) == QWM_OK);
    for (uint32_t i = 0u; i < QWM_MAX_MASKS; i++) {
        CHECK(qwm_redact_set_mask(&reg, i + 1u, 100u, ok_r, 1u, 0u, QWM_FAIL_REJECT) == QWM_OK);
    }
    CHECK(reg.mask_overflow == 0u);
    CHECK(qwm_redact_set_mask(&reg, QWM_MAX_MASKS + 1u, 100u, ok_r, 1u, 0u, QWM_FAIL_REJECT)
          == QWM_ERR_NOMEM);
    CHECK(reg.mask_overflow == 1u);

    /* Even an unrelated window 999 gets FULL_MASK while overflowed */
    for (uint32_t i = 0u; i < 16u; i++) {
        px[i] = 0xCAFEBABEu;
    }
    CHECK(qwm_redact_evaluate(&reg, 999u, 1u, 1u, &active) == QWM_REDACT_DECISION_FULL_MASK);
    CHECK(qwm_redact_apply_frame(&reg, 999u, 1u, 1u, px, 4u, 4u, &applied, &full) == QWM_OK);
    CHECK(full == 1u);
    for (uint32_t i = 0u; i < 16u; i++) {
        CHECK(px[i] == QWM_REDACT_FILL_PIXEL);
    }

    /* Clearing single window does NOT clear global overflow; window_id==0 does */
    CHECK(qwm_redact_clear_window(&reg, 100u) == QWM_OK);
    CHECK(reg.mask_overflow == 1u);
    CHECK(qwm_redact_clear_window(&reg, 0u) == QWM_OK);
    CHECK(reg.mask_overflow == 0u);
    CHECK(qwm_redact_evaluate(&reg, 999u, 1u, 1u, &active) == QWM_REDACT_DECISION_ALLOW);
}

static void test_redact_fill_zero_and_secret_scrub(void) {
    /* Direct fill_rect_u32 (including empty clip no-op) */
    uint32_t buf_px[9];
    for (uint32_t i = 0u; i < 9u; i++) {
        buf_px[i] = 0x12345678u;
    }
    qwm_u32_rect_t empty_clip = { 1u, 1u, 0u, 2u };
    CHECK(qwm_redact_fill_rect_u32(buf_px, 3u, 3u, empty_clip, QWM_REDACT_FILL_PIXEL) == QWM_OK);
    for (uint32_t i = 0u; i < 9u; i++) {
        CHECK(buf_px[i] == 0x12345678u);
    }
    qwm_u32_rect_t center_clip = { 1u, 1u, 1u, 1u };
    CHECK(qwm_redact_fill_rect_u32(buf_px, 3u, 3u, center_clip, 0xFF112233u) == QWM_OK);
    CHECK(buf_px[4] == 0xFF112233u);
    CHECK(buf_px[0] == 0x12345678u && buf_px[8] == 0x12345678u);

    /* Buffer zeroing on reuse (simulating human->agent buffer scrub) */
    uint8_t reuse_buf[128];
    memset(reuse_buf, 0xA5, sizeof(reuse_buf));
    qwm_redact_zero_buffer(reuse_buf, sizeof(reuse_buf));
    for (size_t i = 0; i < sizeof(reuse_buf); i++) {
        CHECK(reuse_buf[i] == 0u);
    }
    /* Zero-length call is safe */
    qwm_redact_zero_buffer(reuse_buf, 0u);

    /* Synthetic secret scrubbing */
    qwm_redact_registry_t reg;
    qwm_redact_init(&reg);

    /* Invalid secret additions */
    CHECK(qwm_redact_add_secret(&reg, NULL, 5u) == QWM_ERR_INVAL);
    CHECK(qwm_redact_add_secret(&reg, "abc", 0u) == QWM_ERR_INVAL);
    char too_long[QWM_MAX_SECRET_LEN + 1];
    memset(too_long, 'X', QWM_MAX_SECRET_LEN);
    too_long[QWM_MAX_SECRET_LEN] = '\0';
    CHECK(qwm_redact_add_secret(&reg, too_long, QWM_MAX_SECRET_LEN) == QWM_ERR_INVAL);

    /* Register synthetic secrets */
    const char *s1 = "SYNTH_TOKEN_98765";
    const char *s2 = "PIN=4321";
    CHECK(qwm_redact_add_secret(&reg, s1, (uint32_t)strlen(s1)) == QWM_OK);
    CHECK(qwm_redact_add_secret(&reg, s2, (uint32_t)strlen(s2)) == QWM_OK);

    char msg[128];
    snprintf(msg, sizeof(msg), "Auth:%s ok; %s again:%s", s1, s2, s1);
    uint32_t hits = qwm_redact_scrub_text(&reg, msg, (uint32_t)sizeof(msg));
    CHECK(hits == 3u);
    CHECK(strstr(msg, s1) == NULL);
    CHECK(strstr(msg, s2) == NULL);
    CHECK(strcmp(msg, "Auth:***************** ok; ******** again:*****************") == 0);

    /* Unterminated buffer safely bounded & NUL-terminated */
    char unterminated[16];
    memcpy(unterminated, "xxPIN=4321yyyyyy", 16u);
    uint32_t uhits = qwm_redact_scrub_text(&reg, unterminated, 16u);
    CHECK(uhits == 1u);
    CHECK(unterminated[15] == '\0');
    CHECK(strstr(unterminated, "PIN=4321") == NULL);

    /* Edge cases: NULL / zero cap / short text */
    CHECK(qwm_redact_scrub_text(&reg, NULL, 10u) == 0u);
    CHECK(qwm_redact_scrub_text(&reg, msg, 0u) == 0u);
    char tiny[4] = "hi";
    CHECK(qwm_redact_scrub_text(&reg, tiny, 4u) == 0u);

    /* Exhaust secret table (QWM_MAX_SECRETS = 16; already added 2) */
    for (uint32_t i = 2u; i < QWM_MAX_SECRETS; i++) {
        CHECK(qwm_redact_add_secret(&reg, "SEC", 3u) == QWM_OK);
    }
    CHECK(qwm_redact_add_secret(&reg, "OVER", 4u) == QWM_ERR_NOMEM);
}

/* =========================================================================
 * 4. qwm_state.c tests
 * ========================================================================= */

static void test_state_handles_aba_uaf_isolation(void) {
    qwm_handle_table_t tbl;
    qwm_handles_init(&tbl);
    CHECK(tbl.next_generation == 1u);

    /* Invalid alloc args */
    uint32_t idx = 0u;
    uint64_t gen = 0u;
    CHECK(qwm_handle_alloc(&tbl, QWM_BUF_NONE, 10u, 4096u, &idx, &gen) == QWM_ERR_INVAL);
    CHECK(qwm_handle_alloc(&tbl, QWM_BUF_AGENT_REDACTED, 10u, 0u, &idx, &gen) == QWM_ERR_INVAL);

    /* Allocate HUMAN_RAW handle */
    uint32_t h_idx = 0u;
    uint64_t h_gen = 0u;
    CHECK(qwm_handle_alloc(&tbl, QWM_BUF_HUMAN_RAW, 10u, 4096u, &h_idx, &h_gen) == QWM_OK);
    CHECK(h_idx == 0u && h_gen == 1u);

    /* Strict channel isolation: AGENT MUST NOT map HUMAN_RAW */
    CHECK(qwm_handle_map(&tbl, h_idx, h_gen, QWM_CHAN_AGENT) == QWM_ERR_EPERM);
    CHECK(qwm_handle_map(&tbl, h_idx, h_gen, QWM_CHAN_NONE) == QWM_ERR_EPERM);
    CHECK(tbl.slots[h_idx].state == QWM_HANDLE_ALLOCATED);
    CHECK(tbl.slots[h_idx].refcount == 0u);

    /* HUMAN and POLICY may map HUMAN_RAW */
    CHECK(qwm_handle_map(&tbl, h_idx, h_gen, QWM_CHAN_HUMAN) == QWM_OK);
    CHECK(qwm_handle_map(&tbl, h_idx, h_gen, QWM_CHAN_POLICY) == QWM_OK);
    CHECK(tbl.slots[h_idx].state == QWM_HANDLE_MAPPED);
    CHECK(tbl.slots[h_idx].refcount == 2u);

    /* UAF prevention: cannot free while mapped */
    CHECK(qwm_handle_free(&tbl, h_idx, h_gen) == QWM_ERR_BUSY);

    /* Unmap down to RETIRED; cannot map a RETIRED handle */
    CHECK(qwm_handle_unmap(&tbl, h_idx, h_gen) == QWM_OK);
    CHECK(tbl.slots[h_idx].state == QWM_HANDLE_MAPPED && tbl.slots[h_idx].refcount == 1u);
    CHECK(qwm_handle_unmap(&tbl, h_idx, h_gen) == QWM_OK);
    CHECK(tbl.slots[h_idx].state == QWM_HANDLE_RETIRED && tbl.slots[h_idx].refcount == 0u);
    CHECK(qwm_handle_map(&tbl, h_idx, h_gen, QWM_CHAN_HUMAN) == QWM_ERR_BUSY);
    CHECK(qwm_handle_unmap(&tbl, h_idx, h_gen) == QWM_ERR_INVAL);

    /* Free transitions RETIRED -> UNUSED; double free rejected */
    CHECK(qwm_handle_free(&tbl, h_idx, h_gen) == QWM_OK);
    CHECK(tbl.slots[h_idx].state == QWM_HANDLE_UNUSED && tbl.slots[h_idx].generation == 0u);
    CHECK(qwm_handle_free(&tbl, h_idx, h_gen) == QWM_ERR_INVAL);

    /* ABA protection: reallocate same slot 0 -> gets new generation 2 */
    uint32_t a_idx = 0u;
    uint64_t a_gen = 0u;
    CHECK(qwm_handle_alloc(&tbl, QWM_BUF_AGENT_REDACTED, 20u, 8192u, &a_idx, &a_gen) == QWM_OK);
    CHECK(a_idx == h_idx);
    CHECK(a_gen == 2u && a_gen != h_gen);

    /* Old generation h_gen MUST be rejected on map/unmap/free */
    CHECK(qwm_handle_map(&tbl, a_idx, h_gen, QWM_CHAN_AGENT) == QWM_ERR_INVAL);
    CHECK(qwm_handle_map(&tbl, a_idx, h_gen, QWM_CHAN_HUMAN) == QWM_ERR_INVAL);
    CHECK(qwm_handle_unmap(&tbl, a_idx, h_gen) == QWM_ERR_INVAL);
    CHECK(qwm_handle_free(&tbl, a_idx, h_gen) == QWM_ERR_INVAL);

    /* Current generation works for AGENT on AGENT_REDACTED */
    CHECK(qwm_handle_map(&tbl, a_idx, a_gen, QWM_CHAN_AGENT) == QWM_OK);
    CHECK(qwm_handle_unmap(&tbl, a_idx, a_gen) == QWM_OK);
    CHECK(qwm_handle_free(&tbl, a_idx, a_gen) == QWM_OK);

    /* Direct alloc -> free (without mapping) */
    CHECK(qwm_handle_alloc(&tbl, QWM_BUF_AGENT_REDACTED, 30u, 1024u, &a_idx, &a_gen) == QWM_OK);
    CHECK(qwm_handle_free(&tbl, a_idx, a_gen) == QWM_OK);

    /* Refcount saturation at 1024 */
    CHECK(qwm_handle_alloc(&tbl, QWM_BUF_AGENT_REDACTED, 40u, 1024u, &a_idx, &a_gen) == QWM_OK);
    for (uint32_t r = 0u; r < 1024u; r++) {
        CHECK(qwm_handle_map(&tbl, a_idx, a_gen, QWM_CHAN_AGENT) == QWM_OK);
    }
    CHECK(qwm_handle_map(&tbl, a_idx, a_gen, QWM_CHAN_AGENT) == QWM_ERR_BUSY);
    for (uint32_t r = 0u; r < 1024u; r++) {
        CHECK(qwm_handle_unmap(&tbl, a_idx, a_gen) == QWM_OK);
    }
    CHECK(qwm_handle_free(&tbl, a_idx, a_gen) == QWM_OK);

    /* OOB / gen==0 */
    CHECK(qwm_handle_map(&tbl, QWM_MAX_HANDLES, 1u, QWM_CHAN_AGENT) == QWM_ERR_INVAL);
    CHECK(qwm_handle_map(&tbl, 0u, 0u, QWM_CHAN_AGENT) == QWM_ERR_INVAL);
    CHECK(qwm_handle_unmap(&tbl, QWM_MAX_HANDLES, 1u) == QWM_ERR_INVAL);
    CHECK(qwm_handle_free(&tbl, QWM_MAX_HANDLES, 1u) == QWM_ERR_INVAL);

    /* Exhaust all QWM_MAX_HANDLES slots */
    uint32_t idxs[QWM_MAX_HANDLES];
    uint64_t gens[QWM_MAX_HANDLES];
    for (uint32_t i = 0u; i < QWM_MAX_HANDLES; i++) {
        CHECK(qwm_handle_alloc(&tbl, QWM_BUF_AGENT_REDACTED, i + 1u, 64u, &idxs[i], &gens[i]) == QWM_OK);
    }
    CHECK(qwm_handle_alloc(&tbl, QWM_BUF_AGENT_REDACTED, 999u, 64u, &idx, &gen) == QWM_ERR_NOMEM);
    CHECK(qwm_handle_free(&tbl, idxs[0], gens[0]) == QWM_OK);

    /* Generation exhaustion guard */
    tbl.next_generation = UINT64_MAX;
    CHECK(qwm_handle_alloc(&tbl, QWM_BUF_AGENT_REDACTED, 999u, 64u, &idx, &gen) == QWM_ERR_NOMEM);
}

static void test_state_idle_fsm(void) {
    qwm_idle_fsm_t fsm;
    qwm_idle_init(&fsm);

    CHECK(qwm_idle_is_quiescent(&fsm) == 1);
    CHECK(qwm_idle_should_arm_timer(&fsm) == 0);
    CHECK(qwm_idle_should_capture_on_damage(&fsm) == 0);

    /* Deadline alone with zero observers/settles/takeover does not arm timer */
    fsm.next_deadline_ns = 12345u;
    CHECK(qwm_idle_is_quiescent(&fsm) == 0);
    CHECK(qwm_idle_should_arm_timer(&fsm) == 0);
    CHECK(qwm_idle_should_capture_on_damage(&fsm) == 0);

    /* Active settle with deadline arms timer and captures damage */
    fsm.pending_settles = 1u;
    CHECK(qwm_idle_should_arm_timer(&fsm) == 1);
    CHECK(qwm_idle_should_capture_on_damage(&fsm) == 1);

    /* Active observer without deadline captures damage without arming timer */
    fsm.pending_settles = 0u;
    fsm.next_deadline_ns = 0u;
    fsm.active_observers = 1u;
    CHECK(qwm_idle_should_arm_timer(&fsm) == 0);
    CHECK(qwm_idle_should_capture_on_damage(&fsm) == 1);
    CHECK(qwm_idle_is_quiescent(&fsm) == 0);

    /* Human takeover arms timer even with next_deadline_ns == 0 */
    fsm.active_observers = 0u;
    fsm.takeover_active = 1u;
    CHECK(qwm_idle_should_arm_timer(&fsm) == 1);
    CHECK(qwm_idle_should_capture_on_damage(&fsm) == 1);
}

static void test_state_input_router(void) {
    qwm_input_router_t r;
    qwm_input_router_init(&r, 1u);
    CHECK(r.mpx_supported == 1u);
    CHECK(r.mpx_dispatches == 0u && r.single_focus_fallbacks == 0u);

    /* Invalid bind args */
    CHECK(qwm_input_bind_slot(&r, QWM_MAX_INPUT_SLOTS, 10u, 100u, QWM_FOCUS_MPX) == QWM_ERR_INVAL);
    CHECK(qwm_input_bind_slot(&r, 0u, 10u, 0u, QWM_FOCUS_MPX) == QWM_ERR_INVAL);
    CHECK(qwm_input_bind_slot(&r, 0u, 10u, 100u, QWM_FOCUS_UNKNOWN) == QWM_ERR_INVAL);

    /* Bind slot 0 (dev 10 -> win 100, MPX) and slot 1 (dev 11 -> win 200, MPX) */
    CHECK(qwm_input_bind_slot(&r, 0u, 10u, 100u, QWM_FOCUS_MPX) == QWM_OK);
    CHECK(qwm_input_bind_slot(&r, 1u, 11u, 200u, QWM_FOCUS_MPX) == QWM_OK);

    /* Duplicate non-zero device_id on another slot rejected */
    CHECK(qwm_input_bind_slot(&r, 2u, 10u, 300u, QWM_FOCUS_MPX) == QWM_ERR_BUSY);
    /* Rebinding same slot with same device_id is allowed */
    CHECK(qwm_input_bind_slot(&r, 0u, 10u, 100u, QWM_FOCUS_MPX) == QWM_OK);

    /* Bind slot 2 with device_id=0 -> degrades to FALLBACK_SINGLE even when MPX supported */
    CHECK(qwm_input_bind_slot(&r, 2u, 0u, 300u, QWM_FOCUS_MPX) == QWM_OK);
    CHECK(r.slots[2].focus_mode == QWM_FOCUS_FALLBACK_SINGLE);

    /* Routing: valid MPX dispatch */
    uint32_t dev = 0u;
    qwm_focus_mode_t mode = QWM_FOCUS_UNKNOWN;
    CHECK(qwm_input_route(&r, 0u, 100u, &dev, &mode) == QWM_OK);
    CHECK(dev == 10u && mode == QWM_FOCUS_MPX);
    CHECK(r.mpx_dispatches == 1u && r.single_focus_fallbacks == 0u);

    /* Cross-window injection ALWAYS returns QWM_ERR_EPERM and does not bump counters */
    CHECK(qwm_input_route(&r, 0u, 200u, &dev, &mode) == QWM_ERR_EPERM);
    CHECK(r.mpx_dispatches == 1u && r.single_focus_fallbacks == 0u);

    /* Fallback dispatch increments single_focus_fallbacks distinctly */
    CHECK(qwm_input_route(&r, 2u, 300u, &dev, &mode) == QWM_OK);
    CHECK(dev == 0u && mode == QWM_FOCUS_FALLBACK_SINGLE);
    CHECK(r.mpx_dispatches == 1u && r.single_focus_fallbacks == 1u);

    /* Unbound slot / invalid slot / wid==0 */
    CHECK(qwm_input_route(&r, 5u, 100u, &dev, &mode) == QWM_ERR_INVAL);
    CHECK(qwm_input_route(&r, QWM_MAX_INPUT_SLOTS, 100u, &dev, &mode) == QWM_ERR_INVAL);
    CHECK(qwm_input_route(&r, 0u, 0u, &dev, &mode) == QWM_ERR_INVAL);

    /* Release window 100 unbinds slot 0 and frees device_id 10 for reuse */
    qwm_input_release_window(&r, 100u);
    CHECK(qwm_input_route(&r, 0u, 100u, &dev, &mode) == QWM_ERR_INVAL);
    CHECK(qwm_input_bind_slot(&r, 3u, 10u, 400u, QWM_FOCUS_MPX) == QWM_OK);
    CHECK(qwm_input_route(&r, 1u, 200u, &dev, &mode) == QWM_OK);

    /* MPX unsupported router forces all slots to FALLBACK_SINGLE */
    qwm_input_router_t r_nompx;
    qwm_input_router_init(&r_nompx, 0u);
    CHECK(qwm_input_bind_slot(&r_nompx, 0u, 7u, 100u, QWM_FOCUS_MPX) == QWM_OK);
    CHECK(r_nompx.slots[0].focus_mode == QWM_FOCUS_FALLBACK_SINGLE);
    CHECK(qwm_input_route(&r_nompx, 0u, 100u, &dev, &mode) == QWM_OK);
    CHECK(mode == QWM_FOCUS_FALLBACK_SINGLE);
    CHECK(r_nompx.mpx_dispatches == 0u && r_nompx.single_focus_fallbacks == 1u);
}

static void test_state_settle_scenarios(void) {
    const uint64_t MS = 1000000ULL;
    const uint64_t T0 = 1000ULL * MS;
    qwm_settle_fsm_t s;

    /* Invalid arm parameters */
    CHECK(qwm_settle_arm(&s, 0u, T0, 50u, 200u) == QWM_ERR_INVAL);
    CHECK(qwm_settle_arm(&s, 1u, T0, 0u, 0u) == QWM_ERR_INVAL);
    CHECK(qwm_settle_arm(&s, 1u, T0, 50u, 600001u) == QWM_ERR_INVAL);
    CHECK(qwm_settle_arm(&s, 1u, T0, 300u, 200u) == QWM_ERR_INVAL);
    CHECK(qwm_settle_arm(&s, 1u, UINT64_MAX - 10u, 50u, 200u) == QWM_ERR_INVAL);

    /* Scenario 1: NO_CHANGE (zero damage before timeout) */
    CHECK(qwm_settle_arm(&s, 42u, T0, 100u, 500u) == QWM_OK);
    CHECK(qwm_settle_next_deadline_ns(&s) == T0 + 500ULL * MS);
    /* Unrelated window damage and window_gone are ignored */
    CHECK(qwm_settle_on_damage(&s, 99u, T0 + 50ULL * MS) == QWM_OK);
    CHECK(qwm_settle_on_window_gone(&s, 99u, T0 + 60ULL * MS) == QWM_OK);
    CHECK(s.phase == QWM_SP_ARMED && s.damage_count == 0u);
    CHECK(qwm_settle_on_tick(&s, T0 + 499ULL * MS) == QWM_OK);
    CHECK(s.phase == QWM_SP_ARMED);
    CHECK(qwm_settle_on_tick(&s, T0 + 500ULL * MS) == QWM_OK);
    CHECK(s.phase == QWM_SP_DONE);
    CHECK(s.outcome == QWM_SETTLE_NO_CHANGE);
    CHECK(s.damage_count == 0u);
    CHECK(qwm_settle_next_deadline_ns(&s) == 0u);

    /* Scenario 2: Delayed multi-frame redraw -> OBSERVED_QUIET */
    CHECK(qwm_settle_arm(&s, 42u, T0, 100u, 500u) == QWM_OK);
    CHECK(qwm_settle_on_damage(&s, 42u, T0 + 50ULL * MS) == QWM_OK);
    CHECK(s.phase == QWM_SP_QUIET_WAIT && s.damage_count == 1u);
    CHECK(qwm_settle_next_deadline_ns(&s) == T0 + 150ULL * MS);
    /* Second delayed redraw pushes quiet deadline to T0 + 220ms */
    CHECK(qwm_settle_on_damage(&s, 42u, T0 + 120ULL * MS) == QWM_OK);
    CHECK(s.damage_count == 2u);
    CHECK(qwm_settle_next_deadline_ns(&s) == T0 + 220ULL * MS);
    CHECK(qwm_settle_on_tick(&s, T0 + 219ULL * MS) == QWM_OK);
    CHECK(s.phase == QWM_SP_QUIET_WAIT);
    CHECK(qwm_settle_on_tick(&s, T0 + 220ULL * MS) == QWM_OK);
    CHECK(s.phase == QWM_SP_DONE);
    CHECK(s.outcome == QWM_SETTLE_OBSERVED_QUIET);
    CHECK(s.damage_count == 2u);
    CHECK(s.done_ns - s.last_change_ns == 100ULL * MS);
    CHECK(qwm_settle_next_deadline_ns(&s) == 0u);

    /* Scenario 3: Continuous animation -> TIMEOUT (damage every 50ms < 100ms quiet window) */
    CHECK(qwm_settle_arm(&s, 42u, T0, 100u, 500u) == QWM_OK);
    for (uint64_t t = 50u; t <= 450u; t += 50u) {
        CHECK(qwm_settle_on_damage(&s, 42u, T0 + t * MS) == QWM_OK);
        CHECK(qwm_settle_on_tick(&s, T0 + t * MS) == QWM_OK);
        CHECK(s.phase == QWM_SP_QUIET_WAIT);
    }
    /* At t=450ms, quiet_done=550ms > abs_timeout=500ms, so next deadline is abs_timeout */
    CHECK(qwm_settle_next_deadline_ns(&s) == T0 + 500ULL * MS);
    CHECK(qwm_settle_on_tick(&s, T0 + 500ULL * MS) == QWM_OK);
    CHECK(s.phase == QWM_SP_DONE);
    CHECK(s.outcome == QWM_SETTLE_TIMEOUT);
    CHECK(s.damage_count == 9u);
    CHECK(qwm_settle_next_deadline_ns(&s) == 0u);

    /* Scenario 4: Exact tie (quiet_done == abs_timeout) prefers OBSERVED_QUIET */
    CHECK(qwm_settle_arm(&s, 42u, T0, 100u, 500u) == QWM_OK);
    CHECK(qwm_settle_on_damage(&s, 42u, T0 + 400ULL * MS) == QWM_OK);
    CHECK(qwm_settle_on_tick(&s, T0 + 500ULL * MS) == QWM_OK);
    CHECK(s.phase == QWM_SP_DONE && s.outcome == QWM_SETTLE_OBSERVED_QUIET);

    /* Scenario 5: quiet_window_ms == 0 settles immediately on first damage */
    CHECK(qwm_settle_arm(&s, 42u, T0, 0u, 500u) == QWM_OK);
    CHECK(qwm_settle_on_damage(&s, 42u, T0 + 10ULL * MS) == QWM_OK);
    CHECK(s.phase == QWM_SP_DONE && s.outcome == QWM_SETTLE_OBSERVED_QUIET);
    CHECK(s.damage_count == 1u && qwm_settle_next_deadline_ns(&s) == 0u);

    /* Scenario 6: WINDOW_GONE terminates immediately (both ARMED and QUIET_WAIT) */
    CHECK(qwm_settle_arm(&s, 42u, T0, 100u, 500u) == QWM_OK);
    CHECK(qwm_settle_on_window_gone(&s, 42u, T0 + 25ULL * MS) == QWM_OK);
    CHECK(s.phase == QWM_SP_DONE && s.outcome == QWM_SETTLE_WINDOW_GONE);
    CHECK(s.done_ns == T0 + 25ULL * MS && qwm_settle_next_deadline_ns(&s) == 0u);

    /* Subsequent events after DONE are strict no-ops */
    CHECK(qwm_settle_on_damage(&s, 42u, T0 + 30ULL * MS) == QWM_OK);
    CHECK(qwm_settle_on_tick(&s, T0 + 999ULL * MS) == QWM_OK);
    CHECK(s.outcome == QWM_SETTLE_WINDOW_GONE && s.done_ns == T0 + 25ULL * MS);
}

int main(void) {
    printf("=== qwm core unit tests ===\n");
    RUN_TEST(test_proto_opcode_allowed_matrix);
    RUN_TEST(test_proto_encode_decode_roundtrip_and_faults);
    RUN_TEST(test_proto_validate_frame_len);
    RUN_TEST(test_geom_frame_layout_and_pixel_offset);
    RUN_TEST(test_geom_clip_rect_negative_and_oob);
    RUN_TEST(test_geom_tile_layout_and_overflow);
    RUN_TEST(test_geom_hit_test_zorder_popups);
    RUN_TEST(test_redact_masks_stale_policy_and_overflow);
    RUN_TEST(test_redact_fill_zero_and_secret_scrub);
    RUN_TEST(test_state_handles_aba_uaf_isolation);
    RUN_TEST(test_state_idle_fsm);
    RUN_TEST(test_state_input_router);
    RUN_TEST(test_state_settle_scenarios);

    printf("\nSummary: %u/%u test suites passed (%u assertions checked, %u failures)\n",
           g_tests_run - g_tests_failed, g_tests_run, g_checks_run, g_tests_failed);
    return (g_tests_failed == 0u) ? 0 : 1;
}
