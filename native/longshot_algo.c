#include "longshot_algo.h"

int ps_longshot_content_width(int, int);
int ps_longshot_strips(int);
int ls_compute_hw(int w, int gutter) { return ps_longshot_content_width(w, gutter); }
int ls_compute_strips(int hw) { return ps_longshot_strips(hw); }

int ps_stitch_step(void *, uint8_t *, int, int, int, int,
                   uint8_t *, uint64_t *, uint8_t *, uint8_t *,
                   uint8_t *, uint64_t *, uint8_t *, uint8_t *, int *);

int ls_step(LongCore *c) {
  // Scalar slots mirror the byte offsets in ps_stitch_step. Pixel storage stays borrowed.
  int state[] = {c->first, c->out_h, c->head_h, c->foot_h, c->grew_top, c->at,
                 c->pictures, c->lost, c->full, c->last_dir, c->pending_top,
                 c->ref_prof_ok, c->now_prof_ok, 0};
  int changed = ps_stitch_step(c, c->base, c->w, c->h, c->hw, c->strips,
                               c->ref, c->ref_hash, c->ref_flat, c->ref_prof,
                               c->now, c->now_hash, c->now_flat, c->now_prof, state);
  ls_out_at(c, state[0]);
  c->out_h = state[1];
  c->head_h = state[2];
  c->foot_h = state[3];
  c->grew_top = state[4];
  c->at = state[5];
  c->pictures = state[6];
  c->lost = state[7];
  c->full = state[8];
  c->last_dir = state[9];
  c->pending_top = state[10];
  if (state[13]) {
    uint8_t *p = c->ref, *f = c->ref_flat, *pr = c->ref_prof;
    uint64_t *h = c->ref_hash;
    c->ref = c->now;
    c->now = p;
    c->ref_hash = c->now_hash;
    c->now_hash = h;
    c->ref_flat = c->now_flat;
    c->now_flat = f;
    c->ref_prof = c->now_prof;
    c->now_prof = pr;
    c->ref_prof_ok = state[12];
    c->now_prof_ok = state[11];
  } else {
    c->ref_prof_ok = state[11];
    c->now_prof_ok = state[12];
  }
  return changed;
}

int ps_longshot_preview_dims(int, int, int, int, int, int *, int *, int *, int *);
int ls_preview_dims(const LongCore *c, int box_w, int box_h, int from_row, int *out_from, int *out_src_h,
                                  int *out_pw, int *out_ph) {
  return ps_longshot_preview_dims(c->w, c->out_h, box_w, box_h, from_row, out_from, out_src_h, out_pw, out_ph);
}

void ps_preview_render(int, int, const uint8_t *, int, int, int, int, uint8_t *);
void ls_preview_render(const LongCore *c, int from, int src_h, int pw, int ph, uint8_t *dst) {
  ps_preview_render(c->w, c->out_h, c->out, from, src_h, pw, ph, dst);
}

int ps_commit_rows(LongCore *core, int lo, int hi) {
  return core->commit_fn ? core->commit_fn(core->cb_ctx, lo, hi) : 1;
}

void ps_note_step(LongCore *core, int event, int out_height, int a, int b, int c, int d) {
  static const char *const events[] = {
    "first", "loose-up", "loose", "lost", "still", "jump-up",
    "moved-up", "jump-down", "moved",
  };
  if (!core->dump_fn || event < 0 || event >= 9) return;
  int previous = core->out_h;
  core->out_h = out_height;
  core->dump_fn(core->cb_ctx, events[event], a, b, c, d);
  core->out_h = previous;
}
