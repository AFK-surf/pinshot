#pragma once
#include <math.h>
#include <stdint.h>
#include <stddef.h>

#define REC_CLICK_MAX 8
#define REC_CLICK_DUR_S 0.54f

typedef struct {
  float x;
  float y;
  float age_s;
  int button;
} RecClickEvent;

static inline float rec_click_clampf(float v, float lo, float hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

static inline int rec_click_reach_px(float dpi_scale) {
  float s = rec_click_clampf(dpi_scale, 0.5f, 4.0f);
  return (int)ceilf(96.0f * s);
}

static inline int rec_click_dirty_rect(const RecClickEvent *ev, int n, float dpi_scale, int rw, int rh,
                                       int *dx0, int *dy0, int *dx1, int *dy1) {
  if (!ev || n <= 0 || rw <= 0 || rh <= 0) return 0;
  int reach = rec_click_reach_px(dpi_scale);
  int x0 = rw, y0 = rh, x1 = 0, y1 = 0;
  int any = 0;
  for (int i = 0; i < n && i < REC_CLICK_MAX; i++) {
    if (ev[i].age_s < 0.0f || ev[i].age_s >= REC_CLICK_DUR_S) continue;
    int lx = (int)floorf(ev[i].x) - reach;
    int ly = (int)floorf(ev[i].y) - reach;
    int rx = (int)ceilf(ev[i].x) + reach;
    int ry = (int)ceilf(ev[i].y) + reach;
    if (lx < x0) x0 = lx;
    if (ly < y0) y0 = ly;
    if (rx > x1) x1 = rx;
    if (ry > y1) y1 = ry;
    any = 1;
  }
  if (!any) return 0;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 > rw) x1 = rw;
  if (y1 > rh) y1 = rh;
  x0 &= ~1;
  y0 &= ~1;
  x1 = (x1 + 1) & ~1;
  y1 = (y1 + 1) & ~1;
  if (x1 > rw) x1 = rw;
  if (y1 > rh) y1 = rh;
  if (x1 <= x0 || y1 <= y0) return 0;
  *dx0 = x0;
  *dy0 = y0;
  *dx1 = x1;
  *dy1 = y1;
  return 1;
}

static inline void rec_click_eval_wave(float px, float py, const RecClickEvent *ev, int n, float s,
                                       float *out_dx, float *out_dy, float *out_spec, float *out_trough,
                                       float *out_warm, float *out_cool) {
  float dx = 0.0f, dy = 0.0f, spec = 0.0f, trough = 0.0f, warm = 0.0f, cool = 0.0f;
  for (int i = 0; i < n && i < REC_CLICK_MAX; i++) {
    float t = ev[i].age_s / REC_CLICK_DUR_S;
    if (t < 0.0f || t >= 1.0f) continue;
    float omt = 1.0f - t;
    float ease = 1.0f - omt * omt * omt;
    float fi = t < 0.05f ? (t / 0.05f) : 1.0f;
    fi = fi * fi * (3.0f - 2.0f * fi);
    float env = omt * omt * fi;
    float vx = px - ev[i].x;
    float vy = py - ev[i].y;
    float d = sqrtf(vx * vx + vy * vy);
    float inv_d = d > 0.001f ? (1.0f / d) : 0.0f;
    float dirx = vx * inv_d;
    float diry = vy * inv_d;
    float R = (5.0f + 50.0f * ease) * s;
    float W = (9.5f + 6.5f * ease) * s;
    float sd = (d - R) / W;
    float crest = expf(-sd * sd * 2.6f);
    float w1 = -sd * crest * env;
    float R2 = R * 0.58f;
    float sd2 = (d - R2) / (W * 0.72f);
    float crest2 = expf(-sd2 * sd2 * 3.0f);
    float w2 = -sd2 * crest2 * env * (ev[i].button == 2 ? 0.62f : 0.28f);
    float wt = w1 + w2;
    dx += dirx * wt * 15.0f * s;
    dy += diry * wt * 15.0f * s;
    float lit = dirx * (-0.62f) + diry * (-0.78f);
    float pos_lit = lit > 0.0f ? lit : 0.0f;
    float neg_lit = lit < 0.0f ? -lit : 0.0f;
    spec += (crest + crest2 * 0.55f) * env * (0.20f + 0.34f * pos_lit);
    trough += (crest + crest2 * 0.40f) * env * (0.12f + 0.16f * neg_lit);
    if (ev[i].button == 2) warm += (crest + crest2) * env;
    else if (ev[i].button == 1) cool += (crest + crest2) * env;
  }
  *out_dx = dx;
  *out_dy = dy;
  *out_spec = spec;
  *out_trough = trough;
  *out_warm = warm;
  *out_cool = cool;
}

