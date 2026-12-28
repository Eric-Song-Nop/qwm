/*
 * src/core/qwm_redact.c — Pure C17 verified privacy redaction & fail-closed engine
 */
#include "core/qwm_core.h"

/*@
  requires \valid(reg);
  assigns *reg;
  ensures reg->policy_epoch == 1u;
  ensures reg->mask_overflow == 0u;
*/
void qwm_redact_init(qwm_redact_registry_t *reg) {
    reg->policy_epoch = 1u;
    reg->mask_overflow = 0u;
    /*@
      loop invariant 0 <= i <= QWM_MAX_MASKS;
      loop assigns i, reg->masks[0 .. QWM_MAX_MASKS - 1];
      loop variant QWM_MAX_MASKS - i;
    */
    for (uint32_t i = 0u; i < QWM_MAX_MASKS; i++) {
        reg->masks[i].active = 0u;
        reg->masks[i].mask_id = 0u;
        reg->masks[i].window_id = 0u;
        reg->masks[i].rect.x = 0;
        reg->masks[i].rect.y = 0;
        reg->masks[i].rect.w = 0u;
        reg->masks[i].rect.h = 0u;
        reg->masks[i].policy_epoch = 0u;
        reg->masks[i].geom_epoch = 0u;
        reg->masks[i].expires_at_ns = 0u;
        reg->masks[i].fail_policy = QWM_FAIL_REJECT;
    }
    /*@
      loop invariant 0 <= j <= QWM_MAX_SECRETS;
      loop assigns j, reg->secrets[0 .. QWM_MAX_SECRETS - 1];
      loop variant QWM_MAX_SECRETS - j;
    */
    for (uint32_t j = 0u; j < QWM_MAX_SECRETS; j++) {
        reg->secrets[j].active = 0u;
        reg->secrets[j].len = 0u;
        /*@
          loop invariant 0 <= k <= QWM_MAX_SECRET_LEN;
          loop assigns k, reg->secrets[j].bytes[0 .. QWM_MAX_SECRET_LEN - 1];
          loop variant QWM_MAX_SECRET_LEN - k;
        */
        for (uint32_t k = 0u; k < QWM_MAX_SECRET_LEN; k++) {
            reg->secrets[j].bytes[k] = '\0';
        }
    }
}

/*@
  requires \valid(reg);
  assigns *reg;
  ensures \result == QWM_OK || \result == QWM_ERR_INVAL || \result == QWM_ERR_NOMEM;
*/
int qwm_redact_set_mask(qwm_redact_registry_t *reg,
                        uint32_t mask_id,
                        uint32_t window_id,
                        qwm_rect_t rect,
                        uint64_t geom_epoch,
                        uint64_t expires_at_ns,
                        qwm_redact_fail_policy_t fail_policy) {
    if (window_id == 0u || rect.w == 0u || rect.h == 0u) {
        return QWM_ERR_INVAL;
    }
    if (fail_policy != QWM_FAIL_REJECT && fail_policy != QWM_FAIL_FULL_MASK) {
        return QWM_ERR_INVAL;
    }

    uint32_t slot = QWM_MAX_MASKS;
    /*@
      loop invariant 0 <= i <= QWM_MAX_MASKS;
      loop invariant slot == QWM_MAX_MASKS || slot < QWM_MAX_MASKS;
      loop assigns i, slot;
      loop variant QWM_MAX_MASKS - i;
    */
    for (uint32_t i = 0u; i < QWM_MAX_MASKS; i++) {
        if (reg->masks[i].active != 0u &&
            reg->masks[i].window_id == window_id &&
            reg->masks[i].mask_id == mask_id) {
            slot = i;
            break;
        }
        if (reg->masks[i].active == 0u && slot == QWM_MAX_MASKS) {
            slot = i;
        }
    }

    if (slot >= QWM_MAX_MASKS) {
        /* Fail-closed: record overflow so subsequent evaluations full-mask/reject */
        reg->mask_overflow = 1u;
        return QWM_ERR_NOMEM;
    }

    reg->policy_epoch += 1u;
    reg->masks[slot].active = 1u;
    reg->masks[slot].mask_id = mask_id;
    reg->masks[slot].window_id = window_id;
    reg->masks[slot].rect = rect;
    reg->masks[slot].policy_epoch = reg->policy_epoch;
    reg->masks[slot].geom_epoch = geom_epoch;
    reg->masks[slot].expires_at_ns = expires_at_ns;
    reg->masks[slot].fail_policy = fail_policy;
    return QWM_OK;
}

