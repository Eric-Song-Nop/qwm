/*
 * fuzz/fuzz_geom_redact.c — libFuzzer target for qwm geometry math, clipping,
 * tiling, hit-testing, and privacy redaction (masks, fail-closed, scrub_text,
 * zero_buffer) on bounded pixel buffers up to 64x64.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "qwm/qwm_types.h"
#include "core/qwm_core.h"

#define FUZZ_CHECK(cond)      \
    do {                      \
        if (!(cond)) {        \
            abort();          \
        }                     \
    } while (0)

#define FUZZ_MAX_FRAME_DIM 64u

typedef struct fuzz_reader {
    const uint8_t *data;
    size_t         size;
    size_t         pos;
} fuzz_reader_t;

static uint8_t fr_u8(fuzz_reader_t *r) {
    if (r->pos < r->size) {
        return r->data[r->pos++];
    }
    return 0u;
}

static uint16_t fr_u16(fuzz_reader_t *r) {
    uint16_t lo = fr_u8(r);
    uint16_t hi = fr_u8(r);
    return (uint16_t)(lo | (uint16_t)(hi << 8));
}

static uint32_t fr_u32(fuzz_reader_t *r) {
    uint32_t b0 = fr_u8(r);
    uint32_t b1 = fr_u8(r);
    uint32_t b2 = fr_u8(r);
    uint32_t b3 = fr_u8(r);
    return b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
}

static int32_t fr_i32(fuzz_reader_t *r) {
    uint32_t u = fr_u32(r);
    int32_t s = 0;
    memcpy(&s, &u, sizeof(s));
    return s;
}

static uint64_t fr_u64(fuzz_reader_t *r) {
    uint64_t lo = fr_u32(r);
    uint64_t hi = fr_u32(r);
    return lo | (hi << 32);
}

static void fuzz_geometry(fuzz_reader_t *r) {
    /* 1. calc_frame_layout & pixel_offset */
    uint32_t w      = fr_u32(r);
    uint32_t h      = fr_u32(r);
    uint32_t bpp    = (fr_u8(r) & 1u) ? QWM_BPP : (uint32_t)fr_u8(r);
    uint32_t x      = fr_u32(r);
    uint32_t y      = fr_u32(r);
    uint32_t stride = fr_u32(r);

    uint32_t out_stride = 0xDEADBEEFu;
    uint64_t out_bytes  = 0xDEADBEEFULL;
    int rc = qwm_geom_calc_frame_layout(w, h, bpp, &out_stride, &out_bytes);
    if (w > 0u && h > 0u && w <= QWM_MAX_DIM && h <= QWM_MAX_DIM && bpp == QWM_BPP) {
        FUZZ_CHECK(rc == QWM_OK);
        FUZZ_CHECK(out_stride == w * QWM_BPP);
        FUZZ_CHECK(out_bytes == (uint64_t)w * (uint64_t)h * (uint64_t)QWM_BPP);
        FUZZ_CHECK(out_bytes <= (uint64_t)QWM_MAX_DIM * (uint64_t)QWM_MAX_DIM * 4ULL);

        /* Test pixel_offset with valid stride */
        uint64_t off = 0u;
        uint32_t vx = x % w;
        uint32_t vy = y % h;
        FUZZ_CHECK(qwm_geom_pixel_offset(vx, vy, w, h, out_stride, bpp, &off) == QWM_OK);
        FUZZ_CHECK(off == (uint64_t)vy * (uint64_t)out_stride + (uint64_t)vx * (uint64_t)bpp);
        FUZZ_CHECK(off + (uint64_t)bpp <= out_bytes);
    } else {
        FUZZ_CHECK(rc == QWM_ERR_INVAL || rc == QWM_ERR_OVERFLOW);
        FUZZ_CHECK(out_stride == 0u && out_bytes == 0u);
    }

    /* Raw pixel_offset */
    {
        uint64_t off = 123u;
        int orc = qwm_geom_pixel_offset(x, y, w, h, stride, bpp, &off);
        if (orc == QWM_OK) {
            FUZZ_CHECK(w > 0u && h > 0u && w <= QWM_MAX_DIM && h <= QWM_MAX_DIM);
            FUZZ_CHECK(bpp == QWM_BPP && stride == w * bpp && x < w && y < h);
            FUZZ_CHECK(off == (uint64_t)y * (uint64_t)stride + (uint64_t)x * (uint64_t)bpp);
            FUZZ_CHECK(off + (uint64_t)bpp <= (uint64_t)stride * (uint64_t)h);
        } else {
            FUZZ_CHECK(orc == QWM_ERR_INVAL || orc == QWM_ERR_OVERFLOW);
            FUZZ_CHECK(off == 0u);
        }
    }

    /* 2. clip_rect: both large bounds (<= QWM_MAX_DIM) and small oracle-checked bounds */
    qwm_rect_t rect;
    rect.x = fr_i32(r);
    rect.y = fr_i32(r);
    rect.w = fr_u32(r);
    rect.h = fr_u32(r);

    uint32_t bw = fr_u16(r) % (QWM_MAX_DIM + 1u);
    uint32_t bh = fr_u16(r) % (QWM_MAX_DIM + 1u);
    qwm_u32_rect_t clip;
    FUZZ_CHECK(qwm_geom_clip_rect(rect, bw, bh, &clip) == QWM_OK);
    FUZZ_CHECK(clip.x <= bw && clip.y <= bh);
    FUZZ_CHECK((uint64_t)clip.x + (uint64_t)clip.w <= (uint64_t)bw);
    FUZZ_CHECK((uint64_t)clip.y + (uint64_t)clip.h <= (uint64_t)bh);

    /* Exact pixel-level oracle check on small bounds (up to 32x32) */
    uint32_t sbw = fr_u8(r) % 33u;
    uint32_t sbh = fr_u8(r) % 33u;
    qwm_rect_t srect;
    srect.x = (int32_t)(int8_t)fr_u8(r);
    srect.y = (int32_t)(int8_t)fr_u8(r);
    srect.w = (uint32_t)fr_u8(r);
    srect.h = (uint32_t)fr_u8(r);
    qwm_u32_rect_t sclip;
    FUZZ_CHECK(qwm_geom_clip_rect(srect, sbw, sbh, &sclip) == QWM_OK);
    FUZZ_CHECK(sclip.x <= sbw && sclip.y <= sbh);
    FUZZ_CHECK(sclip.x + sclip.w <= sbw && sclip.y + sclip.h <= sbh);

    int64_t rx0 = (int64_t)srect.x;
    int64_t ry0 = (int64_t)srect.y;
    int64_t rx1 = rx0 + (int64_t)srect.w;
    int64_t ry1 = ry0 + (int64_t)srect.h;
    for (uint32_t py = 0u; py < sbh; py++) {
        for (uint32_t px = 0u; px < sbw; px++) {
            int in_orig = ((int64_t)px >= rx0 && (int64_t)px < rx1 &&
                           (int64_t)py >= ry0 && (int64_t)py < ry1);
            int in_clip = (sclip.w > 0u && sclip.h > 0u &&
                           px >= sclip.x && px < sclip.x + sclip.w &&
                           py >= sclip.y && py < sclip.y + sclip.h);
            FUZZ_CHECK(in_orig == in_clip);
        }
    }

    /* 3. tile_layout & tile_slot_pos */
    uint32_t tcount = fr_u8(r) % 24u;
    uint32_t tcols  = fr_u8(r) % 24u;
    uint32_t tw     = fr_u16(r);
    uint32_t th     = fr_u16(r);
    uint32_t aw = 1u, ah = 1u;
    uint64_t tbytes = 1u;
    int trc = qwm_geom_tile_layout(tcount, tcols, tw, th, &aw, &ah, &tbytes);
    if (trc == QWM_OK) {
        FUZZ_CHECK(aw > 0u && aw <= QWM_MAX_DIM);
        FUZZ_CHECK(ah > 0u && ah <= QWM_MAX_DIM);
        FUZZ_CHECK(tbytes == (uint64_t)aw * (uint64_t)ah * (uint64_t)QWM_BPP);

        uint32_t eff_cols = (tcols > tcount) ? tcount : tcols;
        for (uint32_t i = 0u; i < tcount; i++) {
            uint32_t sx = 0u, sy = 0u;
            FUZZ_CHECK(qwm_geom_tile_slot_pos(i, eff_cols, tw, th, &sx, &sy) == QWM_OK);
            FUZZ_CHECK((uint64_t)sx + (uint64_t)tw <= (uint64_t)aw);
            FUZZ_CHECK((uint64_t)sy + (uint64_t)th <= (uint64_t)ah);
        }
    } else {
        FUZZ_CHECK(trc == QWM_ERR_INVAL || trc == QWM_ERR_OVERFLOW);
        FUZZ_CHECK(aw == 0u && ah == 0u && tbytes == 0u);
    }

    /* Raw tile_slot_pos */
    {
        uint32_t idx = fr_u8(r);
        uint32_t sx = 1u, sy = 1u;
        int src = qwm_geom_tile_slot_pos(idx, tcols, tw, th, &sx, &sy);
        if (src == QWM_OK) {
            FUZZ_CHECK(idx < QWM_MAX_TILE_WINS && tcols > 0u && tcols <= QWM_MAX_TILE_WINS);
            FUZZ_CHECK((uint64_t)sx + (uint64_t)tw <= (uint64_t)QWM_MAX_DIM);
            FUZZ_CHECK((uint64_t)sy + (uint64_t)th <= (uint64_t)QWM_MAX_DIM);
        } else {
            FUZZ_CHECK(src == QWM_ERR_INVAL || src == QWM_ERR_OVERFLOW);
            FUZZ_CHECK(sx == 0u && sy == 0u);
        }
    }

    /* 4. hit_test (including NULL/empty and reference oracle) */
    FUZZ_CHECK(qwm_geom_hit_test(NULL, 0u, 0, 0) == 0u);
    uint32_t wcount = fr_u8(r) % (QWM_MAX_WINDOWS + 1u);
    qwm_win_geom_t wins[QWM_MAX_WINDOWS];
    for (uint32_t i = 0u; i < wcount; i++) {
        wins[i].window_id = (uint32_t)(fr_u8(r) % 16u);
        wins[i].x         = (int32_t)(int16_t)fr_u16(r);
        wins[i].y         = (int32_t)(int16_t)fr_u16(r);
        wins[i].w         = (uint32_t)fr_u16(r);
        wins[i].h         = (uint32_t)fr_u16(r);
        wins[i].mapped    = (uint32_t)(fr_u8(r) & 1u);
        wins[i].z_index   = (uint32_t)fr_u8(r);
    }
    int32_t px = (int32_t)(int16_t)fr_u16(r);
    int32_t py = (int32_t)(int16_t)fr_u16(r);
    uint32_t hit = qwm_geom_hit_test(wins, wcount, px, py);

    /* Independent oracle */
    uint32_t exp_wid = 0u;
    uint32_t exp_z   = 0u;
    int      exp_hit = 0;
    for (uint32_t i = 0u; i < wcount; i++) {
        if (wins[i].mapped == 0u || wins[i].w == 0u || wins[i].h == 0u || wins[i].window_id == 0u) {
            continue;
        }
        int64_t x0 = (int64_t)wins[i].x;
        int64_t y0 = (int64_t)wins[i].y;
        int64_t x1 = x0 + (int64_t)wins[i].w;
        int64_t y1 = y0 + (int64_t)wins[i].h;
        if ((int64_t)px >= x0 && (int64_t)px < x1 && (int64_t)py >= y0 && (int64_t)py < y1) {
            if (!exp_hit || wins[i].z_index >= exp_z) {
                exp_wid = wins[i].window_id;
                exp_z   = wins[i].z_index;
                exp_hit = 1;
            }
        }
    }
    FUZZ_CHECK(hit == exp_wid);
}

