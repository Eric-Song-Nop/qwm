/*
 * src/core/qwm_geom.c — Pure C17 verified framebuffer math, clipping, tiling & hit-test
 */
#include "core/qwm_core.h"

/*@
  requires \valid(out_stride);
  requires \valid(out_bytes);
  requires \separated(out_stride, out_bytes);
  assigns *out_stride, *out_bytes;
  behavior valid:
    assumes w > 0 && h > 0 && w <= QWM_MAX_DIM && h <= QWM_MAX_DIM && bpp == QWM_BPP;
    ensures \result == QWM_OK;
    ensures *out_stride == w * QWM_BPP;
    ensures *out_bytes == (uint64_t)w * (uint64_t)h * (uint64_t)QWM_BPP;
    ensures *out_bytes <= (uint64_t)QWM_MAX_DIM * (uint64_t)QWM_MAX_DIM * 4ULL;
  behavior invalid:
    assumes w == 0 || h == 0 || w > QWM_MAX_DIM || h > QWM_MAX_DIM || bpp != QWM_BPP;
    ensures \result == QWM_ERR_OVERFLOW || \result == QWM_ERR_INVAL;
    ensures *out_stride == 0;
    ensures *out_bytes == 0;
  complete behaviors;
  disjoint behaviors;
*/
int qwm_geom_calc_frame_layout(uint32_t w,
                               uint32_t h,
                               uint32_t bpp,
                               uint32_t *out_stride,
                               uint64_t *out_bytes) {
    *out_stride = 0u;
    *out_bytes = 0u;
    if (bpp != QWM_BPP || w == 0u || h == 0u) {
        return QWM_ERR_INVAL;
    }
    if (w > QWM_MAX_DIM || h > QWM_MAX_DIM) {
        return QWM_ERR_OVERFLOW;
    }
    uint32_t stride = w * bpp;
    uint64_t bytes = (uint64_t)stride * (uint64_t)h;
    *out_stride = stride;
    *out_bytes = bytes;
    return QWM_OK;
}

/*@
  requires \valid(out_offset);
  assigns *out_offset;
  ensures \result == QWM_OK || \result == QWM_ERR_INVAL || \result == QWM_ERR_OVERFLOW;
  ensures \result == QWM_OK ==>
      (w > 0 && h > 0 && w <= QWM_MAX_DIM && h <= QWM_MAX_DIM &&
       bpp == QWM_BPP && stride == w * bpp &&
       x < w && y < h &&
       *out_offset == (uint64_t)y * (uint64_t)stride + (uint64_t)x * (uint64_t)bpp &&
       *out_offset + (uint64_t)bpp <= (uint64_t)stride * (uint64_t)h);
*/
int qwm_geom_pixel_offset(uint32_t x,
                          uint32_t y,
                          uint32_t w,
                          uint32_t h,
                          uint32_t stride,
                          uint32_t bpp,
                          uint64_t *out_offset) {
    *out_offset = 0u;
    if (bpp != QWM_BPP || w == 0u || h == 0u) {
        return QWM_ERR_INVAL;
    }
    if (w > QWM_MAX_DIM || h > QWM_MAX_DIM) {
        return QWM_ERR_OVERFLOW;
    }
    if (stride != w * bpp) {
        return QWM_ERR_INVAL;
    }
    if (x >= w || y >= h) {
        return QWM_ERR_INVAL;
    }
    uint64_t row_off = (uint64_t)y * (uint64_t)stride;
    uint64_t col_off = (uint64_t)x * (uint64_t)bpp;
    *out_offset = row_off + col_off;
    return QWM_OK;
}

/*@
  requires \valid(out_clipped);
  requires bounds_w <= QWM_MAX_DIM && bounds_h <= QWM_MAX_DIM;
  assigns *out_clipped;
  ensures \result == QWM_OK;
  ensures out_clipped->x <= bounds_w && out_clipped->y <= bounds_h;
  ensures out_clipped->x + out_clipped->w <= bounds_w;
  ensures out_clipped->y + out_clipped->h <= bounds_h;
*/
int qwm_geom_clip_rect(qwm_rect_t rect,
                       uint32_t bounds_w,
                       uint32_t bounds_h,
                       qwm_u32_rect_t *out_clipped) {
    out_clipped->x = 0u;
    out_clipped->y = 0u;
    out_clipped->w = 0u;
    out_clipped->h = 0u;

    if (bounds_w == 0u || bounds_h == 0u || rect.w == 0u || rect.h == 0u) {
        return QWM_OK;
    }

    int64_t rx0 = (int64_t)rect.x;
    int64_t ry0 = (int64_t)rect.y;
    int64_t rx1 = rx0 + (int64_t)rect.w;
    int64_t ry1 = ry0 + (int64_t)rect.h;
    int64_t bw  = (int64_t)bounds_w;
    int64_t bh  = (int64_t)bounds_h;

    if (rx1 <= 0 || ry1 <= 0 || rx0 >= bw || ry0 >= bh) {
        return QWM_OK;
    }

    int64_t cx0 = (rx0 < 0) ? 0 : rx0;
    int64_t cy0 = (ry0 < 0) ? 0 : ry0;
    int64_t cx1 = (rx1 > bw) ? bw : rx1;
    int64_t cy1 = (ry1 > bh) ? bh : ry1;

    out_clipped->x = (uint32_t)cx0;
    out_clipped->y = (uint32_t)cy0;
    out_clipped->w = (uint32_t)(cx1 - cx0);
    out_clipped->h = (uint32_t)(cy1 - cy0);
    return QWM_OK;
}

