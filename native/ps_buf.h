#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Minimal owned byte buffer for C/C++/ObjC -> Pion FFI returns.
// Layout: [ps_buf_hdr_t (16 bytes)][uint8_t data[len + 1]] (trailing NUL).
// Returned pointer points to `data[0]` so callers fill it directly; Pion reads
// its byte length via `ps_buf_len(p)` and releases it via `ps_buf_free(p)`.
typedef struct {
  uint64_t len;
  uint64_t _pad;
} ps_buf_hdr_t;

static inline size_t ps_print_len(int n, size_t capacity) {
  if (n <= 0 || !capacity) return 0;
  return (size_t)n < capacity ? (size_t)n : capacity - 1;
}

static inline uint8_t *ps_buf_alloc(size_t len) {
  if (len > SIZE_MAX - sizeof(ps_buf_hdr_t) - 1) return NULL;
  ps_buf_hdr_t *h = (ps_buf_hdr_t *)malloc(sizeof(ps_buf_hdr_t) + len + 1);
  if (!h) return NULL;
  h->len = (uint64_t)len;
  h->_pad = 0;
  uint8_t *p = (uint8_t *)(h + 1);
  p[len] = 0;
  return p;
}

static inline uint8_t *ps_buf_alloc_zero(size_t len) {
  uint8_t *p = ps_buf_alloc(len);
  if (p && len > 0) memset(p, 0, len);
  return p;
}

static inline uint8_t *ps_buf_from_bytes(const void *src, size_t len) {
  uint8_t *p = ps_buf_alloc(len);
  if (!p) return NULL;
  if (src && len > 0) memcpy(p, src, len);
  return p;
}

static inline uint8_t *ps_buf_from_cstr(const char *s) {
  if (!s) return ps_buf_alloc(0);
  return ps_buf_from_bytes(s, strlen(s));
}

static inline uint8_t *ps_buf_empty(void) {
  return ps_buf_alloc(0);
}

// Effective UTF-8 byte length of a Pion byte slice, stripping any trailing NULs.
static inline size_t ps_slice_cstr_len(const uint8_t *p, int64_t len) {
  if (!p || len <= 0) return 0;
  size_t n = (size_t)len;
  while (n > 0 && p[n - 1] == 0) n--;
  return n;
}

// Heap-allocated NUL-terminated copy of a Pion byte slice (caller frees with free()).
static inline char *ps_cstr_copy(const uint8_t *p, int64_t len) {
  size_t n = ps_slice_cstr_len(p, len);
  if (n > SIZE_MAX - 1) return NULL;
  char *out = (char *)malloc(n + 1);
  if (!out) return NULL;
  if (n > 0) memcpy(out, p, n);
  out[n] = '\0';
  return out;
}

#ifdef __cplusplus
extern "C" {
#endif

int64_t ps_buf_len(const void *p);
void ps_buf_free(void *p);

#ifdef __cplusplus
}
#endif
