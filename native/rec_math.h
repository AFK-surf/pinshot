#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>

static inline double rec_min(double a, double b) { return a < b ? a : b; }
static inline double rec_max(double a, double b) { return a > b ? a : b; }

static inline void compute_scaled_dims(int sw, int sh, int param, int *ow, int *oh) {
  *ow = sw;
  *oh = sh;
  if (param > 0 && param < 100) {
    double k = param / 100.0;
    *ow = rec_max(16, rec_min(sw, ((int)(sw * k + 0.5)) & ~1));
    *oh = rec_max(16, rec_min(sh, ((int)(sh * k + 0.5)) & ~1));
  } else if (param > 100 && (sw > param || sh > param)) {
    double k = (double)param / (sw > sh ? sw : sh);
    *ow = rec_max(16, ((int)(sw * k + 0.5)) & ~1);
    *oh = rec_max(16, ((int)(sh * k + 0.5)) & ~1);
  }
}

static inline int rec_snap_even(double v, int minSz, int hi) {
  int raw = (int)llround(v);
  int ev = (raw + 1) & ~1;
  if (ev > hi) ev = hi & ~1;
  if (ev < minSz) ev = minSz;
  return ev;
}

static inline int rec_resize_aspect(int hx, int hy, int rx, int ry, int rw, int rh, int dx, int dy, int arw, int arh,
                                   int ml, int mt, int mr, int mb, int minSz, int *nx, int *ny, int *nw, int *nh) {
  double rwf = (double)arw, rhf = (double)arh;
  if (hx != 0 && hy != 0) {
    int ax = hx < 0 ? (rx + rw) : rx;
    int ay = hy < 0 ? (ry + rh) : ry;
    int px = hx < 0 ? (rx + dx) : (rx + rw + dx);
    int py = hy < 0 ? (ry + dy) : (ry + rh + dy);
    int sx = hx > 0 ? (px - ax) : (ax - px);
    int sy = hy > 0 ? (py - ay) : (ay - py);
    int maxW = (hx > 0 ? (mr - ax) : (ax - ml)) & ~1;
    int maxH = (hy > 0 ? (mb - ay) : (ay - mt)) & ~1;
    if (maxW < minSz || maxH < minSz) return 0;
    double maxT = rec_min((double)maxW / rwf, (double)maxH / rhf);
    double minT = rec_max((double)minSz / rwf, (double)minSz / rhf);
    if (minT > maxT) return 0;
    double wantT = rec_max(rec_max(0.0, (double)sx) / rwf, rec_max(0.0, (double)sy) / rhf);
    double t = rec_max(minT, rec_min(maxT, wantT));
    int w = rec_snap_even(t * rwf, minSz, maxW);
    int h = rec_snap_even((double)w * rhf / rwf, minSz, maxH);
    if (h == maxH) w = rec_snap_even((double)h * rwf / rhf, minSz, maxW);
    int x = hx < 0 ? (ax - w) : ax;
    int y = hy < 0 ? (ay - h) : ay;
    *nx = x, *ny = y, *nw = w, *nh = h;
    return w >= minSz && h >= minSz && x >= ml && y >= mt && x + w <= mr && y + h <= mb;
  }
  if (hx != 0) {
    int ax = hx < 0 ? (rx + rw) : rx;
    double cy = (double)ry + (double)rh * 0.5;
    int px = hx < 0 ? (rx + dx) : (rx + rw + dx);
    int sx = hx > 0 ? (px - ax) : (ax - px);
    int maxWEdge = (hx > 0 ? (mr - ax) : (ax - ml)) & ~1;
    int maxHAll = (mb - mt) & ~1;
    double maxW = rec_min((double)maxWEdge, (double)maxHAll * rwf / rhf);
    double minW = rec_max((double)minSz, (double)minSz * rwf / rhf);
    if (maxW < minW) return 0;
    double wf = rec_max(minW, rec_min(maxW, (double)sx));
    int w = rec_snap_even(wf, minSz, maxWEdge);
    int h = rec_snap_even((double)w * rhf / rwf, minSz, maxHAll);
    if (h == maxHAll) w = rec_snap_even((double)h * rwf / rhf, minSz, maxWEdge);
    int x = hx < 0 ? (ax - w) : ax;
    int y = (int)llround(cy - (double)h * 0.5);
    if (y < mt) y = mt;
    if (y + h > mb) y = mb - h;
    *nx = x, *ny = y, *nw = w, *nh = h;
    return w >= minSz && h >= minSz && x >= ml && y >= mt && x + w <= mr && y + h <= mb;
  }
  if (hy != 0) {
    int ay = hy < 0 ? (ry + rh) : ry;
    double cx = (double)rx + (double)rw * 0.5;
    int py = hy < 0 ? (ry + dy) : (ry + rh + dy);
    int sy = hy > 0 ? (py - ay) : (ay - py);
    int maxHEdge = (hy > 0 ? (mb - ay) : (ay - mt)) & ~1;
    int maxWAll = (mr - ml) & ~1;
    double maxH = rec_min((double)maxHEdge, (double)maxWAll * rhf / rwf);
    double minH = rec_max((double)minSz, (double)minSz * rhf / rwf);
    if (maxH < minH) return 0;
    double hf = rec_max(minH, rec_min(maxH, (double)sy));
    int h = rec_snap_even(hf, minSz, maxHEdge);
    int w = rec_snap_even((double)h * rwf / rhf, minSz, maxWAll);
    if (w == maxWAll) h = rec_snap_even((double)w * rhf / rwf, minSz, maxHEdge);
    int y = hy < 0 ? (ay - h) : ay;
    int x = (int)llround(cx - (double)w * 0.5);
    if (x < ml) x = ml;
    if (x + w > mr) x = mr - w;
    *nx = x, *ny = y, *nw = w, *nh = h;
    return w >= minSz && h >= minSz && x >= ml && y >= mt && x + w <= mr && y + h <= mb;
  }
  return 0;
}