/*@
  requires \valid(reg);
  assigns *reg;
  ensures \result == QWM_OK;
*/
int qwm_redact_clear_window(qwm_redact_registry_t *reg, uint32_t window_id) {
    reg->policy_epoch += 1u;
    /*@
      loop invariant 0 <= i <= QWM_MAX_MASKS;
      loop assigns i, reg->masks[0 .. QWM_MAX_MASKS - 1];
      loop variant QWM_MAX_MASKS - i;
    */
    for (uint32_t i = 0u; i < QWM_MAX_MASKS; i++) {
        if (window_id == 0u || reg->masks[i].window_id == window_id) {
            reg->masks[i].active = 0u;
        }
    }
    if (window_id == 0u) {
        reg->mask_overflow = 0u;
    }
    return QWM_OK;
}

/*@
  requires \valid(reg);
  requires len > 0 && len < QWM_MAX_SECRET_LEN ==> \valid_read(secret + (0 .. len - 1));
  requires len > 0 && len < QWM_MAX_SECRET_LEN ==> \separated(reg, secret + (0 .. len - 1));
  assigns *reg;
  ensures \result == QWM_OK || \result == QWM_ERR_INVAL || \result == QWM_ERR_NOMEM;
*/
int qwm_redact_add_secret(qwm_redact_registry_t *reg, const char *secret, uint32_t len) {
    if (secret == NULL || len == 0u || len >= QWM_MAX_SECRET_LEN) {
        return QWM_ERR_INVAL;
    }
    uint32_t slot = QWM_MAX_SECRETS;
    /*@
      loop invariant 0 <= i <= QWM_MAX_SECRETS;
      loop invariant slot == QWM_MAX_SECRETS || slot < QWM_MAX_SECRETS;
      loop assigns i, slot;
      loop variant QWM_MAX_SECRETS - i;
    */
    for (uint32_t i = 0u; i < QWM_MAX_SECRETS; i++) {
        if (reg->secrets[i].active == 0u) {
            slot = i;
            break;
        }
    }
    if (slot >= QWM_MAX_SECRETS) {
        return QWM_ERR_NOMEM;
    }
    reg->secrets[slot].active = 1u;
    reg->secrets[slot].len = len;
    /*@
      loop invariant 0 <= k <= len;
      loop assigns k, reg->secrets[slot].bytes[0 .. QWM_MAX_SECRET_LEN - 1];
      loop variant len - k;
    */
    for (uint32_t k = 0u; k < len; k++) {
        reg->secrets[slot].bytes[k] = secret[k];
    }
    reg->secrets[slot].bytes[len] = '\0';
    return QWM_OK;
}

/*@
  requires \valid_read(reg);
  requires \valid(out_active_masks);
  requires \separated(reg, out_active_masks);
  assigns *out_active_masks;
  ensures \result == QWM_REDACT_DECISION_ALLOW ||
          \result == QWM_REDACT_DECISION_FULL_MASK ||
          \result == QWM_REDACT_DECISION_REJECT;
  ensures reg->mask_overflow != 0u ==> \result == QWM_REDACT_DECISION_FULL_MASK;
*/
qwm_redact_decision_t qwm_redact_evaluate(const qwm_redact_registry_t *reg,
                                          uint32_t window_id,
                                          uint64_t current_geom_epoch,
                                          uint64_t now_ns,
                                          uint32_t *out_active_masks) {
    *out_active_masks = 0u;
    if (reg->mask_overflow != 0u) {
        return QWM_REDACT_DECISION_FULL_MASK;
    }

    uint32_t count = 0u;
    uint32_t need_full_mask = 0u;
    uint32_t need_reject = 0u;

    /*@
      loop invariant 0 <= i <= QWM_MAX_MASKS;
      loop invariant count <= i;
      loop assigns i, count, need_full_mask, need_reject;
      loop variant QWM_MAX_MASKS - i;
    */
    for (uint32_t i = 0u; i < QWM_MAX_MASKS; i++) {
        const qwm_mask_entry_t *m = &reg->masks[i];
        if (m->active == 0u || m->window_id != window_id) {
            continue;
        }
        count += 1u;
        int expired = (m->expires_at_ns != 0u && now_ns > m->expires_at_ns) ? 1 : 0;
        int geom_stale = (m->geom_epoch != 0u && current_geom_epoch != m->geom_epoch) ? 1 : 0;
        if (expired || geom_stale) {
            if (m->fail_policy == QWM_FAIL_REJECT) {
                need_reject = 1u;
            } else {
                need_full_mask = 1u;
            }
        }
    }

    *out_active_masks = count;
    if (need_reject != 0u) {
        return QWM_REDACT_DECISION_REJECT;
    }
    if (need_full_mask != 0u) {
        return QWM_REDACT_DECISION_FULL_MASK;
    }
    return QWM_REDACT_DECISION_ALLOW;
}

