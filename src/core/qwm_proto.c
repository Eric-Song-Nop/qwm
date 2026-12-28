/*
 * src/core/qwm_proto.c — Pure C17 verified IPC header framing & validation
 */
#include "core/qwm_core.h"

/*@
  assigns \nothing;
  ensures \result == 0 || \result == 1;
  ensures (role == QWM_CHAN_AGENT &&
           (opcode == QWM_OP_POLICY_SET_MASK || opcode == QWM_OP_POLICY_CLEAR_MASK ||
            opcode == QWM_OP_POLICY_ADD_SECRET || opcode == QWM_OP_POLICY_SET_MODE ||
            opcode == QWM_OP_TAKEOVER_START || opcode == QWM_OP_TAKEOVER_STOP ||
            opcode == QWM_OP_SNAPSHOT_SAVE || opcode == QWM_OP_SNAPSHOT_RESTORE ||
            opcode == QWM_OP_SNAPSHOT_BRANCH)) ==> \result == 0;
*/
int qwm_proto_opcode_allowed(uint16_t opcode, qwm_channel_role_t role) {
    if (role != QWM_CHAN_AGENT && role != QWM_CHAN_HUMAN && role != QWM_CHAN_POLICY) {
        return 0;
    }
    switch (opcode) {
        case QWM_OP_PING:
        case QWM_OP_GET_STATS:
        case QWM_OP_LIST_WINDOWS:
        case QWM_OP_CAPTURE_WINDOW:
        case QWM_OP_CAPTURE_TILE:
        case QWM_OP_INPUT_INJECT:
        case QWM_OP_ACT_AND_WAIT_SETTLE:
        case QWM_OP_GET_ANCHORS:
        case QWM_OP_CLICK_ANCHOR:
            return 1;
        case QWM_OP_TAKEOVER_START:
        case QWM_OP_TAKEOVER_STOP:
        case QWM_OP_TAKEOVER_STATUS:
            return (role == QWM_CHAN_HUMAN || role == QWM_CHAN_POLICY) ? 1 : 0;
        case QWM_OP_POLICY_SET_MASK:
        case QWM_OP_POLICY_CLEAR_MASK:
        case QWM_OP_POLICY_ADD_SECRET:
        case QWM_OP_POLICY_SET_MODE:
        case QWM_OP_SNAPSHOT_SAVE:
        case QWM_OP_SNAPSHOT_RESTORE:
        case QWM_OP_SNAPSHOT_BRANCH:
        case QWM_OP_SNAPSHOT_STATUS:
            return (role == QWM_CHAN_POLICY) ? 1 : 0;
        default:
            return 0;
    }
}

/*@
  requires \valid_read(hdr);
  requires \valid(out + (0 .. QWM_HDR_SIZE - 1));
  requires \separated(hdr, out + (0 .. QWM_HDR_SIZE - 1));
  assigns out[0 .. QWM_HDR_SIZE - 1];
  ensures \result == QWM_OK || \result == QWM_ERR_PROTO;
  ensures (hdr->magic == QWM_PROTO_MAGIC && hdr->version == QWM_PROTO_VERSION &&
           hdr->payload_len <= QWM_MAX_PAYLOAD_BYTES && hdr->fd_count <= QWM_MAX_FDS)
          ==> \result == QWM_OK;
*/
int qwm_proto_encode_hdr(const qwm_msg_hdr_t *hdr, uint8_t out[QWM_HDR_SIZE]) {
    if (hdr->magic != QWM_PROTO_MAGIC ||
        hdr->version != QWM_PROTO_VERSION ||
        hdr->payload_len > QWM_MAX_PAYLOAD_BYTES ||
        hdr->fd_count > QWM_MAX_FDS) {
        return QWM_ERR_PROTO;
    }
    out[0]  = (uint8_t)(hdr->magic & 0xFFu);
    out[1]  = (uint8_t)((hdr->magic >> 8) & 0xFFu);
    out[2]  = (uint8_t)((hdr->magic >> 16) & 0xFFu);
    out[3]  = (uint8_t)((hdr->magic >> 24) & 0xFFu);

    out[4]  = (uint8_t)(hdr->version & 0xFFu);
    out[5]  = (uint8_t)((hdr->version >> 8) & 0xFFu);

    out[6]  = (uint8_t)(hdr->opcode & 0xFFu);
    out[7]  = (uint8_t)((hdr->opcode >> 8) & 0xFFu);

    out[8]  = (uint8_t)(hdr->flags & 0xFFu);
    out[9]  = (uint8_t)((hdr->flags >> 8) & 0xFFu);
    out[10] = (uint8_t)((hdr->flags >> 16) & 0xFFu);
    out[11] = (uint8_t)((hdr->flags >> 24) & 0xFFu);

    out[12] = (uint8_t)(hdr->req_id & 0xFFu);
    out[13] = (uint8_t)((hdr->req_id >> 8) & 0xFFu);
    out[14] = (uint8_t)((hdr->req_id >> 16) & 0xFFu);
    out[15] = (uint8_t)((hdr->req_id >> 24) & 0xFFu);

    out[16] = (uint8_t)(hdr->payload_len & 0xFFu);
    out[17] = (uint8_t)((hdr->payload_len >> 8) & 0xFFu);
    out[18] = (uint8_t)((hdr->payload_len >> 16) & 0xFFu);
    out[19] = (uint8_t)((hdr->payload_len >> 24) & 0xFFu);

    out[20] = (uint8_t)(hdr->fd_count & 0xFFu);
    out[21] = (uint8_t)((hdr->fd_count >> 8) & 0xFFu);
    out[22] = (uint8_t)((hdr->fd_count >> 16) & 0xFFu);
    out[23] = (uint8_t)((hdr->fd_count >> 24) & 0xFFu);
    return QWM_OK;
}

