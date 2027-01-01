#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cstdio>
#include <cstring>
#include <future>
#include <vector>
#include <pion_rt.h>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif
#include "av1_obu.h"
#include "gif_writer.h"
#include "mp4_mux_track.h"
#include "rec_audio_mix.h"
#include "rec_click_fx.h"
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

static void audio_mix_and_monitor() {
  /* Timeline placer: pre-start trim, +-10ms snap, gap zero-fill, overlap drop, pad */
  FILE *fp = tmpfile();
  assert(fp);
  RecMicTimeline tl;
  rec_mic_timeline_init(&tl, fp);

  int16_t pkt[480]; /* 10ms */
  for (int i = 0; i < 480; i++) pkt[i] = (int16_t)(1000 + i);

  /* Packet starting at -5ms: first 240 samples trimmed, 240 written */
  assert(rec_mic_timeline_write(&tl, -5000, pkt, 480) == 240);
  assert(tl.written_frames == 240);

  /* Packet at +7ms (336 frames, diff = +96 <= 480): snaps without gap fill */
  assert(rec_mic_timeline_write(&tl, 7000, pkt, 480) == 480);
  assert(tl.written_frames == 720);

  /* Packet at +50ms (2400 frames, diff = 1680 > 480): zero-fills 1680 frames then writes 480 */
  assert(rec_mic_timeline_write(&tl, 50000, pkt, 480) == 480);
  assert(tl.written_frames == 2880);

  /* Packet overlapping by 20ms (at 40ms = 1920 frames, diff = -960 < -480): fully dropped since 960 >= 480 */
  assert(rec_mic_timeline_write(&tl, 40000, pkt, 480) == 0);
  assert(tl.written_frames == 2880);

  /* Partial overlap: 960 frames at 48ms (2304 frames, diff = -576 < -480): drops 576, writes 384 */
  int16_t big[960];
  for (int i = 0; i < 960; i++) big[i] = (int16_t)(5000 + i);
  assert(rec_mic_timeline_write(&tl, 48000, big, 960) == 384);
  assert(tl.written_frames == 3264);

  /* Pad to 100ms (4800 frames) */
  assert(rec_mic_timeline_pad_to_ms(&tl, 100));
  assert(tl.written_frames == 4800);
  fflush(fp);

  /* Verify sidecar contents via RecMicPcmReader with trim [50ms, 120ms) (past EOF zero-fill) */
  RecMicPcmReader rd;
  assert(rec_mic_reader_init(&rd, fp, 50, 120));
  int16_t read_buf[3360]; /* 70ms */
  size_t got = rec_mic_reader_read(&rd, read_buf, 3360);
  assert(got == 3360);
  assert(read_buf[0] == 1000 && read_buf[479] == 1479); /* 50ms..60ms */
  assert(read_buf[480] == (int16_t)(5000 + 576));       /* partial overlap remainder */
  assert(read_buf[3359] == 0);                          /* past-EOF zero-filled */
  assert(rec_mic_reader_read(&rd, read_buf, 16) == 0);
  fclose(fp);

  /* Stereo mixer: saturation, unequal EOF, all modes */
  const int16_t sys_in[6] = {25000, -25000, 1000, -1000, 500, -500};
  const int16_t mic_in[2] = {20000, -32768};
  int16_t out[8];
  rec_mix_stereo_s16(out, 4, sys_in, 3, mic_in, 2, REC_AUDIO_MODE_MERGE);
  assert(out[0] == 32767 && out[1] == -5000);   /* L clipped to +32767, R = -5000 */
  assert(out[2] == -31768 && out[3] == -32768); /* R clipped to -32768 */
  assert(out[4] == 500 && out[5] == -500);      /* mic ended, sys continues */
  assert(out[6] == 0 && out[7] == 0);           /* both ended -> silence */

  rec_mix_stereo_s16(out, 3, sys_in, 3, mic_in, 2, REC_AUDIO_MODE_MIC_ONLY);
  assert(out[0] == 20000 && out[1] == 20000 && out[4] == 0 && out[5] == 0);

  rec_mix_stereo_s16(out, 3, sys_in, 3, mic_in, 2, REC_AUDIO_MODE_SYS_ONLY);
  assert(out[0] == 25000 && out[1] == -25000);

  rec_mix_stereo_s16(out, 3, sys_in, 3, mic_in, 2, REC_AUDIO_MODE_MUTE);
  for (int i = 0; i < 6; i++) assert(out[i] == 0);

  /* Peak dBFS & two-stage silence/disconnect monitor */
  int16_t silence[4800] = {}; /* 100ms */
  int16_t loud[4800];
  for (int i = 0; i < 4800; i++) loud[i] = 4000; /* ~ -18 dBFS */
  assert(rec_mic_peak_dbfs(silence, 4800) < -100.0);
  assert(rec_mic_peak_dbfs(loud, 4800) > -20.0 && rec_mic_peak_dbfs(loud, 4800) < -17.0);
  int16_t min_s16[1] = {-32768};
  assert(rec_mic_peak_dbfs(min_s16, 1) > -0.1 && rec_mic_peak_dbfs(min_s16, 1) < 0.1);

  RecMicMonitor mon;
  rec_mic_monitor_init(&mon);
  /* Initial silence: triggers silent at 3000ms */
  for (int t = 100; t <= 2900; t += 100) {
    rec_mic_monitor_on_packet(&mon, t, silence, 4800, 0);
    assert(mon.status == REC_MIC_STATUS_NORMAL);
  }
  rec_mic_monitor_on_packet(&mon, 3000, silence, 4800, 0);
  assert(mon.status == REC_MIC_STATUS_SILENT && !mon.had_sound);

  /* Recovery requires 200ms of sound */
  rec_mic_monitor_on_packet(&mon, 3100, loud, 4800, 0);
  assert(mon.status == REC_MIC_STATUS_SILENT && mon.had_sound);
  rec_mic_monitor_on_packet(&mon, 3200, loud, 4800, 0);
  assert(mon.status == REC_MIC_STATUS_NORMAL && mon.had_sound);

  /* Paused silence does not advance timer */
  for (int t = 3300; t <= 15000; t += 100) {
    rec_mic_monitor_on_packet(&mon, t, silence, 4800, 1);
    assert(mon.status == REC_MIC_STATUS_NORMAL && mon.level == 0.0);
  }

  /* After sound was heard, silence threshold is 10000ms */
  for (int t = 100; t <= 9900; t += 100) {
    rec_mic_monitor_on_packet(&mon, 15000 + t, silence, 4800, 0);
    assert(mon.status == REC_MIC_STATUS_NORMAL);
  }
  rec_mic_monitor_on_packet(&mon, 25000, silence, 4800, 0);
  assert(mon.status == REC_MIC_STATUS_SILENT);

  /* Disconnect after 2000ms without packet */
  rec_mic_monitor_tick(&mon, 26900, 0);
  assert(mon.status == REC_MIC_STATUS_SILENT && mon.lost_at_ms == -1);
  rec_mic_monitor_tick(&mon, 27000, 0);
  assert(mon.status == REC_MIC_STATUS_LOST && mon.lost_at_ms == 27000);
  /* Packet resumes normal status while preserving first lost_at_ms */
  rec_mic_monitor_on_packet(&mon, 27100, loud, 4800, 0);
  assert(mon.status == REC_MIC_STATUS_NORMAL && mon.lost_at_ms == 27000);
}