static inline float rec_click_sample_u8(const uint8_t *base, int pitch, int stride, int ch,
                                        float fx, float fy, int rw, int rh) {
  float cx = rec_click_clampf(fx, 0.0f, (float)(rw - 1));
  float cy = rec_click_clampf(fy, 0.0f, (float)(rh - 1));
  int x0 = (int)cx;
  int y0 = (int)cy;
  int x1 = x0 + 1 < rw ? x0 + 1 : x0;
  int y1 = y0 + 1 < rh ? y0 + 1 : y0;
  float tx = cx - (float)x0;
  float ty = cy - (float)y0;
  const uint8_t *r0 = base + (size_t)y0 * (size_t)pitch;
  const uint8_t *r1 = base + (size_t)y1 * (size_t)pitch;
  float v00 = (float)r0[x0 * stride + ch];
  float v10 = (float)r0[x1 * stride + ch];
  float v01 = (float)r1[x0 * stride + ch];
  float v11 = (float)r1[x1 * stride + ch];
  float top = v00 + (v10 - v00) * tx;
  float bot = v01 + (v11 - v01) * tx;
  return (top + (bot - top) * ty) * (1.0f / 255.0f);
}

static inline int rec_click_apply_rgba_cpu(const uint8_t *src, uint8_t *dst, int pitch, int rw, int rh,
                                           int is_bgra, const RecClickEvent *ev, int n, float dpi_scale) {
  int dx0 = 0, dy0 = 0, dx1 = 0, dy1 = 0;
  if (!src || !dst || !rec_click_dirty_rect(ev, n, dpi_scale, rw, rh, &dx0, &dy0, &dx1, &dy1)) return 0;
  float s = rec_click_clampf(dpi_scale, 0.5f, 4.0f);
  int cr = is_bgra ? 2 : 0;
  int cg = 1;
  int cb = is_bgra ? 0 : 2;
  for (int y = dy0; y < dy1; y++) {
    uint8_t *out_row = dst + (size_t)y * (size_t)pitch;
    for (int x = dx0; x < dx1; x++) {
      float dx, dy, spec, trough, warm, cool;
      rec_click_eval_wave((float)x + 0.5f, (float)y + 0.5f, ev, n, s, &dx, &dy, &spec, &trough, &warm, &cool);
      if (spec < 1e-4f && trough < 1e-4f && fabsf(dx) < 1e-3f && fabsf(dy) < 1e-3f) continue;
      float fx = (float)x + dx;
      float fy = (float)y + dy;
      float r = rec_click_sample_u8(src, pitch, 4, cr, fx + dx * 0.28f, fy + dy * 0.28f, rw, rh);
      float g = rec_click_sample_u8(src, pitch, 4, cg, fx, fy, rw, rh);
      float b = rec_click_sample_u8(src, pitch, 4, cb, fx - dx * 0.28f, fy - dy * 0.28f, rw, rh);
      float bg_l = r * 0.299f + g * 0.587f + b * 0.114f;
      float w_mix = rec_click_clampf(warm * 1.4f, 0.0f, 1.0f);
      float c_mix = rec_click_clampf(cool * 1.4f, 0.0f, 1.0f);
      float tr = 0.92f + (1.00f - 0.92f) * w_mix + (0.76f - 0.92f) * c_mix * (1.0f - w_mix);
      float tg = 0.97f + (0.80f - 0.97f) * w_mix + (1.00f - 0.97f) * c_mix * (1.0f - w_mix);
      float tb = 1.00f + (0.42f - 1.00f) * w_mix + (0.88f - 1.00f) * c_mix * (1.0f - w_mix);
      float sp_k = 0.75f + (0.32f - 0.75f) * bg_l;
      float tr_k = 0.25f + (0.85f - 0.25f) * bg_l;
      r = rec_click_clampf(r + tr * spec * sp_k - 0.18f * trough * tr_k, 0.0f, 1.0f);
      g = rec_click_clampf(g + tg * spec * sp_k - 0.22f * trough * tr_k, 0.0f, 1.0f);
      b = rec_click_clampf(b + tb * spec * sp_k - 0.30f * trough * tr_k, 0.0f, 1.0f);
      out_row[x * 4 + cr] = (uint8_t)(r * 255.0f + 0.5f);
      out_row[x * 4 + cg] = (uint8_t)(g * 255.0f + 0.5f);
      out_row[x * 4 + cb] = (uint8_t)(b * 255.0f + 0.5f);
      out_row[x * 4 + 3] = 255;
    }
  }
  return 1;
}