/*@
  requires in_len >= QWM_HDR_SIZE ==> \valid_read(in + (0 .. QWM_HDR_SIZE - 1));
  requires \valid(out);
  requires in_len >= QWM_HDR_SIZE ==> \separated(in + (0 .. QWM_HDR_SIZE - 1), out);
  assigns *out;
  ensures \result == QWM_OK || \result == QWM_ERR_PROTO || \result == QWM_ERR_EPERM;
  ensures \result == QWM_OK ==>
      (out->magic == QWM_PROTO_MAGIC &&
       out->version == QWM_PROTO_VERSION &&
       out->payload_len <= QWM_MAX_PAYLOAD_BYTES &&
       out->fd_count <= QWM_MAX_FDS);
*/
int qwm_proto_decode_hdr(const uint8_t in[QWM_HDR_SIZE],
                         size_t in_len,
                         qwm_channel_role_t role,
                         qwm_msg_hdr_t *out) {
    out->magic       = 0u;
    out->version     = 0u;
    out->opcode      = 0u;
    out->flags       = 0u;
    out->req_id      = 0u;
    out->payload_len = 0u;
    out->fd_count    = 0u;

    if (in_len < QWM_HDR_SIZE) {
        return QWM_ERR_PROTO;
    }

    uint32_t magic = ((uint32_t)in[0]) |
                     ((uint32_t)in[1] << 8) |
                     ((uint32_t)in[2] << 16) |
                     ((uint32_t)in[3] << 24);
    uint16_t version = (uint16_t)(((uint32_t)in[4]) | ((uint32_t)in[5] << 8));
    uint16_t opcode  = (uint16_t)(((uint32_t)in[6]) | ((uint32_t)in[7] << 8));
    uint32_t flags   = ((uint32_t)in[8]) |
                       ((uint32_t)in[9] << 8) |
                       ((uint32_t)in[10] << 16) |
                       ((uint32_t)in[11] << 24);
    uint32_t req_id  = ((uint32_t)in[12]) |
                       ((uint32_t)in[13] << 8) |
                       ((uint32_t)in[14] << 16) |
                       ((uint32_t)in[15] << 24);
    uint32_t plen    = ((uint32_t)in[16]) |
                       ((uint32_t)in[17] << 8) |
                       ((uint32_t)in[18] << 16) |
                       ((uint32_t)in[19] << 24);
    uint32_t fdcnt   = ((uint32_t)in[20]) |
                       ((uint32_t)in[21] << 8) |
                       ((uint32_t)in[22] << 16) |
                       ((uint32_t)in[23] << 24);

    if (magic != QWM_PROTO_MAGIC || version != QWM_PROTO_VERSION) {
        return QWM_ERR_PROTO;
    }
    if (plen > QWM_MAX_PAYLOAD_BYTES || fdcnt > QWM_MAX_FDS) {
        return QWM_ERR_PROTO;
    }

    /* Replies carry QWM_OP_REPLY_BIT; requests must be role-authorized */
    if ((opcode & QWM_OP_REPLY_BIT) == 0u) {
        if (role != QWM_CHAN_NONE && !qwm_proto_opcode_allowed(opcode, role)) {
            return QWM_ERR_EPERM;
        }
    }

    out->magic       = magic;
    out->version     = version;
    out->opcode      = opcode;
    out->flags       = flags;
    out->req_id      = req_id;
    out->payload_len = plen;
    out->fd_count    = fdcnt;
    return QWM_OK;
}

/*@
  assigns \nothing;
  ensures \result == QWM_OK || \result == QWM_ERR_PROTO;
  ensures \result == QWM_OK ==>
      (payload_len <= QWM_MAX_PAYLOAD_BYTES &&
       fd_count <= QWM_MAX_FDS &&
       total_received == (size_t)QWM_HDR_SIZE + (size_t)payload_len);
*/
int qwm_proto_validate_frame_len(uint32_t payload_len,
                                 uint32_t fd_count,
                                 size_t total_received) {
    if (payload_len > QWM_MAX_PAYLOAD_BYTES || fd_count > QWM_MAX_FDS) {
        return QWM_ERR_PROTO;
    }
    size_t expected = (size_t)QWM_HDR_SIZE + (size_t)payload_len;
    if (total_received != expected) {
        return QWM_ERR_PROTO;
    }
    return QWM_OK;
}