static void fuzz_redaction(fuzz_reader_t *r) {
    qwm_redact_registry_t reg;
    qwm_redact_init(&reg);
    FUZZ_CHECK(reg.policy_epoch == 1u);
    FUZZ_CHECK(reg.mask_overflow == 0u);

    uint32_t frame_w = (fr_u8(r) % FUZZ_MAX_FRAME_DIM) + 1u;
    uint32_t frame_h = (fr_u8(r) % FUZZ_MAX_FRAME_DIM) + 1u;
    uint32_t target_wid = (fr_u8(r) % 4u) + 1u;
    uint64_t cur_geom_epoch = (uint64_t)(fr_u8(r) % 4u);
    uint64_t now_ns = fr_u64(r) & 0xFFFFULL;

    /* Run up to 38 mask ops (can exceed QWM_MAX_MASKS=32 to trigger mask_overflow) */
    uint32_t nops = fr_u8(r) % 39u;
    for (uint32_t op = 0u; op < nops; op++) {
        uint8_t kind = fr_u8(r) % 6u;
        if (kind == 5u) {
            uint32_t cwid = fr_u8(r) % 5u; /* 0 clears all + mask_overflow */
            uint64_t prev_ep = reg.policy_epoch;
            FUZZ_CHECK(qwm_redact_clear_window(&reg, cwid) == QWM_OK);
            FUZZ_CHECK(reg.policy_epoch == prev_ep + 1u);
            if (cwid == 0u) {
                FUZZ_CHECK(reg.mask_overflow == 0u);
            }
        } else {
            uint32_t mask_id = fr_u8(r) % 40u;
            uint32_t wid     = (kind == 4u) ? 0u : ((fr_u8(r) % 4u) + 1u);
            qwm_rect_t mrect;
            mrect.x = (int32_t)(int8_t)fr_u8(r);
            mrect.y = (int32_t)(int8_t)fr_u8(r);
            mrect.w = (kind == 4u) ? 0u : (uint32_t)(fr_u8(r) % 80u);
            mrect.h = (uint32_t)(fr_u8(r) % 80u);
            uint64_t gep = (uint64_t)(fr_u8(r) % 4u);
            uint64_t exp = (fr_u8(r) & 1u) ? 0u : (uint64_t)(fr_u16(r));
            qwm_redact_fail_policy_t fp = (qwm_redact_fail_policy_t)(fr_u8(r) % 3u);

            int mrc = qwm_redact_set_mask(&reg, mask_id, wid, mrect, gep, exp, fp);
            FUZZ_CHECK(mrc == QWM_OK || mrc == QWM_ERR_INVAL || mrc == QWM_ERR_NOMEM);
            if (mrc == QWM_ERR_NOMEM) {
                FUZZ_CHECK(reg.mask_overflow == 1u);
            }
        }
    }

    /* Evaluate redaction decision */
    uint32_t eval_active = 0xFFFFu;
    qwm_redact_decision_t dec = qwm_redact_evaluate(
        &reg, target_wid, cur_geom_epoch, now_ns, &eval_active);
    FUZZ_CHECK(dec == QWM_REDACT_DECISION_ALLOW ||
               dec == QWM_REDACT_DECISION_FULL_MASK ||
               dec == QWM_REDACT_DECISION_REJECT);
    if (reg.mask_overflow != 0u) {
        FUZZ_CHECK(dec == QWM_REDACT_DECISION_FULL_MASK);
    }

    /* Prepare bounded pixel buffer (up to 64x64) filled with non-fill sentinels */
    uint32_t pixels[FUZZ_MAX_FRAME_DIM * FUZZ_MAX_FRAME_DIM];
    uint32_t orig[FUZZ_MAX_FRAME_DIM * FUZZ_MAX_FRAME_DIM];
    uint32_t total_px = frame_w * frame_h;
    for (uint32_t i = 0u; i < total_px; i++) {
        uint32_t v = 0x11223344u ^ (i * 2654435761u);
        if (v == QWM_REDACT_FILL_PIXEL) {
            v ^= 1u;
        }
        pixels[i] = v;
        orig[i]   = v;
    }

    uint32_t masks_applied = 999u;
    uint32_t full_masked   = 999u;
    int arc = qwm_redact_apply_frame(&reg, target_wid, cur_geom_epoch, now_ns,
                                     pixels, frame_w, frame_h,
                                     &masks_applied, &full_masked);

    if (dec == QWM_REDACT_DECISION_REJECT) {
        FUZZ_CHECK(arc == QWM_ERR_PRIVACY_STALE);
        FUZZ_CHECK(full_masked == 1u);
        for (uint32_t i = 0u; i < total_px; i++) {
            FUZZ_CHECK(pixels[i] == QWM_REDACT_FILL_PIXEL);
        }
    } else if (dec == QWM_REDACT_DECISION_FULL_MASK) {
        FUZZ_CHECK(arc == QWM_OK);
        FUZZ_CHECK(full_masked == 1u);
        for (uint32_t i = 0u; i < total_px; i++) {
            FUZZ_CHECK(pixels[i] == QWM_REDACT_FILL_PIXEL);
        }
    } else {
        FUZZ_CHECK(arc == QWM_OK);
        FUZZ_CHECK(full_masked == 0u);

        uint8_t expected_mask[FUZZ_MAX_FRAME_DIM * FUZZ_MAX_FRAME_DIM];
        memset(expected_mask, 0, total_px);

        uint32_t expected_applied = 0u;
        for (uint32_t i = 0u; i < QWM_MAX_MASKS; i++) {
            const qwm_mask_entry_t *m = &reg.masks[i];
            if (m->active == 0u || m->window_id != target_wid) {
                continue;
            }
            qwm_u32_rect_t clip;
            FUZZ_CHECK(qwm_geom_clip_rect(m->rect, frame_w, frame_h, &clip) == QWM_OK);
            if (clip.w > 0u && clip.h > 0u) {
                expected_applied += 1u;
                for (uint32_t py = clip.y; py < clip.y + clip.h; py++) {
                    for (uint32_t px = clip.x; px < clip.x + clip.w; px++) {
                        expected_mask[py * frame_w + px] = 1u;
                    }
                }
            }
        }
        FUZZ_CHECK(masks_applied == expected_applied);

        for (uint32_t i = 0u; i < total_px; i++) {
            if (expected_mask[i]) {
                FUZZ_CHECK(pixels[i] == QWM_REDACT_FILL_PIXEL);
            } else {
                FUZZ_CHECK(pixels[i] == orig[i]);
            }
        }
    }

    /* Direct qwm_redact_fill_rect_u32 check */
    {
        qwm_rect_t frect;
        frect.x = (int32_t)(int8_t)fr_u8(r);
        frect.y = (int32_t)(int8_t)fr_u8(r);
        frect.w = (uint32_t)(fr_u8(r) % 80u);
        frect.h = (uint32_t)(fr_u8(r) % 80u);
        qwm_u32_rect_t fclip;
        FUZZ_CHECK(qwm_geom_clip_rect(frect, frame_w, frame_h, &fclip) == QWM_OK);

        memcpy(pixels, orig, total_px * sizeof(uint32_t));
        FUZZ_CHECK(qwm_redact_fill_rect_u32(pixels, frame_w, frame_h, fclip, QWM_REDACT_FILL_PIXEL) == QWM_OK);
        for (uint32_t py = 0u; py < frame_h; py++) {
            for (uint32_t px = 0u; px < frame_w; px++) {
                uint32_t idx = py * frame_w + px;
                if (fclip.w > 0u && fclip.h > 0u &&
                    px >= fclip.x && px < fclip.x + fclip.w &&
                    py >= fclip.y && py < fclip.y + fclip.h) {
                    FUZZ_CHECK(pixels[idx] == QWM_REDACT_FILL_PIXEL);
                } else {
                    FUZZ_CHECK(pixels[idx] == orig[idx]);
                }
            }
        }
    }

    /* qwm_redact_zero_buffer */
    {
        uint8_t zbuf[256];
        size_t zlen = (size_t)(fr_u8(r)) + 1u;
        memset(zbuf, 0xA5, sizeof(zbuf));
        qwm_redact_zero_buffer(zbuf, 0u);
        FUZZ_CHECK(zbuf[0] == 0xA5u);
        qwm_redact_zero_buffer(zbuf, zlen);
        for (size_t i = 0u; i < zlen; i++) {
            FUZZ_CHECK(zbuf[i] == 0u);
        }
        for (size_t i = zlen; i < sizeof(zbuf); i++) {
            FUZZ_CHECK(zbuf[i] == 0xA5u);
        }
    }

    /* Secret registration + scrub_text */
    {
        /* Invalid add_secret checks */
        FUZZ_CHECK(qwm_redact_add_secret(&reg, NULL, 4u) == QWM_ERR_INVAL);
        FUZZ_CHECK(qwm_redact_add_secret(&reg, "x", 0u) == QWM_ERR_INVAL);
        char too_long[QWM_MAX_SECRET_LEN];
        memset(too_long, 'A', sizeof(too_long));
        FUZZ_CHECK(qwm_redact_add_secret(&reg, too_long, QWM_MAX_SECRET_LEN) == QWM_ERR_INVAL);

        uint32_t nsecrets = fr_u8(r) % 19u; /* > QWM_MAX_SECRETS to hit NOMEM */
        for (uint32_t s = 0u; s < nsecrets; s++) {
            uint32_t slen = (fr_u8(r) % 16u) + 1u;
            char sbuf[QWM_MAX_SECRET_LEN];
            for (uint32_t k = 0u; k < slen; k++) {
                /* Printable ASCII mostly avoiding '*' and '\0', occasionally raw */
                uint8_t b = fr_u8(r);
                if ((s & 3u) != 3u) {
                    char c = (char)('!' + (b % 90u));
                    if (c == '*') {
                        c = 'X';
                    }
                    sbuf[k] = c;
                } else {
                    sbuf[k] = (char)b;
                }
            }
            int src = qwm_redact_add_secret(&reg, sbuf, slen);
            FUZZ_CHECK(src == QWM_OK || src == QWM_ERR_NOMEM);
        }

        /* Edge cases: NULL / 0 cap */
        FUZZ_CHECK(qwm_redact_scrub_text(&reg, NULL, 16u) == 0u);
        char tiny[4] = "abc";
        FUZZ_CHECK(qwm_redact_scrub_text(&reg, tiny, 0u) == 0u);

        /* Build text buffer of cap 1..256, mixing fuzz bytes and registered secrets */
        uint32_t cap = (fr_u8(r) % 256u) + 1u;
        char text[256];
        for (uint32_t i = 0u; i < cap; i++) {
            uint8_t b = fr_u8(r);
            /* Keep mostly non-NUL so secrets can be embedded and matched */
            text[i] = (b == 0u && (i + 1u < cap)) ? ' ' : (char)b;
        }
        /* Optionally inject active secrets into text so matching paths are heavily exercised */
        uint32_t inject_pos = 0u;
        for (uint32_t s = 0u; s < QWM_MAX_SECRETS; s++) {
            if (reg.secrets[s].active == 0u) {
                continue;
            }
            if ((fr_u8(r) & 1u) != 0u && inject_pos + reg.secrets[s].len + 1u < cap) {
                memcpy(&text[inject_pos], reg.secrets[s].bytes, reg.secrets[s].len);
                inject_pos += reg.secrets[s].len + 1u;
            }
        }
        /* Sometimes omit trailing NUL to test unterminated-buffer clamping */
        if ((fr_u8(r) & 1u) != 0u) {
            text[cap - 1u] = '\0';
        }

        (void)qwm_redact_scrub_text(&reg, text, cap);

        /* Postcondition 1: result is NUL-terminated within cap */
        uint32_t tlen = 0u;
        while (tlen < cap && text[tlen] != '\0') {
            tlen++;
        }
        FUZZ_CHECK(tlen < cap);

        /* Postcondition 2: zero occurrences of any active non-'*'/non-NUL secret remain */
        for (uint32_t s = 0u; s < QWM_MAX_SECRETS; s++) {
            if (reg.secrets[s].active == 0u) {
                continue;
            }
            uint32_t slen = reg.secrets[s].len;
            FUZZ_CHECK(slen > 0u && slen < QWM_MAX_SECRET_LEN);

            int has_star_or_nul = 0;
            for (uint32_t k = 0u; k < slen; k++) {
                if (reg.secrets[s].bytes[k] == '*' || reg.secrets[s].bytes[k] == '\0') {
                    has_star_or_nul = 1;
                    break;
                }
            }
            if (has_star_or_nul || slen > tlen) {
                continue;
            }

            uint32_t limit = tlen - slen;
            for (uint32_t pos = 0u; pos <= limit; pos++) {
                FUZZ_CHECK(memcmp(&text[pos], reg.secrets[s].bytes, slen) != 0);
            }
        }
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    fuzz_reader_t r = { data, size, 0u };
    fuzz_geometry(&r);
    fuzz_redaction(&r);
    return 0;
}
