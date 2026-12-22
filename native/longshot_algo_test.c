// Included by longshot_pion_test.c and run by pionc test.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "longshot_algo.h"

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#include <sanitizer/asan_interface.h>
#define POISON(p, n) ASAN_POISON_MEMORY_REGION((p), (n))
#define UNPOISON(p, n) ASAN_UNPOISON_MEMORY_REGION((p), (n))
#endif
#endif
#ifndef POISON
#define POISON(p, n) ((void)(p), (void)(n))
#define UNPOISON(p, n) ((void)(p), (void)(n))
#endif

#define MAXW 256
#define FAIL(...)                                                                      \
  do {                                                                                 \
    fprintf(stderr, "FAIL case %d (seed %llu) line %d: ", case_no, (unsigned long long)case_seed, __LINE__); \
    fprintf(stderr, __VA_ARGS__);                                                      \
    fprintf(stderr, "\n");                                                             \
    failures++;                                                                        \
    if (failures > 40) exit(1);                                                        \
    return 0;                                                                          \
  } while (0)

static uint64_t rs = 88172645463325252ULL;
static uint64_t rnd64(void) {
  rs ^= rs >> 12;
  rs ^= rs << 25;
  rs ^= rs >> 27;
  return rs * 2685821657736338717ULL;
}
static int rndi(int lo, int hi) { return hi <= lo ? lo : lo + (int)(rnd64() % (uint64_t)(hi - lo + 1)); }

static int case_no;
static uint64_t case_seed;
static int failures;
static int shrink_on_commit_fail;
static int determinism_runs;
static uint64_t preview_digest;
static uint8_t *canvas;
static size_t canvas_len;

enum { T_NOISE, T_DOC, T_FLAT, T_STRIPES, T_SPARSE, T_RANDOM_FRAMES };
static const char *tex_name[] = {"noise", "doc", "flat", "stripes", "sparse", "random"};

typedef struct {
  int w, h, hd, ft, gutter, hw, H, tex, scrollbar, flat_header;
  int dyn_chrome, dyn_box, hd_cur, ft_cur;
  int fade;
  uint32_t *world, *hdr, *ftr;
} Scene;

typedef struct {
  int mode;
  int lo, hi, w;
  int fail_after, calls;
} Commit;

static int commit_cb(void *ctx, int lo, int hi) {
  Commit *cm = (Commit *)ctx;
  if (lo < 0 || hi > LS_MOST_ROWS * 2 || hi - lo > LS_MOST_ROWS) return 0;
  size_t row = (size_t)cm->w * 4;
  if (cm->mode == 2) {
    UNPOISON(canvas + (size_t)lo * row, (size_t)(hi - lo) * row);
    return 1;
  }
  if (cm->hi > cm->lo && lo >= cm->lo && hi <= cm->hi) return 1;
  cm->calls++;
  if (cm->fail_after >= 0 && cm->calls > cm->fail_after) return 0;
  int nlo = cm->hi > cm->lo && cm->lo < lo ? cm->lo : lo - 1024;
  int nhi = cm->hi > cm->lo && cm->hi > hi ? cm->hi : hi + 1024;
  if (nlo < 0) nlo = 0;
  if (nhi > LS_MOST_ROWS * 2) nhi = LS_MOST_ROWS * 2;
  UNPOISON(canvas + (size_t)nlo * row, (size_t)(nhi - nlo) * row);
  cm->lo = nlo;
  cm->hi = nhi;
  return 1;
}

static uint32_t px_noise(void) { return (uint32_t)(rnd64() & 0xFFFFFFu) | 0xFF000000u; }