static std::vector<uint8_t> make_synthetic_mp4(uint32_t mvhd_ts, uint32_t track_id, uint32_t tkhd_dur,
                                               const uint8_t *mdat_payload, size_t mdat_len, bool use_co64,
                                               bool moov_first) {
  using namespace mp4mux;
  std::vector<uint8_t> ftyp_p = {'i', 's', 'o', 'm', 0, 0, 2, 0, 'i', 's', 'o', 'm'};
  std::vector<uint8_t> ftyp;
  uint8_t t_ftyp[4] = {'f', 't', 'y', 'p'};
  append_box(ftyp, t_ftyp, ftyp_p.data(), ftyp_p.size());

  auto build_moov = [&](uint64_t chunk_off) {
    std::vector<uint8_t> mvhd_p(100, 0);
    write_be32(mvhd_p.data() + 12, mvhd_ts);
    write_be32(mvhd_p.data() + 16, tkhd_dur);
    write_be32(mvhd_p.data() + 96, track_id + 1);

    std::vector<uint8_t> tkhd_p(84, 0);
    write_be32(tkhd_p.data() + 12, track_id);
    write_be32(tkhd_p.data() + 20, tkhd_dur);

    std::vector<uint8_t> stbl_c;
    if (!use_co64) {
      std::vector<uint8_t> stco_p(12, 0);
      write_be32(stco_p.data() + 4, 1);
      write_be32(stco_p.data() + 8, (uint32_t)chunk_off);
      uint8_t t_stco[4] = {'s', 't', 'c', 'o'};
      append_box(stbl_c, t_stco, stco_p.data(), stco_p.size());
    } else {
      std::vector<uint8_t> co64_p(16, 0);
      write_be32(co64_p.data() + 4, 1);
      write_be64(co64_p.data() + 8, chunk_off);
      uint8_t t_co64[4] = {'c', 'o', '6', '4'};
      append_box(stbl_c, t_co64, co64_p.data(), co64_p.size());
    }
    std::vector<uint8_t> stbl, minf, mdia, trak_c, trak, moov_c, moov;
    uint8_t t_stbl[4] = {'s', 't', 'b', 'l'}, t_minf[4] = {'m', 'i', 'n', 'f'}, t_mdia[4] = {'m', 'd', 'i', 'a'};
    uint8_t t_tkhd[4] = {'t', 'k', 'h', 'd'}, t_trak[4] = {'t', 'r', 'a', 'k'};
    uint8_t t_mvhd[4] = {'m', 'v', 'h', 'd'}, t_moov[4] = {'m', 'o', 'o', 'v'};
    append_box(stbl, t_stbl, stbl_c.data(), stbl_c.size());
    append_box(minf, t_minf, stbl.data(), stbl.size());
    append_box(mdia, t_mdia, minf.data(), minf.size());
    append_box(trak_c, t_tkhd, tkhd_p.data(), tkhd_p.size());
    trak_c.insert(trak_c.end(), mdia.begin(), mdia.end());
    append_box(trak, t_trak, trak_c.data(), trak_c.size());
    append_box(moov_c, t_mvhd, mvhd_p.data(), mvhd_p.size());
    moov_c.insert(moov_c.end(), trak.begin(), trak.end());
    append_box(moov, t_moov, moov_c.data(), moov_c.size());
    return moov;
  };

  std::vector<uint8_t> mdat;
  uint8_t t_mdat[4] = {'m', 'd', 'a', 't'};
  append_box(mdat, t_mdat, mdat_payload, mdat_len);

  std::vector<uint8_t> out = ftyp;
  if (moov_first) {
    auto probe = build_moov(0);
    auto moov = build_moov(ftyp.size() + probe.size() + 8);
    out.insert(out.end(), moov.begin(), moov.end());
    out.insert(out.end(), mdat.begin(), mdat.end());
  } else {
    auto moov = build_moov(ftyp.size() + 8);
    out.insert(out.end(), mdat.begin(), mdat.end());
    out.insert(out.end(), moov.begin(), moov.end());
  }
  return out;
}