/*@
  predicate qwm_span_filled{L}(uint32_t *pixels, integer lo, integer hi, uint32_t fill) =
      \forall integer idx; lo <= idx < hi ==> \at(pixels[idx], L) == fill;

  lemma qwm_span_filled_frame{L1, L2}:
    \forall uint32_t *pixels, integer lo, integer hi, uint32_t fill;
    (\forall integer idx; lo <= idx < hi ==>
        \at(pixels[idx], L2) == \at(pixels[idx], L1)) ==>
    qwm_span_filled{L1}(pixels, lo, hi, fill) ==>
    qwm_span_filled{L2}(pixels, lo, hi, fill);

  predicate qwm_rect_row_filled{L}(uint32_t *pixels, integer frame_w, integer row,
                                   integer x0, integer x1, uint32_t fill) =
      qwm_span_filled{L}(pixels, row * frame_w + x0, row * frame_w + x1, fill);
*/

/*@
  requires frame_w > 0 && frame_w <= QWM_MAX_DIM;
  requires 0 <= py < QWM_MAX_DIM;
  requires 0 <= x0 <= x1 <= frame_w;
  requires \valid(pixels + (py * frame_w + x0 .. py * frame_w + x1 - 1));
  assigns pixels[py * frame_w + x0 .. py * frame_w + x1 - 1];
  ensures qwm_rect_row_filled(pixels, frame_w, py, x0, x1, fill_pixel);
  ensures \forall integer ry;
      (0 <= ry < py && \old(qwm_rect_row_filled(pixels, frame_w, ry, x0, x1, fill_pixel))) ==>
      qwm_rect_row_filled(pixels, frame_w, ry, x0, x1, fill_pixel);
*/
static void qwm_redact_fill_row_u32(uint32_t *pixels,
                                    uint32_t frame_w,
                                    uint32_t py,
                                    uint32_t x0,
                                    uint32_t x1,
                                    uint32_t fill_pixel) {
    uint64_t row_base = (uint64_t)py * (uint64_t)frame_w;
    /*@ assert row_base == py * frame_w; */
    uint32_t px;
    /*@
      loop invariant x0 <= px <= x1;
      loop invariant row_base == py * frame_w;
      loop invariant \forall integer idx; row_base + x0 <= idx < row_base + px ==>
          pixels[idx] == fill_pixel;
      loop invariant \forall integer k; 0 <= k < row_base + x0 ==>
          pixels[k] == \at(pixels[k], Pre);
      loop assigns px, pixels[row_base + x0 .. row_base + x1 - 1];
      loop variant x1 - px;
    */
    for (px = x0; px < x1; px++) {
        pixels[row_base + (uint64_t)px] = fill_pixel;
    }
    /*@ assert px == x1; */
    /*@ assert \forall integer ry; 0 <= ry < py ==>
          0 <= ry * frame_w + x0 && ry * frame_w + x1 <= row_base + x0; */
    /*@ assert \forall integer ry; 0 <= ry < py ==>
          \forall integer idx; ry * frame_w + x0 <= idx < ry * frame_w + x1 ==>
          pixels[idx] == \at(pixels[idx], Pre); */
}