static void fill_world(Scene *s) {
  int w = s->w;
  uint32_t flat = 0xFF000000u | (uint32_t)(rnd64() & 0xFFFFFF);
  int period = rndi(2, 20);
  uint32_t *pat = (uint32_t *)malloc((size_t)period * w * 4);
  for (int i = 0; i < period * w; i++) pat[i] = px_noise();
  int y = 0;
  while (y < s->H) {
    uint32_t *r = s->world + (size_t)y * w;
    switch (s->tex) {
      case T_NOISE:
      case T_RANDOM_FRAMES:
        for (int x = 0; x < w; x++) r[x] = px_noise();
        y++;
        break;
      case T_FLAT:
        for (int x = 0; x < w; x++) r[x] = flat;
        y++;
        break;
      case T_STRIPES:
        memcpy(r, pat + (size_t)(y % period) * w, (size_t)w * 4);
        y++;
        break;
      case T_SPARSE:
        for (int x = 0; x < w; x++) r[x] = 0xFFFFFFFFu;
        if (rndi(0, 39) == 0)
          for (int x = 0; x < w; x++) r[x] = px_noise();
        y++;
        break;
      case T_DOC: {
        int gap = rndi(4, 30), lines = rndi(6, 14);
        for (int k = 0; k < gap && y < s->H; k++, y++)
          for (int x = 0; x < w; x++) s->world[(size_t)y * w + x] = 0xFFFFFFFFu;
        for (int k = 0; k < lines && y < s->H; k++, y++) {
          uint32_t *q = s->world + (size_t)y * w;
          for (int x = 0; x < w; x++) q[x] = rndi(0, 3) == 0 ? 0xFF000000u | (uint32_t)(rnd64() & 0x3F3F3F) : 0xFFFFFFFFu;
        }
        break;
      }
    }
  }
  free(pat);
  uint32_t hc = 0xFF000000u | (uint32_t)(rnd64() & 0xFFFFFF);
  for (int i = 0; i < s->hd * w; i++) s->hdr[i] = s->flat_header ? hc : px_noise();
  for (int i = 0; i < s->ft * w; i++) s->ftr[i] = px_noise();
}

static void frame_at(const Scene *s, int y, uint8_t *dst) {
  uint32_t *d = (uint32_t *)dst;
  int w = s->w, h = s->h;
  if (s->tex == T_RANDOM_FRAMES) {
    for (int i = 0; i < w * h; i++) d[i] = px_noise();
    return;
  }
  int hd = s->dyn_chrome ? s->hd_cur : s->hd, ft = s->dyn_chrome ? s->ft_cur : s->ft;
  for (int r = 0; r < h; r++) {
    const uint32_t *src;
    if (r < hd)
      src = s->hdr + (size_t)r * w;
    else if (r >= h - ft)
      src = s->ftr + (size_t)(r - (h - ft)) * w;
    else {
      int wy = y + r - hd;
      src = s->world + (size_t)(wy < 0 ? 0 : wy >= s->H ? s->H - 1 : wy) * w;
    }
    memcpy(d + (size_t)r * w, src, (size_t)w * 4);
  }
  for (int i = 0; i < s->fade; i++) {
    for (int x = 0; x < w; x++) {
      if (y > 0) d[(size_t)(hd + i) * w + x] |= 0x808080u;
      if (y + h - hd - ft < s->H) d[(size_t)(h - ft - 1 - i) * w + x] |= 0x808080u;
    }
  }
  if (s->dyn_box) {
    int bx0 = w / 4, bx1 = w / 2, by0 = h / 3, by1 = h / 3 + h / 4;
    for (int r = by0; r < by1; r++)
      for (int x = bx0; x < bx1; x++) d[(size_t)r * w + x] = px_noise();
  }
  if (s->scrollbar && s->hw < w) {
    int band = h - s->hd - s->ft;
    int span = s->H - band;
    int th = band / 4 + 1;
    int ty = s->hd + (span > 0 ? (int)((int64_t)y * (band - th) / span) : 0);
    for (int r = 0; r < h; r++)
      for (int x = s->hw; x < w; x++) d[(size_t)r * w + x] = (r >= ty && r < ty + th) ? 0xFF808080u : 0xFFF0F0F0u;
  }
}

typedef struct {
  int out_h, first, head_h, foot_h, at, pictures, full, lost, pending_top, last_dir;
  uint8_t *ref;
} Snap;

static Snap snap(const LongCore *c) {
  Snap s = {c->out_h, c->first, c->head_h, c->foot_h, c->at, c->pictures, c->full, c->lost, c->pending_top, c->last_dir, c->ref};
  return s;
}

static uint64_t row_hash(const uint8_t *p, int w) {
  uint64_t h = 1469598103934665603ULL;
  for (int i = 0; i < w * 4; i++) h = (h ^ p[i]) * 1099511628211ULL;
  return h;
}

