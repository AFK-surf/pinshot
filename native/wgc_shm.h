#pragma once
#include <stdint.h>

typedef struct {
  int32_t ok;
  int32_t w, h, pitch;
  double take_ms;
  double white;
  int32_t said_half;
  int32_t need_first;
} WgcShmHeader;

typedef struct {
  int32_t cmd;  // 1 = capture, 2 = trim
  int32_t ok;
  int32_t x, y, w, h;
  int32_t hdr_mode;
  float hdr_white;
  int32_t pitch;
  double take_ms;
  double white;
  int32_t said_half;
  int32_t fresh;
  int32_t need_recycle;
  double age_s;
  uint8_t bmp_pad[64];
} WgcWarmHeader;
