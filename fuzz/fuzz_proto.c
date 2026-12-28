/*
 * fuzz/fuzz_proto.c — libFuzzer target for qwm IPC header framing, validation,
 * round-trip encoding/decoding, and role-based opcode authorization.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "qwm/qwm_types.h"
#include "qwm/qwm_proto.h"
#include "core/qwm_core.h"

#define FUZZ_CHECK(cond)      \
    do {                      \
        if (!(cond)) {        \
            abort();          \
        }                     \
    } while (0)

static int is_policy_opcode(uint16_t op) {
    return (op == QWM_OP_POLICY_SET_MASK ||
            op == QWM_OP_POLICY_CLEAR_MASK ||
            op == QWM_OP_POLICY_ADD_SECRET ||
            op == QWM_OP_POLICY_SET_MODE);
}

static int is_takeover_opcode(uint16_t op) {
    return (op == QWM_OP_TAKEOVER_START ||
            op == QWM_OP_TAKEOVER_STOP ||
            op == QWM_OP_TAKEOVER_STATUS);
}

static int is_snapshot_opcode(uint16_t op) {
    return (op == QWM_OP_SNAPSHOT_SAVE ||
            op == QWM_OP_SNAPSHOT_RESTORE ||
            op == QWM_OP_SNAPSHOT_BRANCH ||
            op == QWM_OP_SNAPSHOT_STATUS);
}

static int is_common_opcode(uint16_t op) {
    return (op == QWM_OP_PING ||
            op == QWM_OP_GET_STATS ||
            op == QWM_OP_LIST_WINDOWS ||
            op == QWM_OP_CAPTURE_WINDOW ||
            op == QWM_OP_CAPTURE_TILE ||
            op == QWM_OP_INPUT_INJECT ||
            op == QWM_OP_ACT_AND_WAIT_SETTLE ||
            op == QWM_OP_GET_ANCHORS ||
            op == QWM_OP_CLICK_ANCHOR);
}

static uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)(((uint32_t)p[0]) | ((uint32_t)p[1] << 8));
}

static uint32_t read_le32(const uint8_t *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void check_opcode_policy_invariants(uint16_t op) {
    int a_agent  = qwm_proto_opcode_allowed(op, QWM_CHAN_AGENT);
    int a_human  = qwm_proto_opcode_allowed(op, QWM_CHAN_HUMAN);
    int a_policy = qwm_proto_opcode_allowed(op, QWM_CHAN_POLICY);
    int a_none   = qwm_proto_opcode_allowed(op, QWM_CHAN_NONE);
    int a_bad    = qwm_proto_opcode_allowed(op, (qwm_channel_role_t)99);

    FUZZ_CHECK(a_agent == 0 || a_agent == 1);
    FUZZ_CHECK(a_human == 0 || a_human == 1);
    FUZZ_CHECK(a_policy == 0 || a_policy == 1);
    FUZZ_CHECK(a_none == 0);
    FUZZ_CHECK(a_bad == 0);

    /* Security invariant: Agent NEVER passes policy, takeover, or snapshot opcodes */
    if (is_policy_opcode(op) || is_takeover_opcode(op) || is_snapshot_opcode(op)) {
        FUZZ_CHECK(a_agent == 0);
    }
    /* Human NEVER passes policy or snapshot opcodes */
    if (is_policy_opcode(op) || is_snapshot_opcode(op)) {
        FUZZ_CHECK(a_human == 0);
    }
    /* Strict role monotonicity: Agent subset Human subset Policy */
    if (a_agent) {
        FUZZ_CHECK(a_human == 1 && a_policy == 1);
        FUZZ_CHECK(is_common_opcode(op));
    }
    if (a_human) {
        FUZZ_CHECK(a_policy == 1);
        FUZZ_CHECK(is_common_opcode(op) || is_takeover_opcode(op));
    }
    if (a_policy) {
        FUZZ_CHECK(is_common_opcode(op) || is_takeover_opcode(op) ||
                   is_policy_opcode(op) || is_snapshot_opcode(op));
    }
}