static int check_structure(const LongCore *c) {
  if (c->out_h < 0 || c->out_h > LS_MOST_ROWS) FAIL("out_h %d out of [0,%d]", c->out_h, LS_MOST_ROWS);
  if (c->first < 0 || c->first + c->out_h > LS_MOST_ROWS * 2) FAIL("first %d out_h %d outside canvas", c->first, c->out_h);
  if (c->out != c->base + (size_t)c->first * c->w * 4) FAIL("out pointer desync with first");
  if (c->head_h < 0 || c->foot_h < 0 || c->head_h + c->foot_h >= c->h) FAIL("head %d foot %d h %d", c->head_h, c->foot_h, c->h);
  if (c->out_h && c->head_h + c->foot_h > c->out_h) FAIL("head %d + foot %d > out_h %d", c->head_h, c->foot_h, c->out_h);
  return 1;
}

static void preview_checks(LongCore *c, Commit *cm) {
  size_t row = (size_t)c->w * 4;
  for (int k = 0; k < 6; k++) {
    int bw = k == 0 ? c->w : rndi(-2, 3 * c->w);
    int bh = k == 0 ? c->h : rndi(-2, 3 * c->h);
    int from_row = rndi(-5, c->out_h + 5);
    int from = -1, src_h = -1, pw = -1, ph = -1;
    int ok = ls_preview_dims(c, bw, bh, from_row, &from, &src_h, &pw, &ph);
    if (!ok) {
      if (c->out_h && bw > 0 && bh > 0) {
        fprintf(stderr, "FAIL case %d: preview_dims refused w %d h %d out_h %d\n", case_no, bw, bh, c->out_h);
        failures++;
      }
      continue;
    }
    if (from < 0 || src_h < 1 || from + src_h > c->out_h || pw < 1 || pw > c->w || ph < 1 || ph > bh) {
      fprintf(stderr, "FAIL case %d: preview dims box %dx%d from_row %d out_h %d -> from %d src_h %d pw %d ph %d\n", case_no, bw,
              bh, from_row, c->out_h, from, src_h, pw, ph);
      failures++;
      continue;
    }
    uint8_t *dst = (uint8_t *)malloc((size_t)pw * ph * 4);
    POISON(canvas, canvas_len);
    UNPOISON(c->out, (size_t)c->out_h * row);
    ls_preview_render(c, from, src_h, pw, ph, dst);
    POISON(canvas, canvas_len);
    if (!cm) UNPOISON(canvas, (size_t)LS_MOST_ROWS * 2 * row);
    else if (cm->mode == 1) UNPOISON(canvas + (size_t)cm->lo * row, (size_t)(cm->hi - cm->lo) * row);
    else UNPOISON(c->out, (size_t)c->out_h * row);
    if (pw == c->w && ph == src_h) {
      for (int y = 0; y < ph; y++)
        for (int x = 0; x < pw; x++)
          for (int ch = 0; ch < 3; ch++)
            if (dst[((size_t)y * pw + x) * 4 + ch] != c->out[(size_t)(from + y) * row + (size_t)x * 4 + ch]) {
              fprintf(stderr, "FAIL case %d: 1:1 preview differs at %d,%d\n", case_no, x, y);
              failures++;
              y = ph, x = pw, ch = 3;
            }
    }
    for (int y = 0; y < ph; y++)
      preview_digest = (preview_digest ^ row_hash(dst + (size_t)y * pw * 4, pw)) * 1099511628211ULL;
    free(dst);
  }
}

typedef struct {
  int mode;
  int fail_after;
  int expect_exact;
  int cap_dir;
  uint64_t garbage;
} RunOpt;

static uint64_t last_digest;
static uint64_t all_runs_digest;

static void fill_garbage(void *p, size_t n, uint64_t *g) {
  uint8_t *b = (uint8_t *)p;
  for (size_t i = 0; i < n; i++) {
    *g ^= *g << 13, *g ^= *g >> 7, *g ^= *g << 17;
    b[i] = (uint8_t)*g;
  }
}