static inline int rec_click_apply_nv12_cpu(const uint8_t *src_y, size_t src_y_pitch,
                                           const uint8_t *src_uv, size_t src_uv_pitch,
                                           uint8_t *dst_y, size_t dst_y_pitch,
                                           uint8_t *dst_uv, size_t dst_uv_pitch,
                                           int rw, int rh, const RecClickEvent *ev, int n, float dpi_scale) {
  int dx0 = 0, dy0 = 0, dx1 = 0, dy1 = 0;
  if (!src_y || !src_uv || !dst_y || !dst_uv || !rec_click_dirty_rect(ev, n, dpi_scale, rw, rh, &dx0, &dy0, &dx1, &dy1))
    return 0;
  float s = rec_click_clampf(dpi_scale, 0.5f, 4.0f);
  for (int y = dy0; y < dy1; y++) {
    uint8_t *dy_row = dst_y + (size_t)y * dst_y_pitch;
    for (int x = dx0; x < dx1; x++) {
      float dx, dy, spec, trough, warm, cool;
      rec_click_eval_wave((float)x + 0.5f, (float)y + 0.5f, ev, n, s, &dx, &dy, &spec, &trough, &warm, &cool);
      if (spec < 1e-4f && trough < 1e-4f && fabsf(dx) < 1e-3f && fabsf(dy) < 1e-3f) continue;
      float sy = rec_click_sample_u8(src_y, (int)src_y_pitch, 1, 0, (float)x + dx, (float)y + dy, rw, rh) * 255.0f;
      float bg_l = rec_click_clampf((sy - 16.0f) * (1.0f / 219.0f), 0.0f, 1.0f);
      float sp_k = 0.75f + (0.32f - 0.75f) * bg_l;
      float tr_k = 0.25f + (0.85f - 0.25f) * bg_l;
      float out_l = rec_click_clampf(bg_l + 0.96f * spec * sp_k - 0.22f * trough * tr_k, 0.0f, 1.0f);
      dy_row[x] = (uint8_t)(16.0f + out_l * 219.0f + 0.5f);
    }
  }
  int cw = rw / 2, ch = rh / 2;
  int ux0 = dx0 / 2, uy0 = dy0 / 2, ux1 = dx1 / 2, uy1 = dy1 / 2;
  for (int uy = uy0; uy < uy1; uy++) {
    uint8_t *duv_row = dst_uv + (size_t)uy * dst_uv_pitch;
    for (int ux = ux0; ux < ux1; ux++) {
      float dx, dy, spec, trough, warm, cool;
      rec_click_eval_wave((float)(ux * 2) + 1.0f, (float)(uy * 2) + 1.0f, ev, n, s,
                          &dx, &dy, &spec, &trough, &warm, &cool);
      if (spec < 1e-4f && trough < 1e-4f && fabsf(dx) < 1e-3f && fabsf(dy) < 1e-3f) continue;
      // Shifting Cr outward (+28%) and Cb inward (-28%) preserves prism dispersion natively in NV12.
      float u = rec_click_sample_u8(src_uv, (int)src_uv_pitch, 2, 0,
                                    (float)ux + dx * 0.36f, (float)uy + dy * 0.36f, cw, ch) * 255.0f;
      float v = rec_click_sample_u8(src_uv, (int)src_uv_pitch, 2, 1,
                                    (float)ux + dx * 0.64f, (float)uy + dy * 0.64f, cw, ch) * 255.0f;
      float w_mix = rec_click_clampf(warm * 1.4f, 0.0f, 1.0f);
      float c_mix = rec_click_clampf(cool * 1.4f, 0.0f, 1.0f);
      u = rec_click_clampf(u + (4.0f - 44.0f * w_mix) * spec, 16.0f, 240.0f);
      v = rec_click_clampf(v + (-2.0f + 28.0f * w_mix - 18.0f * c_mix * (1.0f - w_mix)) * spec, 16.0f, 240.0f);
      duv_row[ux * 2 + 0] = (uint8_t)(u + 0.5f);
      duv_row[ux * 2 + 1] = (uint8_t)(v + 0.5f);
    }
  }
  return 1;
}