static inline void rec_bmp_header(uint8_t h[54], int32_t w, int32_t hh) {
  memset(h, 0, 54);
  uint32_t img = (uint32_t)((size_t)w * (size_t)hh * 4);
  uint32_t size = 54u + img, off = 54u, hsize = 40u;
  int32_t neg_h = -hh;
  uint16_t planes = 1, bits = 32;
  h[0] = 'B';
  h[1] = 'M';
  memcpy(h + 2, &size, 4);
  memcpy(h + 10, &off, 4);
  memcpy(h + 14, &hsize, 4);
  memcpy(h + 18, &w, 4);
  memcpy(h + 22, &neg_h, 4);
  memcpy(h + 26, &planes, 2);
  memcpy(h + 28, &bits, 2);
}

// Capture writes biSizeImage; recording previews leave it zero for BI_RGB.
static inline void ps_bmp_header(uint8_t h[54], int32_t w, int32_t hh) {
  rec_bmp_header(h, w, hh);
  uint32_t img = (uint32_t)((size_t)w * (size_t)hh * 4);
  memcpy(h + 34, &img, 4);
}

/* Pack a strided NV12 surface (Y plane followed by interleaved UV plane at dec_h * src_pitch)
 * into a tight dst_w * dst_h * 3 / 2 buffer (even dimensions).
 * If buf_len > 0, verifies every read byte lies within [0, buf_len).
 * Returns 1 on success, 0 on invalid arguments or truncated buffer.
 */
static inline int rec_pack_nv12(const uint8_t *src, size_t src_pitch, int dec_w, int dec_h,
                                size_t buf_len, int dst_w, int dst_h, uint8_t *dst) {
  if (!src || !dst || dst_w <= 0 || dst_h <= 0 || (dst_w & 1) || (dst_h & 1)) return 0;
  if (dec_w <= 0 || dec_h <= 0 || dec_h > 32768 || src_pitch > 1048576 || src_pitch < (size_t)dec_w) return 0;
  int copy_w = dst_w < dec_w ? dst_w : dec_w;
  int copy_h = dst_h < dec_h ? dst_h : dec_h;
  copy_w &= ~1;
  copy_h &= ~1;
  if (copy_w <= 0 || copy_h <= 0) return 0;
  size_t uv_off = (size_t)dec_h * src_pitch;
  size_t uv_rows = (size_t)(copy_h / 2);
  if (buf_len > 0) {
    size_t need = uv_off + (uv_rows - 1) * src_pitch + (size_t)copy_w;
    if (need > buf_len) return 0;
  }
  size_t y_size = (size_t)dst_w * (size_t)dst_h;
  if (copy_w < dst_w || copy_h < dst_h) {
    memset(dst, 16, y_size);
    memset(dst + y_size, 128, y_size / 2);
  }
  for (int y = 0; y < copy_h; y++) {
    memcpy(dst + (size_t)y * (size_t)dst_w, src + (size_t)y * src_pitch, (size_t)copy_w);
  }
  const uint8_t *src_uv = src + uv_off;
  uint8_t *dst_uv = dst + y_size;
  for (int y = 0; y < copy_h / 2; y++) {
    memcpy(dst_uv + (size_t)y * (size_t)dst_w, src_uv + (size_t)y * src_pitch, (size_t)copy_w);
  }
  return 1;
}

/* Nearest-neighbor scale of tight NV12 (sw x sh) into tight NV12 (ow x oh), even dimensions. */
static inline int rec_scale_nv12(const uint8_t *src, int sw, int sh, uint8_t *dst, int ow, int oh) {
  if (!src || !dst || sw <= 0 || sh <= 0 || ow <= 0 || oh <= 0) return 0;
  if ((sw & 1) || (sh & 1) || (ow & 1) || (oh & 1)) return 0;
  size_t sy_sz = (size_t)sw * (size_t)sh;
  size_t dy_sz = (size_t)ow * (size_t)oh;
  for (int y = 0; y < oh; y++) {
    int sy = (int)(((int64_t)y * sh) / oh);
    const uint8_t *sr = src + (size_t)sy * (size_t)sw;
    uint8_t *dr = dst + (size_t)y * (size_t)ow;
    for (int x = 0; x < ow; x++) {
      int sx = (int)(((int64_t)x * sw) / ow);
      dr[x] = sr[sx];
    }
  }
  const uint8_t *suv = src + sy_sz;
  uint8_t *duv = dst + dy_sz;
  int sw2 = sw / 2, sh2 = sh / 2, ow2 = ow / 2, oh2 = oh / 2;
  for (int y = 0; y < oh2; y++) {
    int sy = (int)(((int64_t)y * sh2) / oh2);
    const uint8_t *sr = suv + (size_t)sy * (size_t)sw;
    uint8_t *dr = duv + (size_t)y * (size_t)ow;
    for (int x = 0; x < ow2; x++) {
      int sx = (int)(((int64_t)x * sw2) / ow2);
      dr[(size_t)x * 2 + 0] = sr[(size_t)sx * 2 + 0];
      dr[(size_t)x * 2 + 1] = sr[(size_t)sx * 2 + 1];
    }
  }
  return 1;
}