static int run(Scene *s, const int *ys, int n, RunOpt o, int *exact_out) {
  LongCore c;
  memset(&c, 0, sizeof c);
  s->hd_cur = s->hd, s->ft_cur = s->ft;
  c.w = s->w;
  c.h = s->h;
  c.hw = ls_compute_hw(s->w, s->gutter);
  c.strips = ls_compute_strips(c.hw);
  s->hw = c.hw;
  Commit cm = {o.mode, 0, 0, s->w, o.fail_after, 0};
  size_t row = (size_t)s->w * 4;
  POISON(canvas, canvas_len);
  if (o.mode == 0) UNPOISON(canvas, (size_t)LS_MOST_ROWS * 2 * row);
  else c.commit_fn = commit_cb, c.cb_ctx = &cm;
  if (!ls_work_alloc(&c)) FAIL("alloc");
  if (o.garbage) {
    uint64_t g = o.garbage;
    size_t frame = row * s->h, rows = (size_t)c.strips * s->h;
    fill_garbage(c.ref, frame, &g);
    fill_garbage(c.now, frame, &g);
    fill_garbage(c.ref_hash, rows * 8, &g);
    fill_garbage(c.now_hash, rows * 8, &g);
    fill_garbage(c.ref_flat, rows, &g);
    fill_garbage(c.now_flat, rows, &g);
    fill_garbage(c.ref_prof, (size_t)s->h * LS_PROF_W, &g);
    fill_garbage(c.now_prof, (size_t)s->h * LS_PROF_W, &g);
    UNPOISON(canvas, canvas_len);
    fill_garbage(canvas, (size_t)LS_MOST_ROWS * 2 * row, &g);
    POISON(canvas, canvas_len);
    if (o.mode == 0) UNPOISON(canvas, (size_t)LS_MOST_ROWS * 2 * row);
  }
  c.base = canvas;
  ls_reset_state(&c);
  int ymin = ys[0], ymax = ys[0];
  int was_full = 0;
  enum { SAMPLES = 8 };
  for (int i = 0; i < n; i++) {
    if (s->dyn_chrome) {
      s->hd_cur = (rndi(0, 3) == 0) ? (s->hd_cur ? 0 : s->hd) : s->hd_cur;
      s->ft_cur = (rndi(0, 3) == 0) ? (s->ft_cur ? 0 : s->ft) : s->ft_cur;
    }
    frame_at(s, ys[i], c.now);
    int same_as_ref = c.pictures > 0 && memcmp(c.now, c.ref, row * s->h) == 0;
    Snap a = snap(&c);
    size_t sample_at[SAMPLES];
    uint64_t sample_h[SAMPLES];
    int ns = 0;
    int lo_r = c.head_h, hi_r = c.out_h - c.foot_h;
    if (c.out_h > 0 && hi_r > lo_r)
      for (; ns < SAMPLES; ns++) {
        int r = rndi(lo_r, hi_r - 1);
        sample_at[ns] = (size_t)(c.first + r) * row;
        sample_h[ns] = row_hash(canvas + sample_at[ns], s->w);
      }
    uint8_t *hdr_copy = NULL;
    if (c.head_h > 0) {
      hdr_copy = (uint8_t *)malloc((size_t)c.head_h * row);
      memcpy(hdr_copy, c.out, (size_t)c.head_h * row);
    }
    int r = ls_step(&c);
    Snap b = snap(&c);
    if (!check_structure(&c)) { free(hdr_copy); goto out; }
    if (was_full && r) FAIL("step after full returned %d", r);
    if (c.full && o.fail_after < 0 && c.out_h != LS_MOST_ROWS) FAIL("full with out_h %d", c.out_h);
    if (same_as_ref && r) FAIL("identical frame returned %d", r);
    if (!r && memcmp(&a, &b, sizeof a)) FAIL("step returned 0 but state changed (out_h %d->%d)", a.out_h, b.out_h);
    if (b.out_h < a.out_h) {
      if (o.fail_after < 0) FAIL("out_h shrank %d -> %d", a.out_h, b.out_h);
      shrink_on_commit_fail++;
      if (shrink_on_commit_fail == 1)
        fprintf(stderr, "NOTE case %d: commit refused -> out_h shrank %d -> %d (foot_h %d, step %d, commit calls %d)\n", case_no,
                a.out_h, b.out_h, a.foot_h, i, cm.calls);
    }
    if (b.first > a.first) FAIL("first moved down %d -> %d", a.first, b.first);
    if (a.first - b.first != b.pending_top - a.pending_top)
      FAIL("top growth %d but pending_top +%d", a.first - b.first, b.pending_top - a.pending_top);
    if (b.pictures == a.pictures && (b.out_h != a.out_h || b.first != a.first))
      FAIL("picture not taken but out changed");
    if (b.pictures != a.pictures && b.pictures != a.pictures + 1) FAIL("pictures jumped");
    if (a.first != b.first && b.last_dir != -1) FAIL("grew at top but last_dir %d", b.last_dir);
    if (a.first == b.first && b.out_h > a.out_h && a.out_h > 0 && b.last_dir != 1) FAIL("grew at bottom but last_dir %d", b.last_dir);
    if (b.pictures >= 2 && !b.full) {
      int band = c.h - c.head_h - c.foot_h, laid = c.out_h - c.head_h - c.foot_h;
      if (c.at < 0 || c.at + band > laid) FAIL("live window at %d band %d outside laid %d", c.at, band, laid);
    }
    for (int k = 0; k < ns; k++)
      if (row_hash(canvas + sample_at[k], s->w) != sample_h[k] && b.pictures != a.pictures && a.pictures >= 2) {
        int rel = (int)(sample_at[k] / row) - a.first;
        int keep_hi = a.out_h - (a.foot_h > b.foot_h ? a.foot_h : b.foot_h);
        int keep_lo = a.head_h;
        int edge = (c.h - b.head_h - b.foot_h) / 5;
        if (b.first < a.first) keep_lo += edge;
        else if (b.out_h > a.out_h) keep_hi -= edge;
        if (rel < keep_hi && rel >= keep_lo && o.fail_after < 0)
          FAIL("laid content row (abs %zu, rel %d of %d, head %d->%d foot %d->%d) was overwritten", sample_at[k] / row, rel,
               a.out_h, a.head_h, b.head_h, a.foot_h, b.foot_h);
      }
    if (hdr_copy) {
      if (b.head_h <= a.head_h && memcmp(hdr_copy, c.out, (size_t)b.head_h * row) && o.fail_after < 0)
        FAIL("header rows changed");
      free(hdr_copy);
    }
    if (b.pictures > a.pictures) {
      if (ys[i] < ymin) ymin = ys[i];
      if (ys[i] > ymax) ymax = ys[i];
    }
    was_full = c.full;
  }
  if (o.expect_exact) {
    int band = s->h - s->hd - s->ft;
    int want_h = s->hd + (ymax - ymin) + band + s->ft;
    int cols = s->scrollbar ? s->hw : s->w;
    int cbase = ymin;
    if (want_h > LS_MOST_ROWS) {
      want_h = LS_MOST_ROWS;
      if (o.cap_dir == 2) cbase = ymax + band - (LS_MOST_ROWS - s->hd - s->ft);
      else if (o.cap_dir != 1) want_h = -1;
    }
    int exact = c.out_h == want_h;
    for (int r = 0; exact && r < want_h; r++) {
      const uint32_t *src;
      if (r < s->hd) src = s->hdr + (size_t)r * s->w;
      else if (r >= want_h - s->ft) src = s->ftr + (size_t)(r - (want_h - s->ft)) * s->w;
      else src = s->world + (size_t)(cbase + r - s->hd) * s->w;
      if (memcmp(src, c.out + (size_t)r * row, (size_t)cols * 4)) {
        if (exact_out) fprintf(stderr, "  first mismatch at out row %d of %d\n", r, want_h);
        exact = 0;
      }
    }
    if (exact_out) *exact_out = exact;
    if (!exact && exact_out == NULL)
      FAIL("not exact: out_h %d want %d (head %d/%d foot %d/%d, ymin %d ymax %d)", c.out_h, want_h, c.head_h, s->hd, c.foot_h,
           s->ft, ymin, ymax);
  }
  {
    uint64_t dg = 1469598103934665603ULL;
    for (int r = 0; r < c.out_h; r++) dg = (dg ^ row_hash(c.out + (size_t)r * row, s->w)) * 1099511628211ULL;
    int st[] = {c.out_h, c.first, c.head_h, c.foot_h, c.at, c.pictures, c.full, c.lost, c.last_dir, c.pending_top};
    for (size_t k = 0; k < sizeof st / sizeof st[0]; k++) dg = (dg ^ (uint64_t)(uint32_t)st[k]) * 1099511628211ULL;
    last_digest = dg;
    all_runs_digest = (all_runs_digest ^ dg) * 1099511628211ULL;
  }
  preview_checks(&c, o.mode ? &cm : NULL);
out:
  ls_work_free(&c);
  return 1;
}