static void mp4_mux_tests() {
  using namespace mp4mux;
  const uint8_t main_data[8] = {'V', 'I', 'D', 'E', 'O', '1', '2', '3'};
  const uint8_t m4a_data[6] = {'S', 'Y', 'S', 'A', 'U', 'D'};

  for (int tc = 0; tc < 3; tc++) {
    bool use_co64 = (tc == 1);
    bool moov_first = (tc == 2);
    auto main_bytes = make_synthetic_mp4(1000, 1, 5000, main_data, sizeof main_data, use_co64, moov_first);
    auto m4a_bytes = make_synthetic_mp4(48000, 1, 240000, m4a_data, sizeof m4a_data, use_co64, false);

    FILE *f_main = tmpfile(), *f_m4a = tmpfile(), *f_out = tmpfile();
    assert(f_main && f_m4a && f_out);
    assert(fwrite(main_bytes.data(), 1, main_bytes.size(), f_main) == main_bytes.size());
    assert(fwrite(m4a_bytes.data(), 1, m4a_bytes.size(), f_m4a) == m4a_bytes.size());
    fflush(f_main);
    fflush(f_m4a);

    assert(mp4_mux_append_audio_track_fp(f_main, f_m4a, f_out));

    uint64_t out_sz = 0;
    assert(file_size64(f_out, out_sz));
    std::vector<uint8_t> out(out_sz);
    assert(seek64(f_out, 0) && fread(out.data(), 1, out_sz, f_out) == out_sz);

    /* Parse output boxes and verify both tracks' chunk offsets point to exact payloads */
    std::vector<TopBox> boxes;
    assert(parse_top_boxes(f_out, out_sz, boxes));
    int moov_idx = -1;
    for (size_t i = 0; i < boxes.size(); i++)
      if (tag_eq(boxes[i].type, "moov")) moov_idx = (int)i;
    assert(moov_idx >= 0);

    std::vector<uint8_t> moov;
    assert(read_box_bytes(f_out, boxes[(size_t)moov_idx], moov));
    size_t mh = 0, mb = 0;
    uint8_t mt[4];
    assert(parse_mem_box(moov.data(), moov.size(), 0, mh, mb, mt));

    int trak_count = 0;
    MvhdInfo mvhd;
    size_t pos = mh;
    while (pos < mb) {
      size_t ch = 0, cb = 0;
      uint8_t ct[4];
      assert(parse_mem_box(moov.data(), mb, pos, ch, cb, ct));
      if (tag_eq(ct, "mvhd")) {
        assert(read_mvhd(moov.data() + pos + ch, cb - ch, mvhd));
        assert(mvhd.next_track_id == 3);
      } else if (tag_eq(ct, "trak")) {
        trak_count++;
        /* Inspect tkhd track_id and duration */
        size_t tp = pos + ch, tend = pos + cb;
        while (tp < tend) {
          size_t th = 0, tb = 0;
          uint8_t tt[4];
          assert(parse_mem_box(moov.data(), tend, tp, th, tb, tt));
          if (tag_eq(tt, "tkhd")) {
            uint32_t tid = read_be32(moov.data() + tp + th + 12);
            uint32_t tdur = read_be32(moov.data() + tp + th + 20);
            assert(tid == (uint32_t)trak_count);
            assert(tdur == 5000); /* 240000 @ 48000Hz rescaled to 5000 @ 1000Hz */
          } else if (tag_eq(tt, "mdia")) {
            /* Walk mdia -> minf -> stbl -> stco/co64 */
            size_t p1 = tp + th, e1 = tp + tb;
            size_t h1, b1;
            uint8_t t1[4];
            assert(parse_mem_box(moov.data(), e1, p1, h1, b1, t1) && tag_eq(t1, "minf"));
            size_t h2, b2;
            uint8_t t2[4];
            assert(parse_mem_box(moov.data(), p1 + b1, p1 + h1, h2, b2, t2) && tag_eq(t2, "stbl"));
            size_t h3, b3;
            uint8_t t3[4];
            size_t p3 = p1 + h1 + h2;
            assert(parse_mem_box(moov.data(), p1 + h1 + b2, p3, h3, b3, t3));
            uint64_t off = tag_eq(t3, "co64") ? read_be64(moov.data() + p3 + h3 + 8)
                                              : read_be32(moov.data() + p3 + h3 + 8);
            if (trak_count == 1) {
              assert(off + sizeof main_data <= out.size());
              assert(memcmp(out.data() + off, main_data, sizeof main_data) == 0);
            } else {
              assert(off + sizeof m4a_data <= out.size());
              assert(memcmp(out.data() + off, m4a_data, sizeof m4a_data) == 0);
            }
          }
          tp += tb;
        }
      }
      pos += cb;
    }
    assert(trak_count == 2);
    fclose(f_main);
    fclose(f_m4a);
    fclose(f_out);
  }

  /* Verify stco -> co64 promotion when offset delta pushes chunk past 4 GiB */
  {
    std::vector<uint8_t> stco_box;
    std::vector<uint8_t> stco_p(12, 0);
    write_be32(stco_p.data() + 4, 1);
    write_be32(stco_p.data() + 8, 100);
    uint8_t t_stco[4] = {'s', 't', 'c', 'o'};
    append_box(stco_box, t_stco, stco_p.data(), stco_p.size());
    std::vector<uint8_t> rebuilt;
    int64_t huge_delta = 5000000000LL;
    assert(rebuild_box(stco_box.data(), stco_box.size(), huge_delta, 0, 0, 0, 0, rebuilt));
    assert(rebuilt.size() == 24 && memcmp(rebuilt.data() + 4, "co64", 4) == 0);
    assert(read_be64(rebuilt.data() + 16) == 5000000100ULL);
  }

  /* Reject truncated / malformed inputs */
  {
    FILE *f_bad = tmpfile(), *f_ok = tmpfile(), *f_out = tmpfile();
    const uint8_t junk[12] = {0, 0, 0, 99, 'f', 't', 'y', 'p', 0, 0, 0, 0};
    auto ok_bytes = make_synthetic_mp4(1000, 1, 1000, m4a_data, sizeof m4a_data, false, false);
    assert(fwrite(junk, 1, sizeof junk, f_bad) == sizeof junk);
    assert(fwrite(ok_bytes.data(), 1, ok_bytes.size(), f_ok) == ok_bytes.size());
    fflush(f_bad);
    fflush(f_ok);
    assert(!mp4_mux_append_audio_track_fp(f_bad, f_ok, f_out));
    assert(!mp4_mux_append_audio_track_fp(f_ok, f_bad, f_out));
    fclose(f_bad);
    fclose(f_ok);
    fclose(f_out);
  }

  /* Reject size == 0 trailing mdat, multi-mdat, bad m4a mvhd, and co64 overflow; verify cancel callback & v1 tkhd */
  {
    auto ok_main = make_synthetic_mp4(1000, 1, 5000, main_data, sizeof main_data, false, false);
    auto ok_m4a = make_synthetic_mp4(48000, 1, 240000, m4a_data, sizeof m4a_data, false, false);

    /* 1. Cancel callback aborts cleanly and sets *out_cancelled = true */
    {
      FILE *f_main = tmpfile(), *f_m4a = tmpfile(), *f_out = tmpfile();
      assert(fwrite(ok_main.data(), 1, ok_main.size(), f_main) == ok_main.size());
      assert(fwrite(ok_m4a.data(), 1, ok_m4a.size(), f_m4a) == ok_m4a.size());
      fflush(f_main);
      fflush(f_m4a);
      auto always_cancel = [](void *) -> bool { return true; };
      bool cancelled = false;
      assert(!mp4_mux_append_audio_track_fp(f_main, f_m4a, f_out, always_cancel, nullptr, &cancelled));
      assert(cancelled);
      fclose(f_main);
      fclose(f_m4a);
      fclose(f_out);
    }

    /* 1b. Mid-transfer cancel (returns true on 2nd callback) aborts cleanly and sets *out_cancelled */
    {
      std::vector<uint8_t> big_payload(200000, 0x5A);
      auto big_main = make_synthetic_mp4(1000, 1, 5000, big_payload.data(), big_payload.size(), false, false);
      FILE *f_main = tmpfile(), *f_m4a = tmpfile(), *f_out = tmpfile();
      assert(fwrite(big_main.data(), 1, big_main.size(), f_main) == big_main.size());
      assert(fwrite(ok_m4a.data(), 1, ok_m4a.size(), f_m4a) == ok_m4a.size());
      fflush(f_main);
      fflush(f_m4a);
      int calls = 0;
      auto second_cancel = [](void *ctx) -> bool { return ++(*(int *)ctx) >= 2; };
      bool cancelled = false;
      assert(!mp4_mux_append_audio_track_fp(f_main, f_m4a, f_out, second_cancel, &calls, &cancelled));
      assert(cancelled && calls == 2);
      fclose(f_main);
      fclose(f_m4a);
      fclose(f_out);
    }

    /* 1c. elst v0 & v1 segment_duration rescaling when timescales differ */
    {
      std::vector<uint8_t> elst_box;
      std::vector<uint8_t> elst_p(8 + 12, 0);
      elst_p[0] = 0; /* v0 */
      write_be32(elst_p.data() + 4, 1);
      write_be32(elst_p.data() + 8, 96000); /* 2s @ 48000 Hz */
      uint8_t t_elst[4] = {'e', 'l', 's', 't'};
      append_box(elst_box, t_elst, elst_p.data(), elst_p.size());
      std::vector<uint8_t> rebuilt;
      assert(rebuild_box(elst_box.data(), elst_box.size(), 0, 2, 48000, 1000, 0, rebuilt));
      assert(read_be32(rebuilt.data() + 8 + 8) == 2000);
    }

    /* 1d. Sample-accurate stereo PCM trim across start & end boundaries (zero out-of-range leakage) */
    {
      /* Packet of 4800 frames (100ms) starting at 950ms (9500000 hns), trimmed to [1000ms, 1020ms) */
      int64_t skip_f = -1, keep_f = -1, rel_ts = -1;
      assert(rec_trim_stereo_pcm_hns(4800, 9500000LL, 10000000LL, 10200000LL, &skip_f, &keep_f, &rel_ts) == 1);
      assert(skip_f == 2400);  /* first 50ms skipped */
      assert(keep_f == 960);   /* exact 20ms kept, last 30ms trimmed */
      assert(rel_ts == 0);
      /* Verify impulse samples outside [2400, 3360) never leak into kept slice */
      std::vector<int16_t> pkt(4800 * 2, 0);
      pkt[2399 * 2] = 30000; /* just before start */
      pkt[2400 * 2] = 1234;  /* first kept sample */
      pkt[3359 * 2] = 5678;  /* last kept sample */
      pkt[3360 * 2] = 30000; /* just after end */
      const int16_t *kept = pkt.data() + skip_f * 2;
      assert(kept[0] == 1234 && kept[(keep_f - 1) * 2] == 5678);
      for (int64_t i = 0; i < keep_f; i++) assert(kept[i * 2] != 30000);
      /* Packet completely outside returns 0 */
      assert(rec_trim_stereo_pcm_hns(4800, 8000000LL, 10000000LL, 10200000LL, &skip_f, &keep_f, &rel_ts) == 0);
      assert(rec_trim_stereo_pcm_hns(4800, 10200000LL, 10000000LL, 10200000LL, &skip_f, &keep_f, &rel_ts) == 0);
    }

    /* 2. Reject size == 0 trailing mdat */
    {
      std::vector<uint8_t> sz0_m4a = ok_m4a;
      /* Find mdat header and zero its size */
      size_t p = 0;
      while (p + 8 <= sz0_m4a.size()) {
        uint32_t bsz = read_be32(sz0_m4a.data() + p);
        if (memcmp(sz0_m4a.data() + p + 4, "mdat", 4) == 0) {
          write_be32(sz0_m4a.data() + p, 0);
          break;
        }
        p += bsz;
      }
      FILE *f_main = tmpfile(), *f_m4a = tmpfile(), *f_out = tmpfile();
      assert(fwrite(ok_main.data(), 1, ok_main.size(), f_main) == ok_main.size());
      assert(fwrite(sz0_m4a.data(), 1, sz0_m4a.size(), f_m4a) == sz0_m4a.size());
      fflush(f_main);
      fflush(f_m4a);
      assert(!mp4_mux_append_audio_track_fp(f_main, f_m4a, f_out));
      fclose(f_main);
      fclose(f_m4a);
      fclose(f_out);
    }

    /* 3. Reject multiple mdat boxes */
    {
      std::vector<uint8_t> multi_mdat = ok_main;
      uint8_t extra_mdat[12] = {0, 0, 0, 12, 'm', 'd', 'a', 't', 1, 2, 3, 4};
      multi_mdat.insert(multi_mdat.end(), extra_mdat, extra_mdat + sizeof extra_mdat);
      FILE *f_main = tmpfile(), *f_m4a = tmpfile(), *f_out = tmpfile();
      assert(fwrite(multi_mdat.data(), 1, multi_mdat.size(), f_main) == multi_mdat.size());
      assert(fwrite(ok_m4a.data(), 1, ok_m4a.size(), f_m4a) == ok_m4a.size());
      fflush(f_main);
      fflush(f_m4a);
      assert(!mp4_mux_append_audio_track_fp(f_main, f_m4a, f_out));
      fclose(f_main);
      fclose(f_m4a);
      fclose(f_out);
    }

    /* 4. Reject co64 addition overflow */
    {
      std::vector<uint8_t> co64_box;
      std::vector<uint8_t> co64_p(16, 0);
      write_be32(co64_p.data() + 4, 1);
      write_be64(co64_p.data() + 8, std::numeric_limits<uint64_t>::max() - 10ULL);
      uint8_t t_co64[4] = {'c', 'o', '6', '4'};
      append_box(co64_box, t_co64, co64_p.data(), co64_p.size());
      std::vector<uint8_t> rebuilt;
      assert(!rebuild_box(co64_box.data(), co64_box.size(), 100, 0, 0, 0, 0, rebuilt));
    }

    /* 5. v1 tkhd large duration rescaling without overflow */
    {
      std::vector<uint8_t> tkhd_box;
      std::vector<uint8_t> tkhd_p(104, 0);
      tkhd_p[0] = 1; /* version 1 */
      write_be32(tkhd_p.data() + 20, 1);
      /* 10^15 ticks at 48000 Hz -> rescaled to 1000 Hz without uint64 overflow */
      uint64_t big_dur = 1000000000000000ULL;
      write_be64(tkhd_p.data() + 28, big_dur);
      uint8_t t_tkhd[4] = {'t', 'k', 'h', 'd'};
      append_box(tkhd_box, t_tkhd, tkhd_p.data(), tkhd_p.size());
      std::vector<uint8_t> rebuilt;
      assert(rebuild_box(tkhd_box.data(), tkhd_box.size(), 0, 2, 48000, 1000, 0, rebuilt));
      uint64_t got_dur = read_be64(rebuilt.data() + 8 + 28);
      uint64_t want_dur = (big_dur / 48000ULL) * 1000ULL + ((big_dur % 48000ULL) * 1000ULL + 24000ULL) / 48000ULL;
      assert(got_dur == want_dur);
    }
  }

  /* QPC 64-bit overflow safety (26 hours and 30 days uptime) + PTS clamp + 128-frame silence accuracy */
  {
    /* 10 MHz QPC at 26 hours and 30 days */
    int64_t qpf10 = 10000000LL;
    int64_t t_26h = 26LL * 3600LL * qpf10;
    int64_t t_30d = 30LL * 86400LL * qpf10;
    assert(rec_ticks_to_hns(t_26h, qpf10) == 26LL * 3600LL * 10000000LL);
    assert(rec_ticks_to_hns(t_30d, qpf10) == 30LL * 86400LL * 10000000LL);

    /* Non-10 MHz QPC (24 MHz and 3.579545 MHz) at 26 hours and 30 days */
    int64_t qpf24 = 24000000LL;
    assert(rec_ticks_to_hns(26LL * 3600LL * qpf24 + qpf24 / 2, qpf24) ==
           26LL * 3600LL * 10000000LL + 5000000LL);
    assert(rec_ticks_to_hns(30LL * 86400LL * qpf24, qpf24) == 30LL * 86400LL * 10000000LL);
    int64_t qpf_ntsc = 3579545LL;
    assert(rec_ticks_to_hns(30LL * 86400LL * qpf_ntsc, qpf_ntsc) == 30LL * 86400LL * 10000000LL);

    /* PTS clamp within +-5s keeps value; beyond +-5s falls back */
    assert(rec_clamp_mic_pts_us(12345678LL, 12000000LL) == 12345678LL);
    assert(rec_clamp_mic_pts_us(50000000LL, 12000000LL) == 12000000LL);
    assert(rec_clamp_mic_pts_us(-9000000LL, 1000000LL) == 1000000LL);

    /* 128-frame packets (2.666... ms each): 1125 packets = 144,000 frames = exact 3.000 s */
    RecMicMonitor mon;
    rec_mic_monitor_init(&mon);
    int16_t z128[128] = {0};
    for (int i = 0; i < 1124; i++) {
      rec_mic_monitor_on_packet(&mon, (int64_t)((i + 1) * 128 * 1000 / 48000), z128, 128, 0);
    }
    assert(mon.status == REC_MIC_STATUS_NORMAL);
    rec_mic_monitor_on_packet(&mon, 3000, z128, 128, 0);
    assert(mon.status == REC_MIC_STATUS_SILENT);
    /* Recover with 75 loud 128-frame packets = 9,600 frames = exact 0.200 s */
    int16_t loud128[128];
    for (int i = 0; i < 128; i++) loud128[i] = 10000;
    for (int i = 0; i < 74; i++) {
      rec_mic_monitor_on_packet(&mon, 3000 + (int64_t)((i + 1) * 128 * 1000 / 48000), loud128, 128, 0);
    }
    assert(mon.status == REC_MIC_STATUS_SILENT);
    rec_mic_monitor_on_packet(&mon, 3200, loud128, 128, 0);
    assert(mon.status == REC_MIC_STATUS_NORMAL);
  }

  /* Pause-boundary straddling packet trim + 10 us ceiling trim test */
  {
    const int64_t resume_hns = 1000LL * 10000LL; /* 1000 ms */
    int64_t skip_f = -1, keep_f = -1, adj_hns = -1;

    /* (a) Entire packet ends at or before resume_hns -> dropped (returns 0) */
    assert(rec_trim_pause_packet_hns(480, 48000, 990LL * 10000LL, resume_hns, &skip_f, &keep_f, &adj_hns) == 0);
    assert(rec_trim_pause_packet_hns(480, 48000, 980LL * 10000LL, resume_hns, &skip_f, &keep_f, &adj_hns) == 0);

    /* (b) Straddling packet: 480 frames (10 ms) from 995 ms, resume at 1000 ms -> keep last 240 frames only */
    int16_t pkt[480];
    memset(pkt, 0, sizeof(pkt));
    pkt[100] = 25000; /* impulse A inside pause (first half) */
    pkt[300] = 12000; /* impulse B after resume (second half, index 60 in trimmed) */
    assert(rec_trim_pause_packet_hns(480, 48000, 995LL * 10000LL, resume_hns, &skip_f, &keep_f, &adj_hns) == 1);
    assert(skip_f == 240 && keep_f == 240 && adj_hns == resume_hns);
    const int16_t *trimmed = pkt + skip_f;
    bool saw_a = false, saw_b = false;
    for (int64_t i = 0; i < keep_f; i++) {
      if (trimmed[i] == 25000) saw_a = true;
      if (trimmed[i] == 12000) saw_b = true;
    }
    assert(!saw_a && saw_b);

    FILE *fp = tmpfile();
    assert(fp != nullptr);
    RecMicTimeline tl;
    rec_mic_timeline_init(&tl, fp);
    assert(rec_mic_timeline_write(&tl, 0, trimmed, (size_t)keep_f) == 240);
    assert(tl.written_frames == 240);
    fclose(fp);

    /* (c) rec_trim_stereo_pcm_hns 10 us before start_hns -> ceiling skip_f == 1 */
    int64_t s_skip = 0, s_keep = 0, s_rel = 0;
    assert(rec_trim_stereo_pcm_hns(480, 10000000LL - 100LL, 10000000LL, 20000000LL, &s_skip, &s_keep, &s_rel) == 1);
    assert(s_skip == 1 && s_keep == 479);

    /* (d) Stateless untimed packet drop window after resume (resume=2000ms, pkt_dur=10ms -> guard=20ms) */
    int64_t r2 = 2000LL * 10000LL;
    int64_t d10 = 10LL * 10000LL;
    assert(rec_drop_untimed_after_resume_hns(2001LL * 10000LL, r2, d10) == 1);
    assert(rec_drop_untimed_after_resume_hns(2011LL * 10000LL, r2, d10) == 1);
    assert(rec_drop_untimed_after_resume_hns(2025LL * 10000LL, r2, d10) == 0);
    assert(rec_drop_untimed_after_resume_hns(60000LL * 10000LL, r2, d10) == 0);
  }
}