static void check_validate_frame_len(uint32_t plen, uint32_t fdcnt, size_t total) {
    int rc = qwm_proto_validate_frame_len(plen, fdcnt, total);
    FUZZ_CHECK(rc == QWM_OK || rc == QWM_ERR_PROTO);

    int expected_ok = (plen <= QWM_MAX_PAYLOAD_BYTES &&
                       fdcnt <= QWM_MAX_FDS &&
                       total == (size_t)QWM_HDR_SIZE + (size_t)plen);
    FUZZ_CHECK((rc == QWM_OK) == expected_ok);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static const qwm_channel_role_t roles[] = {
        QWM_CHAN_NONE,
        QWM_CHAN_AGENT,
        QWM_CHAN_HUMAN,
        QWM_CHAN_POLICY
    };

    /* 1. Raw wire decode across all channel roles + invalid role */
    for (size_t i = 0; i < sizeof(roles) / sizeof(roles[0]); i++) {
        qwm_msg_hdr_t hdr;
        memset(&hdr, 0xA5, sizeof(hdr));
        int rc = qwm_proto_decode_hdr(data, size, roles[i], &hdr);
        FUZZ_CHECK(rc == QWM_OK || rc == QWM_ERR_PROTO || rc == QWM_ERR_EPERM);

        if (rc == QWM_OK) {
            FUZZ_CHECK(size >= QWM_HDR_SIZE);
            FUZZ_CHECK(hdr.magic == QWM_PROTO_MAGIC);
            FUZZ_CHECK(hdr.version == QWM_PROTO_VERSION);
            FUZZ_CHECK(hdr.payload_len <= QWM_MAX_PAYLOAD_BYTES);
            FUZZ_CHECK(hdr.fd_count <= QWM_MAX_FDS);

            if ((hdr.opcode & QWM_OP_REPLY_BIT) == 0u) {
                if (roles[i] == QWM_CHAN_AGENT) {
                    FUZZ_CHECK(!is_policy_opcode(hdr.opcode));
                    FUZZ_CHECK(!is_takeover_opcode(hdr.opcode));
                    FUZZ_CHECK(!is_snapshot_opcode(hdr.opcode));
                    FUZZ_CHECK(qwm_proto_opcode_allowed(hdr.opcode, QWM_CHAN_AGENT) == 1);
                } else if (roles[i] == QWM_CHAN_HUMAN) {
                    FUZZ_CHECK(!is_policy_opcode(hdr.opcode));
                    FUZZ_CHECK(!is_snapshot_opcode(hdr.opcode));
                    FUZZ_CHECK(qwm_proto_opcode_allowed(hdr.opcode, QWM_CHAN_HUMAN) == 1);
                } else if (roles[i] == QWM_CHAN_POLICY) {
                    FUZZ_CHECK(qwm_proto_opcode_allowed(hdr.opcode, QWM_CHAN_POLICY) == 1);
                }
            }

            /* Round-trip invariant: re-encode must match original 24 header bytes */
            uint8_t reenc[QWM_HDR_SIZE];
            FUZZ_CHECK(qwm_proto_encode_hdr(&hdr, reenc) == QWM_OK);
            FUZZ_CHECK(memcmp(reenc, data, QWM_HDR_SIZE) == 0);

            /* Re-decode must yield identical header */
            qwm_msg_hdr_t hdr2;
            FUZZ_CHECK(qwm_proto_decode_hdr(reenc, QWM_HDR_SIZE, roles[i], &hdr2) == QWM_OK);
            FUZZ_CHECK(memcmp(&hdr, &hdr2, sizeof(hdr)) == 0);

            /* Validate frame length against actual fuzzer input length */
            check_validate_frame_len(hdr.payload_len, hdr.fd_count, size);
        } else {
            FUZZ_CHECK(hdr.magic == 0u && hdr.version == 0u && hdr.opcode == 0u &&
                       hdr.flags == 0u && hdr.req_id == 0u &&
                       hdr.payload_len == 0u && hdr.fd_count == 0u);
        }
    }

    /* Also test decode with an out-of-enum role value */
    {
        qwm_msg_hdr_t hdr;
        qwm_channel_role_t bad_role = (qwm_channel_role_t)((size > 0) ? (4u + (data[0] & 0x0Fu)) : 7u);
        int rc = qwm_proto_decode_hdr(data, size, bad_role, &hdr);
        FUZZ_CHECK(rc == QWM_OK || rc == QWM_ERR_PROTO || rc == QWM_ERR_EPERM);
        if (rc == QWM_OK) {
            /* Only replies can succeed with an invalid role because requests check opcode_allowed */
            FUZZ_CHECK((hdr.opcode & QWM_OP_REPLY_BIT) != 0u);
        }
    }

    /* 2. Structured encode -> decode round-trip & opcode matrix */
    uint8_t padded[32];
    memset(padded, 0, sizeof(padded));
    size_t copy_len = (size < sizeof(padded)) ? size : sizeof(padded);
    if (copy_len > 0) {
        memcpy(padded, data, copy_len);
    }

    /* 2a. Raw (potentially invalid) struct -> encode */
    {
        qwm_msg_hdr_t raw_hdr;
        raw_hdr.magic       = read_le32(&padded[0]);
        raw_hdr.version     = read_le16(&padded[4]);
        raw_hdr.opcode      = read_le16(&padded[6]);
        raw_hdr.flags       = read_le32(&padded[8]);
        raw_hdr.req_id      = read_le32(&padded[12]);
        raw_hdr.payload_len = read_le32(&padded[16]);
        raw_hdr.fd_count    = read_le32(&padded[20]);

        uint8_t wire[QWM_HDR_SIZE];
        int erc = qwm_proto_encode_hdr(&raw_hdr, wire);
        int exp_ok = (raw_hdr.magic == QWM_PROTO_MAGIC &&
                      raw_hdr.version == QWM_PROTO_VERSION &&
                      raw_hdr.payload_len <= QWM_MAX_PAYLOAD_BYTES &&
                      raw_hdr.fd_count <= QWM_MAX_FDS);
        FUZZ_CHECK((erc == QWM_OK) == exp_ok);
        FUZZ_CHECK(erc == QWM_OK || erc == QWM_ERR_PROTO);

        check_opcode_policy_invariants(raw_hdr.opcode);
        check_opcode_policy_invariants((uint16_t)(raw_hdr.opcode & 0x00FFu));
    }

    /* 2b. Guaranteed-valid struct -> encode -> decode across all roles */
    {
        uint16_t raw_op = read_le16(&padded[6]);
        /* Exercise both full 16-bit opcodes and low-byte opcodes (0x00..0x3F) with/without reply bit */
        uint16_t test_ops[3] = {
            raw_op,
            (uint16_t)(raw_op & 0x003Fu),
            (uint16_t)((raw_op & 0x003Fu) | QWM_OP_REPLY_BIT)
        };

        uint32_t plen  = read_le32(&padded[16]) % (QWM_MAX_PAYLOAD_BYTES + 1u);
        uint32_t fdcnt = read_le32(&padded[20]) % (QWM_MAX_FDS + 1u);

        for (size_t k = 0; k < 3; k++) {
            qwm_msg_hdr_t h;
            h.magic       = QWM_PROTO_MAGIC;
            h.version     = QWM_PROTO_VERSION;
            h.opcode      = test_ops[k];
            h.flags       = read_le32(&padded[8]);
            h.req_id      = read_le32(&padded[12]);
            h.payload_len = plen;
            h.fd_count    = fdcnt;

            check_opcode_policy_invariants(h.opcode);

            uint8_t wire[QWM_HDR_SIZE];
            FUZZ_CHECK(qwm_proto_encode_hdr(&h, wire) == QWM_OK);

            for (size_t r = 0; r < sizeof(roles) / sizeof(roles[0]); r++) {
                qwm_msg_hdr_t dec;
                int drc = qwm_proto_decode_hdr(wire, QWM_HDR_SIZE, roles[r], &dec);
                int is_reply = ((h.opcode & QWM_OP_REPLY_BIT) != 0u);
                int allowed  = (roles[r] == QWM_CHAN_NONE) || is_reply ||
                               (qwm_proto_opcode_allowed(h.opcode, roles[r]) == 1);

                if (allowed) {
                    FUZZ_CHECK(drc == QWM_OK);
                    FUZZ_CHECK(dec.magic == h.magic);
                    FUZZ_CHECK(dec.version == h.version);
                    FUZZ_CHECK(dec.opcode == h.opcode);
                    FUZZ_CHECK(dec.flags == h.flags);
                    FUZZ_CHECK(dec.req_id == h.req_id);
                    FUZZ_CHECK(dec.payload_len == h.payload_len);
                    FUZZ_CHECK(dec.fd_count == h.fd_count);
                } else {
                    FUZZ_CHECK(drc == QWM_ERR_EPERM);
                }

                /* Explicitly assert Agent NEVER decodes privileged request opcodes */
                if (roles[r] == QWM_CHAN_AGENT && !is_reply &&
                    (is_policy_opcode(h.opcode) ||
                     is_takeover_opcode(h.opcode) ||
                     is_snapshot_opcode(h.opcode))) {
                    FUZZ_CHECK(drc == QWM_ERR_EPERM);
                }
            }
        }
    }

    /* 3. Frame length validation across raw & boundary values */
    {
        uint32_t plen  = read_le32(&padded[16]);
        uint32_t fdcnt = read_le32(&padded[20]);
        size_t total   = (size_t)read_le32(&padded[24]);

        check_validate_frame_len(plen, fdcnt, total);
        check_validate_frame_len(plen, fdcnt, (size_t)QWM_HDR_SIZE + (size_t)plen);
        if (plen > 0u) {
            check_validate_frame_len(plen, fdcnt, (size_t)QWM_HDR_SIZE + (size_t)plen - 1u);
        }
        check_validate_frame_len(plen, fdcnt, (size_t)QWM_HDR_SIZE + (size_t)plen + 1u);
        check_validate_frame_len(plen, fdcnt, SIZE_MAX);
        check_validate_frame_len(QWM_MAX_PAYLOAD_BYTES, QWM_MAX_FDS,
                                 (size_t)QWM_HDR_SIZE + (size_t)QWM_MAX_PAYLOAD_BYTES);
        check_validate_frame_len(QWM_MAX_PAYLOAD_BYTES + 1u, 0u,
                                 (size_t)QWM_HDR_SIZE + (size_t)QWM_MAX_PAYLOAD_BYTES + 1u);
        check_validate_frame_len(0u, QWM_MAX_FDS + 1u, (size_t)QWM_HDR_SIZE);
    }

    return 0;
}