/*@
  requires \valid(out_atlas_w) && \valid(out_atlas_h) && \valid(out_bytes);
  requires \separated(out_atlas_w, out_atlas_h, out_bytes);
  assigns *out_atlas_w, *out_atlas_h, *out_bytes;
  ensures \result == QWM_OK || \result == QWM_ERR_INVAL || \result == QWM_ERR_OVERFLOW;
  ensures \result == QWM_OK ==>
      (*out_atlas_w > 0 && *out_atlas_w <= QWM_MAX_DIM &&
       *out_atlas_h > 0 && *out_atlas_h <= QWM_MAX_DIM &&
       *out_bytes == (uint64_t)(*out_atlas_w) * (uint64_t)(*out_atlas_h) * (uint64_t)QWM_BPP);
*/
int qwm_geom_tile_layout(uint32_t count,
                         uint32_t cols,
                         uint32_t tile_w,
                         uint32_t tile_h,
                         uint32_t *out_atlas_w,
                         uint32_t *out_atlas_h,
                         uint64_t *out_bytes) {
    *out_atlas_w = 0u;
    *out_atlas_h = 0u;
    *out_bytes   = 0u;

    if (count == 0u || count > QWM_MAX_TILE_WINS ||
        cols == 0u || cols > QWM_MAX_TILE_WINS ||
        tile_w == 0u || tile_h == 0u ||
        tile_w > QWM_MAX_DIM || tile_h > QWM_MAX_DIM) {
        return QWM_ERR_INVAL;
    }

    uint32_t eff_cols = (cols > count) ? count : cols;
    uint32_t rows = (count + eff_cols - 1u) / eff_cols;

    uint64_t aw = (uint64_t)eff_cols * (uint64_t)tile_w;
    uint64_t ah = (uint64_t)rows * (uint64_t)tile_h;
    if (aw == 0u || ah == 0u || aw > (uint64_t)QWM_MAX_DIM || ah > (uint64_t)QWM_MAX_DIM) {
        return QWM_ERR_OVERFLOW;
    }

    *out_atlas_w = (uint32_t)aw;
    *out_atlas_h = (uint32_t)ah;
    *out_bytes   = aw * ah * (uint64_t)QWM_BPP;
    return QWM_OK;
}

/*@
  requires \valid(out_x) && \valid(out_y);
  requires \separated(out_x, out_y);
  assigns *out_x, *out_y;
  ensures \result == QWM_OK || \result == QWM_ERR_INVAL || \result == QWM_ERR_OVERFLOW;
  ensures \result == QWM_OK ==>
      ((uint64_t)(*out_x) + (uint64_t)tile_w <= (uint64_t)QWM_MAX_DIM &&
       (uint64_t)(*out_y) + (uint64_t)tile_h <= (uint64_t)QWM_MAX_DIM);
*/
int qwm_geom_tile_slot_pos(uint32_t index,
                           uint32_t cols,
                           uint32_t tile_w,
                           uint32_t tile_h,
                           uint32_t *out_x,
                           uint32_t *out_y) {
    *out_x = 0u;
    *out_y = 0u;
    if (index >= QWM_MAX_TILE_WINS || cols == 0u || cols > QWM_MAX_TILE_WINS ||
        tile_w == 0u || tile_h == 0u || tile_w > QWM_MAX_DIM || tile_h > QWM_MAX_DIM) {
        return QWM_ERR_INVAL;
    }
    uint32_t col = index % cols;
    uint32_t row = index / cols;
    uint64_t x = (uint64_t)col * (uint64_t)tile_w;
    uint64_t y = (uint64_t)row * (uint64_t)tile_h;
    if (x + (uint64_t)tile_w > (uint64_t)QWM_MAX_DIM ||
        y + (uint64_t)tile_h > (uint64_t)QWM_MAX_DIM) {
        return QWM_ERR_OVERFLOW;
    }
    *out_x = (uint32_t)x;
    *out_y = (uint32_t)y;
    return QWM_OK;
}

/*@
  requires count <= QWM_MAX_WINDOWS;
  requires count > 0 ==> \valid_read(wins + (0 .. count - 1));
  assigns \nothing;
*/
uint32_t qwm_geom_hit_test(const qwm_win_geom_t *wins,
                           uint32_t count,
                           int32_t px,
                           int32_t py) {
    if (wins == NULL || count == 0u) {
        return 0u;
    }
    uint32_t best_wid = 0u;
    uint32_t best_z = 0u;
    uint32_t found = 0u;
    int64_t p64x = (int64_t)px;
    int64_t p64y = (int64_t)py;

    /*@
      loop invariant 0 <= i <= count;
      loop assigns i, best_wid, best_z, found;
      loop variant count - i;
    */
    for (uint32_t i = 0u; i < count; i++) {
        if (wins[i].mapped == 0u || wins[i].w == 0u || wins[i].h == 0u || wins[i].window_id == 0u) {
            continue;
        }
        int64_t x0 = (int64_t)wins[i].x;
        int64_t y0 = (int64_t)wins[i].y;
        int64_t x1 = x0 + (int64_t)wins[i].w;
        int64_t y1 = y0 + (int64_t)wins[i].h;
        if (p64x >= x0 && p64x < x1 && p64y >= y0 && p64y < y1) {
            if (found == 0u || wins[i].z_index >= best_z) {
                best_wid = wins[i].window_id;
                best_z = wins[i].z_index;
                found = 1u;
            }
        }
    }
    return best_wid;
}