static void nv12_pack_and_scale() {
  /* Coded padding 192x96 -> display 166x84: UV starts at dec_h * pitch (96 * 192), not 84 * 192. */
  const int dec_w = 192, dec_h = 96, dst_w = 166, dst_h = 84;
  const size_t pitch = 192;
  std::vector<uint8_t> src(pitch * (size_t)(dec_h + dec_h / 2), 0xCC);
  for (int y = 0; y < dec_h; y++) {
    for (int x = 0; x < dec_w; x++) {
      src[(size_t)y * pitch + (size_t)x] = (uint8_t)((x + y * 3) & 0xFF);
    }
  }
  for (int y = 0; y < dec_h / 2; y++) {
    for (int x = 0; x < dec_w; x += 2) {
      size_t off = (size_t)dec_h * pitch + (size_t)y * pitch + (size_t)x;
      src[off + 0] = (uint8_t)(40 + (x / 2 + y) % 180);
      src[off + 1] = (uint8_t)(60 + (x / 2 + y * 2) % 180);
    }
  }
  std::vector<uint8_t> dst((size_t)dst_w * (size_t)dst_h * 3 / 2, 0);
  assert(rec_pack_nv12(src.data(), pitch, dec_w, dec_h, src.size(), dst_w, dst_h, dst.data()) == 1);
  for (int y = 0; y < dst_h; y++) {
    for (int x = 0; x < dst_w; x++) {
      assert(dst[(size_t)y * (size_t)dst_w + (size_t)x] == (uint8_t)((x + y * 3) & 0xFF));
    }
  }
  const uint8_t *duv = dst.data() + (size_t)dst_w * (size_t)dst_h;
  for (int y = 0; y < dst_h / 2; y++) {
    for (int x = 0; x < dst_w; x += 2) {
      assert(duv[(size_t)y * (size_t)dst_w + (size_t)x + 0] == (uint8_t)(40 + (x / 2 + y) % 180));
      assert(duv[(size_t)y * (size_t)dst_w + (size_t)x + 1] == (uint8_t)(60 + (x / 2 + y * 2) % 180));
    }
  }
  /* Truncated buffer must be rejected. */
  size_t exact_need = (size_t)dec_h * pitch + (size_t)(dst_h / 2 - 1) * pitch + (size_t)dst_w;
  assert(rec_pack_nv12(src.data(), pitch, dec_w, dec_h, exact_need, dst_w, dst_h, dst.data()) == 1);
  assert(rec_pack_nv12(src.data(), pitch, dec_w, dec_h, exact_need - 1, dst_w, dst_h, dst.data()) == 0);
  /* Odd dimensions or too-small pitch must be rejected. */
  assert(rec_pack_nv12(src.data(), pitch, dec_w, dec_h, src.size(), 165, 84, dst.data()) == 0);
  assert(rec_pack_nv12(src.data(), 100, dec_w, dec_h, src.size(), dst_w, dst_h, dst.data()) == 0);
  /* Decoded surface smaller than dst fills remaining area with limited-range neutral (Y=16, UV=128). */
  std::vector<uint8_t> small_src(4 * (4 + 2), 200);
  std::vector<uint8_t> big_dst(8 * 8 * 3 / 2, 0);
  assert(rec_pack_nv12(small_src.data(), 4, 4, 4, small_src.size(), 8, 8, big_dst.data()) == 1);
  assert(big_dst[0] == 200 && big_dst[7] == 16 && big_dst[7 * 8 + 7] == 16);
  assert(big_dst[64 + 0] == 200 && big_dst[64 + 6] == 128 && big_dst[64 + 3 * 8 + 7] == 128);
  /* NV12 scaling preserves Y and interleaved UV pairs. */
  std::vector<uint8_t> s_in(4 * 4 * 3 / 2);
  memset(s_in.data(), 80, 16);
  for (int i = 0; i < 4; i++) {
    s_in[16 + (size_t)i * 2 + 0] = 90;
    s_in[16 + (size_t)i * 2 + 1] = 170;
  }
  std::vector<uint8_t> s_out(2 * 2 * 3 / 2, 0);
  assert(rec_scale_nv12(s_in.data(), 4, 4, s_out.data(), 2, 2) == 1);
  assert(s_out[0] == 80 && s_out[3] == 80 && s_out[4] == 90 && s_out[5] == 170);
  assert(rec_scale_nv12(s_in.data(), 4, 4, s_out.data(), 3, 2) == 0);
}