/*@
  requires frame_w > 0 && frame_h > 0;
  requires frame_w <= QWM_MAX_DIM && frame_h <= QWM_MAX_DIM;
  requires clip.x <= frame_w && clip.y <= frame_h;
  requires clip.x + clip.w <= frame_w;
  requires clip.y + clip.h <= frame_h;
  requires \valid(pixels + (0 .. frame_w * frame_h - 1));
  assigns pixels[0 .. frame_w * frame_h - 1];
  ensures \result == QWM_OK;
  ensures \forall integer py;
      (clip.y <= py < clip.y + clip.h) ==>
      qwm_rect_row_filled(pixels, frame_w, py, clip.x, clip.x + clip.w, fill_pixel);
*/
int qwm_redact_fill_rect_u32(uint32_t *pixels,
                             uint32_t frame_w,
                             uint32_t frame_h,
                             qwm_u32_rect_t clip,
                             uint32_t fill_pixel) {
    (void)frame_h;
    if (clip.w == 0u || clip.h == 0u) {
        return QWM_OK;
    }
    uint32_t y_end = clip.y + clip.h;
    uint32_t x_end = clip.x + clip.w;
    /*@ assert y_end == clip.y + clip.h && x_end == clip.x + clip.w; */
    uint32_t py;
    /*@
      loop invariant clip.y <= py <= y_end;
      loop invariant \forall integer ry;
          (clip.y <= ry < py) ==>
          qwm_rect_row_filled(pixels, frame_w, ry, clip.x, x_end, fill_pixel);
      loop assigns py, pixels[0 .. frame_w * frame_h - 1];
      loop variant y_end - py;
    */
    for (py = clip.y; py < y_end; py++) {
        qwm_redact_fill_row_u32(pixels, frame_w, py, clip.x, x_end, fill_pixel);
    }
    /*@ assert py == clip.y + clip.h; */
    return QWM_OK;
}

/*@
  requires \valid_read(reg);
  requires frame_w > 0 && frame_h > 0 && frame_w <= QWM_MAX_DIM && frame_h <= QWM_MAX_DIM;
  requires \valid(pixels + (0 .. (uint64_t)frame_w * (uint64_t)frame_h - 1));
  requires \valid(out_masks_applied) && \valid(out_full_masked);
  requires \separated(reg, pixels + (0 .. (uint64_t)frame_w * (uint64_t)frame_h - 1),
                      out_masks_applied, out_full_masked);
  assigns pixels[0 .. (uint64_t)frame_w * (uint64_t)frame_h - 1],
          *out_masks_applied, *out_full_masked;
  ensures \result == QWM_OK || \result == QWM_ERR_PRIVACY_STALE;
*/
int qwm_redact_apply_frame(const qwm_redact_registry_t *reg,
                           uint32_t window_id,
                           uint64_t current_geom_epoch,
                           uint64_t now_ns,
                           uint32_t *pixels,
                           uint32_t frame_w,
                           uint32_t frame_h,
                           uint32_t *out_masks_applied,
                           uint32_t *out_full_masked) {
    *out_masks_applied = 0u;
    *out_full_masked = 0u;

    uint32_t active_masks = 0u;
    qwm_redact_decision_t dec = qwm_redact_evaluate(
        reg, window_id, current_geom_epoch, now_ns, &active_masks);

    if (dec == QWM_REDACT_DECISION_REJECT) {
        /* Zero entire buffer before returning error so caller never retains raw data */
        qwm_u32_rect_t full = { 0u, 0u, frame_w, frame_h };
        (void)qwm_redact_fill_rect_u32(pixels, frame_w, frame_h, full, QWM_REDACT_FILL_PIXEL);
        *out_full_masked = 1u;
        return QWM_ERR_PRIVACY_STALE;
    }

    if (dec == QWM_REDACT_DECISION_FULL_MASK) {
        qwm_u32_rect_t full = { 0u, 0u, frame_w, frame_h };
        (void)qwm_redact_fill_rect_u32(pixels, frame_w, frame_h, full, QWM_REDACT_FILL_PIXEL);
        *out_masks_applied = (active_masks > 0u) ? active_masks : 1u;
        *out_full_masked = 1u;
        return QWM_OK;
    }

    uint32_t applied = 0u;
    /*@
      loop invariant 0 <= i <= QWM_MAX_MASKS;
      loop invariant applied <= i;
      loop assigns i, applied, pixels[0 .. (uint64_t)frame_w * (uint64_t)frame_h - 1];
      loop variant QWM_MAX_MASKS - i;
    */
    for (uint32_t i = 0u; i < QWM_MAX_MASKS; i++) {
        const qwm_mask_entry_t *m = &reg->masks[i];
        if (m->active == 0u || m->window_id != window_id) {
            continue;
        }
        qwm_u32_rect_t clip;
        (void)qwm_geom_clip_rect(m->rect, frame_w, frame_h, &clip);
        if (clip.w > 0u && clip.h > 0u) {
            (void)qwm_redact_fill_rect_u32(pixels, frame_w, frame_h, clip, QWM_REDACT_FILL_PIXEL);
            applied += 1u;
        }
    }
    *out_masks_applied = applied;
    return QWM_OK;
}

