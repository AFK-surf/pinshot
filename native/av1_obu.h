#pragma once
#include <stddef.h>
#include <stdint.h>

static inline bool av1_obu(const uint8_t *data, size_t size, size_t p, int &type, size_t &payload, size_t &len) {
  if (p >= size) return false;
  uint8_t hdr = data[p];
  type = (hdr >> 3) & 15;
  payload = p + 1 + ((hdr >> 2) & 1);
  if (payload > size) return false;
  len = 0;
  if (hdr & 2) {
    for (int i = 0; payload < size && i < 8; i++) {
      uint8_t x = data[payload++];
      len |= (size_t)(x & 0x7Fu) << (7 * i);
      if (!(x & 0x80u)) break;
    }
  } else {
    len = size - payload;
  }
  return len <= size - payload;
}