static void click_glass_fx() {
  RecClickEvent expired = {100.0f, 100.0f, REC_CLICK_DUR_S, 0};
  int dx0 = -1, dy0 = -1, dx1 = -1, dy1 = -1;
  assert(rec_click_dirty_rect(&expired, 1, 1.0f, 320, 240, &dx0, &dy0, &dx1, &dy1) == 0);

  RecClickEvent active = {120.0f, 110.0f, 0.14f, 0};
  assert(rec_click_dirty_rect(&active, 1, 1.5f, 320, 240, &dx0, &dy0, &dx1, &dy1) == 1);
  assert((dx0 & 1) == 0 && (dy0 & 1) == 0 && (dx1 & 1) == 0 && (dy1 & 1) == 0);
  assert(dx0 >= 0 && dy0 >= 0 && dx1 <= 320 && dy1 <= 240 && dx1 > dx0 && dy1 > dy0);

  const int rw = 240, rh = 200, pitch = rw * 4;
  std::vector<uint8_t> src((size_t)pitch * rh, 255);
  for (int y = 0; y < rh; y++) {
    for (int x = 0; x < rw; x++) {
      uint8_t *p = src.data() + (size_t)y * pitch + (size_t)x * 4;
      bool stripe = ((x / 8) % 2) == 0;
      p[0] = stripe ? 235 : 30;
      p[1] = stripe ? 130 : 35;
      p[2] = stripe ? 45 : 42;
      p[3] = 255;
    }
  }
  std::vector<uint8_t> dst = src;
  RecClickEvent left = {120.0f, 100.0f, 0.15f, 0};
  assert(rec_click_apply_rgba_cpu(src.data(), dst.data(), pitch, rw, rh, 1, &left, 1, 1.0f) == 1);
  assert(memcmp(src.data(), dst.data(), 4 * 4) == 0);
  int diff_px = 0, disp_px = 0;
  for (int y = 60; y < 140; y++) {
    for (int x = 80; x < 160; x++) {
      const uint8_t *a = src.data() + (size_t)y * pitch + (size_t)x * 4;
      const uint8_t *b = dst.data() + (size_t)y * pitch + (size_t)x * 4;
      if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2]) diff_px++;
      if (abs((int)b[2] - (int)b[0]) != abs((int)a[2] - (int)a[0])) disp_px++;
    }
  }
  assert(diff_px > 200 && disp_px > 50);

  std::vector<uint8_t> dst_r = src;
  RecClickEvent right = {120.0f, 100.0f, 0.15f, 2};
  assert(rec_click_apply_rgba_cpu(src.data(), dst_r.data(), pitch, rw, rh, 1, &right, 1, 1.0f) == 1);
  assert(memcmp(dst.data(), dst_r.data(), dst.size()) != 0);

  std::vector<uint8_t> ny((size_t)rw * rh, 120);
  std::vector<uint8_t> nuv((size_t)rw * (rh / 2), 128);
  for (int y = 0; y < rh; y++) {
    for (int x = 0; x < rw; x++) ny[(size_t)y * rw + (size_t)x] = ((x / 8) % 2) ? 210 : 40;
  }
  std::vector<uint8_t> oy = ny, ouv = nuv;
  assert(rec_click_apply_nv12_cpu(ny.data(), rw, nuv.data(), rw, oy.data(), rw, ouv.data(), rw, rw, rh, &right, 1, 1.0f) == 1);
  assert(oy[0] == ny[0] && ouv[0] == nuv[0]);
  int y_diff = 0, uv_diff = 0;
  for (size_t i = 0; i < ny.size(); i++) {
    assert(oy[i] >= 16 && oy[i] <= 235);
    if (oy[i] != ny[i]) y_diff++;
  }
  for (size_t i = 0; i < nuv.size(); i++) {
    assert(ouv[i] >= 16 && ouv[i] <= 240);
    if (ouv[i] != nuv[i]) uv_diff++;
  }
  assert(y_diff > 200 && uv_diff > 50);
}

extern "C" int ps_record_shared_test() {
  dimensions();
  obus();
  nv12_pack_and_scale();
  click_glass_fx();
  audio_mix_and_monitor();
  mp4_mux_tests();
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