/*@
  requires len == 0 || \valid(buf + (0 .. len - 1));
  assigns buf[0 .. len - 1];
  ensures \forall size_t i; 0 <= i < len ==> buf[i] == 0;
*/
void qwm_redact_zero_buffer(uint8_t *buf, size_t len) {
    /*@
      loop invariant 0 <= i <= len;
      loop invariant \forall size_t k; 0 <= k < i ==> buf[k] == 0;
      loop assigns i, buf[0 .. len - 1];
      loop variant len - i;
    */
    for (size_t i = 0u; i < len; i++) {
        buf[i] = 0u;
    }
}

/*@
  requires \valid_read(reg);
  requires buf_cap > 0 ==> \valid(text + (0 .. buf_cap - 1));
  requires buf_cap > 0 ==> \separated(reg, text + (0 .. buf_cap - 1));
  assigns text[0 .. buf_cap - 1];
*/
uint32_t qwm_redact_scrub_text(const qwm_redact_registry_t *reg,
                               char *text,
                               uint32_t buf_cap) {
    if (text == NULL || buf_cap == 0u) {
        return 0u;
    }
    /* Compute bounded length */
    uint32_t tlen = 0u;
    /*@
      loop invariant 0 <= tlen <= buf_cap;
      loop assigns tlen;
      loop variant buf_cap - tlen;
    */
    while (tlen < buf_cap && text[tlen] != '\0') {
        tlen += 1u;
    }
    if (tlen == buf_cap) {
        text[buf_cap - 1u] = '\0';
        tlen = buf_cap - 1u;
    }

    uint32_t hits = 0u;
    /*@
      loop invariant 0 <= s <= QWM_MAX_SECRETS;
      loop assigns s, hits, text[0 .. buf_cap - 1];
      loop variant QWM_MAX_SECRETS - s;
    */
    for (uint32_t s = 0u; s < QWM_MAX_SECRETS; s++) {
        if (reg->secrets[s].active == 0u) {
            continue;
        }
        uint32_t slen = reg->secrets[s].len;
        if (slen == 0u || slen >= QWM_MAX_SECRET_LEN || slen > tlen) {
            continue;
        }
        uint32_t limit = tlen - slen;
        /*@
          loop invariant 0 <= pos <= limit + 1;
          loop assigns pos, hits, text[0 .. buf_cap - 1];
          loop variant (limit + 1) - pos;
        */
        for (uint32_t pos = 0u; pos <= limit; pos++) {
            uint32_t match = 1u;
            /*@
              loop invariant 0 <= k <= slen;
              loop assigns k, match;
              loop variant slen - k;
            */
            for (uint32_t k = 0u; k < slen; k++) {
                if (text[pos + k] != reg->secrets[s].bytes[k]) {
                    match = 0u;
                    break;
                }
            }
            if (match != 0u) {
                /*@
                  loop invariant 0 <= k <= slen;
                  loop assigns k, text[0 .. buf_cap - 1];
                  loop variant slen - k;
                */
                for (uint32_t k = 0u; k < slen; k++) {
                    text[pos + k] = '*';
                }
                hits += 1u;
            }
        }
    }
    return hits;
}
