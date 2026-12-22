#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cstdio>
#include <cstring>
#include <future>
#include <pion_rt.h>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif
#include "av1_obu.h"
#include "gif_writer.h"
#include "rec_math.h"
#include "wgc_shm.h"

static_assert(sizeof(WgcShmHeader) == 40 && offsetof(WgcShmHeader, need_first) == 36, "shot ABI");
static_assert(sizeof(WgcWarmHeader) == 144 && offsetof(WgcWarmHeader, bmp_pad) == 80, "warm ABI");

static void dimensions() {
  int x, y, w, h;
  compute_scaled_dims(1920, 1080, 75, &w, &h);
  assert(w == 1440 && h == 810);
  compute_scaled_dims(1080, 1920, 720, &w, &h);
  assert(w == 404 && h == 720);
  compute_scaled_dims(17, 21, 1, &w, &h);
  assert(w == 16 && h == 16);
  for (int hx = -1; hx <= 1; ++hx) {
    for (int hy = -1; hy <= 1; ++hy) {
      int ok = rec_resize_aspect(hx, hy, 40, 60, 160, 90, 32 * hx, 18 * hy, 16, 9,
                                 0, 0, 400, 300, 16, &x, &y, &w, &h);
      assert(ok == (hx || hy));
      if (!ok) continue;
      assert(w == 192 && h == 108 && x == 24 + 16 * hx && y == 51 + 9 * hy);
    }
  }
  uint8_t a[54], b[54];
  ps_bmp_header(a, 4, 3);
  rec_bmp_header(b, 4, 3);
  assert(!memcmp(a, "BM", 2) && a[2] == 102 && a[10] == 54 && a[14] == 40 && a[18] == 4);
  assert(a[22] == 253 && a[25] == 255 && a[26] == 1 && a[28] == 32 && a[34] == 48);
  a[34] = 0;
  assert(!memcmp(a, b, sizeof a));
}

static void obus() {
  const uint8_t data[] = {0x12, 0, 0x0e, 0, 0x82, 0, 1, 2, 0x30, 3};
  int type;
  size_t p, n;
  assert(av1_obu(data, sizeof data, 0, type, p, n) && type == 2 && p == 2 && !n);
  assert(av1_obu(data, sizeof data, p + n, type, p, n) && type == 1 && p == 6 && n == 2);
  assert(av1_obu(data, sizeof data, p + n, type, p, n) && type == 6 && p == 9 && n == 1);
  assert(!av1_obu(data, 7, 2, type, p, n));
  assert(!av1_obu(data, 3, 2, type, p, n));
  assert(!av1_obu(data, 0, 0, type, p, n));
}

static FILE *duplicate_reader(FILE *fp) {
#ifdef _WIN32
  return _fdopen(_dup(_fileno(fp)), "rb");
#else
  return fdopen(dup(fileno(fp)), "rb");
#endif
}

static void gif() {
  PSGifWriter g;
  uint8_t rgb[32 * 32 * 3] = {};
  assert(!gifOpen(&g, nullptr, 32, 32));
  FILE *output = tmpfile();
  assert(output);
  FILE *fp = duplicate_reader(output);
  assert(fp);
  assert(gifOpen(&g, output, 32, 32));
  gifAddFrame(&g, rgb, 7);
  gifAddFrame(&g, rgb, 5);
  gifExtendPendingDelay(&g, 3);
  memset(rgb, 255, sizeof rgb);
  gifAddFrame(&g, rgb, 8);
  assert(g.pendLocalPal);
  uint64_t n = gifFinish(&g);
  gifFree(&g);
  rewind(fp);
  uint8_t buf[4096];
  assert(fp && n > 1600 && n < sizeof buf && fread(buf, 1, sizeof buf, fp) == n);
  assert(!memcmp(buf, "GIF89a\x20\0\x20\0", 10) && buf[n - 1] == 0x3b);
  assert(buf[800] == 0x21 && buf[801] == 0xf9 && buf[804] == 15);
  rewind(fp);
  assert(gifOpen(&g, fp, 32, 32));
  gifAddFrame(&g, rgb, 3);
  assert(gifFinish(&g) == 0 && !g.fp);
  gifFree(&g);
}

extern "C" int ps_record_shared_test() {
  dimensions();
  obus();
  pion_enter_mt();
  std::promise<void> start;
  auto ready = start.get_future().share();
  auto export_frames = [ready] {
    ready.wait();
    for (int i = 0; i < 16; ++i) gif();
  };
  auto first = std::async(std::launch::async, export_frames);
  auto second = std::async(std::launch::async, export_frames);
  start.set_value();
  gif();
  first.get();
  second.get();
  return 0;
}