static Scene make_scene(int w, int h, int hd, int ft, int gutter, int H, int tex, int scrollbar, int flat_header) {
  Scene s;
  memset(&s, 0, sizeof s);
  s.w = w, s.h = h, s.hd = hd, s.ft = ft, s.gutter = gutter, s.H = H, s.tex = tex, s.scrollbar = scrollbar;
  s.flat_header = flat_header;
  s.hw = ls_compute_hw(w, gutter);
  s.world = (uint32_t *)malloc((size_t)(H > 0 ? H : 1) * w * 4);
  s.hdr = (uint32_t *)malloc((size_t)(hd + 1) * w * 4);
  s.ftr = (uint32_t *)malloc((size_t)(ft + 1) * w * 4);
  fill_world(&s);
  return s;
}

static void free_scene(Scene *s) {
  free(s->world);
  free(s->hdr);
  free(s->ftr);
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static int *make_path(int kind, int n, int y0, int maxy, int dmax, int *len) {
  int *ys = (int *)malloc((size_t)n * sizeof(int));
  int y = clampi(y0, 0, maxy);
  for (int i = 0; i < n; i++) {
    ys[i] = y;
    int d = rndi(1, dmax);
    if (kind == 1) d = -d;
    else if (kind == 2) d = rndi(0, 1) ? -d : d;
    else if (kind == 3) d = rndi(0, 3) == 0 ? 0 : d;
    y = clampi(y + d, 0, maxy);
  }
  *len = n;
  return ys;
}

int main(int argc, char **argv) {
  rs = 88172645463325252ULL;
  failures = 0;
  shrink_on_commit_fail = 0;
  determinism_runs = 0;
  preview_digest = 0;
  last_digest = 0;
  all_runs_digest = 0;

  int cases = argc > 1 ? atoi(argv[1]) : 200;
  canvas_len = (size_t)LS_MOST_ROWS * 2 * MAXW * 4;
  canvas = (uint8_t *)malloc(canvas_len);
  int exact_runs = 0, inexact[6] = {0}, exact_tried[6] = {0};

  for (case_no = 0; case_no < cases; case_no++) {
    case_seed = rs;
    int tex = case_no % 10 < 5 ? T_NOISE : case_no % 10 < 7 ? T_DOC : rndi(T_FLAT, T_RANDOM_FRAMES);
    int w = rndi(0, 9) == 0 ? rndi(1, 16) : rndi(16, MAXW);
    int h = rndi(0, 9) == 0 ? rndi(1, 72) : rndi(72, 400);
    int gutter = rndi(0, 2) == 0 ? 0 : rndi(1, 40);
    int hd = rndi(0, 1) ? 0 : rndi(1, h / 3 > 3 ? h / 3 - 2 : 1);
    int ft = rndi(0, 1) ? 0 : rndi(1, h / 3 > 3 ? h / 3 - 2 : 1);
    if (hd + ft >= h) hd = ft = 0;
    int band = h - hd - ft;
    int H = band + rndi(0, 4000);
    int scrollbar = gutter && rndi(0, 1);
    int flat_header = hd && rndi(0, 9) == 0;
    Scene s = make_scene(w, h, hd, ft, gutter, H, tex, scrollbar, flat_header);
    if (tex >= T_FLAT || rndi(0, 9) == 0) {
      s.dyn_chrome = (hd || ft) && rndi(0, 1);
      s.dyn_box = rndi(0, 2) == 0;
      s.hd_cur = hd, s.ft_cur = ft;
    }
    int kind = rndi(0, 3);
    int dmax = band - LS_LEAST_OVERLAP;
    int wild = rndi(0, 4) == 0;
    if (dmax < 1 || wild) dmax = band > 1 ? band : 1;
    int n = rndi(2, 40), len = 0;
    int *ys = make_path(kind, n, kind == 1 ? H - band : rndi(0, H - band), H - band, dmax, &len);
    int clean = (tex == T_NOISE || tex == T_DOC) && !wild && !s.dyn_chrome && !s.dyn_box && w >= 16 && h >= LS_LEAST_OVERLAP * 3 && !flat_header &&
                band >= LS_LEAST_OVERLAP * 2;
    RunOpt o = {rndi(0, 2), -1, 0, 0, 0};
    if (rndi(0, 19) == 0) o.mode = 1, o.fail_after = rndi(0, 6);
    if (clean && o.fail_after < 0) {
      int exact = 0;
      exact_tried[tex]++;
      o.expect_exact = 1;
      if (tex == T_NOISE) {
        run(&s, ys, len, o, NULL);
      } else {
        run(&s, ys, len, o, &exact);
        if (!exact) inexact[tex]++;
      }
      exact_runs++;
    } else {
      run(&s, ys, len, o, NULL);
    }
    if (case_no % 8 == 0 && o.fail_after < 0) {
      uint64_t keep = rs;
      o.expect_exact = 0;
      o.garbage = 0x1234567ULL + (uint64_t)case_no;
      run(&s, ys, len, o, NULL);
      uint64_t d1 = last_digest;
      rs = keep;
      o.garbage = 0xABCDEF1ULL * (uint64_t)(case_no + 3);
      run(&s, ys, len, o, NULL);
      if (d1 != last_digest) {
        fprintf(stderr, "FAIL case %d: result depends on uninitialised buffer contents\n", case_no);
        failures++;
      }
      determinism_runs++;
    }
    free(ys);
    free_scene(&s);
  }
  for (int k = 0; k < 8; k++, case_no++) {
    case_seed = rs;
    int w = rndi(16, 40), h = rndi(120, 260);
    int hd = k & 1 ? rndi(1, h / 4) : 0, ft = k & 2 ? rndi(1, h / 4) : 0;
    int band = h - hd - ft;
    int H = LS_MOST_ROWS + 3 * h;
    Scene s = make_scene(w, h, hd, ft, 0, H, T_NOISE, 0, 0);
    int dir = k < 4 ? 1 : 2;
    int step = band - LS_LEAST_OVERLAP - rndi(0, 5), n = (H - band) / step + 3, len = 0;
    int *ys = make_path(dir == 1 ? 0 : 1, n, dir == 1 ? 0 : H - band, H - band, step, &len);
    for (int i = 1; i < len; i++)
      if (ys[i] != ys[i - 1]) ys[i] = ys[i - 1] + (dir == 1 ? step : -step), ys[i] = clampi(ys[i], 0, H - band);
    RunOpt o = {k & 1 ? 2 : 0, -1, 1, dir, 0};
    int exact = 0;
    run(&s, ys, len, o, &exact);
    if (!exact) {
      fprintf(stderr, "FAIL cap case %d: %s-scroll to LS_MOST_ROWS not contiguous (w %d h %d hd %d ft %d step %d)\n", case_no,
              dir == 1 ? "down" : "up", w, h, hd, ft, step);
      failures++;
    }
    free(ys);
    free_scene(&s);
  }
  {
    case_no++;
    case_seed = rs;
    int w = 16, h = 72, hd = 0, ft = 1, band = h - hd - ft, H = 3000;
    Scene s = make_scene(w, h, hd, ft, 0, H, T_NOISE, 0, 0);
    int step = band - LS_LEAST_OVERLAP, len = 0;
    int *ys = make_path(0, H / step, 0, H - band, step, &len);
    for (int i = 1; i < len; i++) ys[i] = clampi(ys[i - 1] + step, 0, H - band);
    int before = shrink_on_commit_fail;
    RunOpt o = {1, 1, 0, 0, 0};
    run(&s, ys, len, o, NULL);
    if (shrink_on_commit_fail > before) {
      fprintf(stderr, "FAIL commit case %d: a refused commit lost the %d footer row(s)\n", case_no, ft);
      failures++;
    }
    free(ys);
    free_scene(&s);
  }
  {
    Scene s = make_scene(256, 360, 17, 23, 0, 620, T_NOISE, 0, 0);
    s.fade = 12;
    int ys[] = {150, 200, 265, 220, 300, 216, 137, 115, 50, 0};
    RunOpt o = {2, -1, 1, 0, 0};
    run(&s, ys, sizeof ys / sizeof *ys, o, NULL);
    free_scene(&s);
  }
  printf("determinism pairs %d\n", determinism_runs);
  printf("cases %d, exact-checked %d, doc inexact %d/%d, shrink-on-commit-fail %d, failures %d\n", cases, exact_runs, inexact[T_DOC],
         exact_tried[T_DOC], shrink_on_commit_fail, failures);
  // The deterministic 200-case corpus also locks the entire stitched canvas,
  // stitch state, and all scaled previews to the C reference.
  if (cases == 200 && (all_runs_digest != 0x7e05b24c2fa15c62ULL ||
                       preview_digest != 0x43bf63d8cdbd2245ULL)) {
    fprintf(stderr, "longshot reference mismatch: canvas/state %016llx, previews %016llx\n",
            (unsigned long long)all_runs_digest, (unsigned long long)preview_digest);
    failures++;
  }
  (void)tex_name;
  free(canvas);
  canvas = NULL;
  return failures ? 1 : 0;
}
