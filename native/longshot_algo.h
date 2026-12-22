#ifndef PINSHOT_LONGSHOT_ALGO_H
#define PINSHOT_LONGSHOT_ALGO_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define LS_MOST_ROWS 30000
#define LS_LEAST_OVERLAP 24
#define LS_PROF_W 64

typedef int (*LongCommitFn)(void *ctx, int lo, int hi);
typedef void (*LongDumpFn)(void *ctx, const char *what, int a, int b, int c, int d);

typedef struct {
  int w, h;
  int hw;
  int strips;
  uint8_t *base;
  int first;
  uint8_t *out;
  int out_h;
  int head_h;
  int foot_h;
  int grew_top;
  int at;
  uint8_t *ref;
  uint64_t *ref_hash;
  uint8_t *ref_flat;
  uint8_t *now;
  uint64_t *now_hash;
  uint8_t *now_flat;
  uint8_t *ref_prof;
  uint8_t *now_prof;
  int ref_prof_ok;
  int now_prof_ok;
  int pictures;
  int lost;
  int full;
  int last_dir;
  int pending_top;
  LongCommitFn commit_fn;
  LongDumpFn dump_fn;
  void *cb_ctx;
} LongCore;

static inline void ls_out_at(LongCore *c, int first) {
  c->first = first;
  c->out = c->base + (size_t)first * (size_t)c->w * 4;
}

static inline int ls_work_alloc(LongCore *c) {
  if (c->ref) return 1;
  size_t frame = (size_t)c->w * (size_t)c->h * 4;
  size_t rows = (size_t)c->strips * (size_t)c->h;
  c->ref = (uint8_t *)malloc(frame);
  c->now = (uint8_t *)malloc(frame);
  c->ref_hash = (uint64_t *)malloc(rows * sizeof(uint64_t));
  c->now_hash = (uint64_t *)malloc(rows * sizeof(uint64_t));
  c->ref_flat = (uint8_t *)malloc(rows);
  c->now_flat = (uint8_t *)malloc(rows);
  c->ref_prof = (uint8_t *)malloc((size_t)c->h * LS_PROF_W);
  c->now_prof = (uint8_t *)malloc((size_t)c->h * LS_PROF_W);
  c->ref_prof_ok = 0;
  c->now_prof_ok = 0;
  return c->ref && c->now && c->ref_hash && c->now_hash && c->ref_flat && c->now_flat && c->ref_prof && c->now_prof;
}

static inline void ls_work_free(LongCore *c) {
  free(c->ref);
  free(c->now);
  free(c->ref_hash);
  free(c->now_hash);
  free(c->ref_flat);
  free(c->now_flat);
  free(c->ref_prof);
  free(c->now_prof);
  c->ref = c->now = c->ref_flat = c->now_flat = c->ref_prof = c->now_prof = NULL;
  c->ref_hash = c->now_hash = NULL;
  c->ref_prof_ok = c->now_prof_ok = 0;
}

static inline void ls_reset_state(LongCore *c) {
  ls_out_at(c, LS_MOST_ROWS);
  c->out_h = 0;
  c->head_h = 0;
  c->foot_h = 0;
  c->grew_top = 0;
  c->at = 0;
  c->pictures = 0;
  c->lost = 0;
  c->full = 0;
  c->last_dir = 0;
  c->pending_top = 0;
  c->ref_prof_ok = 0;
  c->now_prof_ok = 0;
}

int ls_compute_hw(int w, int gutter);
int ls_compute_strips(int hw);
int ls_step(LongCore *core);
int ls_preview_dims(const LongCore *core, int box_w, int box_h, int from_row,
                    int *out_from, int *out_src_h, int *out_pw, int *out_ph);
void ls_preview_render(const LongCore *core, int from, int src_h, int pw, int ph, uint8_t *dst);

#endif
