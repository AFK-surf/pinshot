#pragma once
#include <math.h>
#include <stdint.h>

#define REC_CLICK_MAX 8
#define REC_CLICK_RING_MS 380

typedef struct {
  float radius;
  float stroke_w;
  float halo_w;
  float rim_w;
  float alpha;
  float halo_alpha;
  float rim_alpha;
  float dot_radius;
  float dot_alpha;
  uint32_t rgb;
} RecClickRingFrame;

static inline float rec_click_clampf(float v, float lo, float hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

static inline uint32_t rec_click_ring_color(int button) {
  if (button == 2) return 0xF59E0Bu;
  if (button == 1) return 0x10B981u;
  return 0x3B96FFu;
}

static inline float rec_click_ring_reach(float dpi_scale) {
  float s = rec_click_clampf(dpi_scale, 1.0f, 3.0f);
  return ceilf(34.0f * s);
}

static inline int rec_click_ring_eval(float t, float dpi_scale, int button, RecClickRingFrame *out) {
  if (!out) return 0;
  if (t < 0.0f || t >= 1.0f) {
    RecClickRingFrame empty = {0};
    *out = empty;
    return 0;
  }
  float s = rec_click_clampf(dpi_scale, 1.0f, 3.0f);
  float omt = 1.0f - t;
  float ease = 1.0f - omt * omt * omt;
  float fi = t < 0.07f ? (t / 0.07f) : 1.0f;
  fi = fi * fi * (3.0f - 2.0f * fi);
  float a = fi * powf(omt, 1.55f);
  float sw = (2.6f - 1.35f * ease) * s;

  out->radius = (6.0f + 21.0f * ease) * s;
  out->stroke_w = sw;
  out->halo_w = sw + 2.0f * s;
  out->rim_w = sw + 0.95f * s;
  out->alpha = a * 0.95f;
  out->halo_alpha = a * 0.14f;
  out->rim_alpha = a * 0.50f;
  if (t < 0.32f) {
    float u = t / 0.32f;
    float du = 1.0f - u;
    out->dot_radius = (3.4f - 1.4f * u) * s;
    out->dot_alpha = du * du * 0.80f;
  } else {
    out->dot_radius = 0.0f;
    out->dot_alpha = 0.0f;
  }
  out->rgb = rec_click_ring_color(button);
  return 1;
}
