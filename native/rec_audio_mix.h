#pragma once
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define REC_AUDIO_RATE 48000
#define REC_AUDIO_SNAP_FRAMES 480 /* +-10 ms at 48 kHz */

#define REC_AUDIO_MODE_MERGE 0
#define REC_AUDIO_MODE_SEPARATE 1
#define REC_AUDIO_MODE_MIC_ONLY 2
#define REC_AUDIO_MODE_SYS_ONLY 3
#define REC_AUDIO_MODE_MUTE 4

#define REC_MIC_STATUS_NORMAL 0
#define REC_MIC_STATUS_SILENT 1
#define REC_MIC_STATUS_LOST 2

#define REC_MIC_SILENCE_DBFS (-70.0)
#define REC_MIC_INIT_SILENCE_MS 3000
#define REC_MIC_AFTER_SOUND_SILENCE_MS 10000
#define REC_MIC_RECOVER_MS 200
#define REC_MIC_LOST_MS 2000
#define REC_MIC_INIT_SILENCE_FRAMES ((int64_t)REC_MIC_INIT_SILENCE_MS * (REC_AUDIO_RATE / 1000))
#define REC_MIC_AFTER_SOUND_SILENCE_FRAMES ((int64_t)REC_MIC_AFTER_SOUND_SILENCE_MS * (REC_AUDIO_RATE / 1000))
#define REC_MIC_RECOVER_FRAMES ((int64_t)REC_MIC_RECOVER_MS * (REC_AUDIO_RATE / 1000))

/* Overflow-safe conversion of QPC ticks to 100-nanosecond units (hns). */
static inline int64_t rec_ticks_to_hns(int64_t ticks, int64_t qpf) {
  if (qpf <= 0) return 0;
  if (qpf == 10000000LL) return ticks;
  int64_t sec = ticks / qpf;
  int64_t rem = ticks % qpf;
  return sec * 10000000LL + (rem * 10000000LL) / qpf;
}

/* Sample-accurate trim of a 48 kHz stereo S16 packet against [start_hns, end_hns).
 * Uses ceiling rounding at start_hns to guarantee zero pre-start leakage.
 * Returns 1 if any frames fall inside the range (setting out_skip_frames, out_keep_frames, out_rel_ts_hns),
 * or 0 if the entire packet lies outside [start_hns, end_hns).
 */
static inline int rec_trim_stereo_pcm_hns(int64_t total_frames, int64_t pkt_ts_hns, int64_t start_hns,
                                          int64_t end_hns, int64_t *out_skip_frames, int64_t *out_keep_frames,
                                          int64_t *out_rel_ts_hns) {
  if (total_frames <= 0 || end_hns <= start_hns) return 0;
  int64_t dur_hns = (total_frames * 10000000LL) / REC_AUDIO_RATE;
  if (pkt_ts_hns + dur_hns <= start_hns || pkt_ts_hns >= end_hns) return 0;
  int64_t skip_f = 0;
  if (pkt_ts_hns < start_hns) {
    skip_f = ((start_hns - pkt_ts_hns) * REC_AUDIO_RATE + 9999999LL) / 10000000LL;
    if (skip_f >= total_frames) return 0;
  }
  int64_t keep_f = total_frames - skip_f;
  if (pkt_ts_hns + dur_hns > end_hns) {
    int64_t max_end_f = ((end_hns - pkt_ts_hns) * REC_AUDIO_RATE) / 10000000LL;
    if (max_end_f < skip_f) max_end_f = skip_f;
    if (max_end_f - skip_f < keep_f) keep_f = max_end_f - skip_f;
  }
  if (keep_f <= 0) return 0;
  int64_t first_kept_hns = pkt_ts_hns + (skip_f * 10000000LL) / REC_AUDIO_RATE;
  int64_t rel_ts = (first_kept_hns > start_hns) ? (first_kept_hns - start_hns) : 0;
  if (out_skip_frames) *out_skip_frames = skip_f;
  if (out_keep_frames) *out_keep_frames = keep_f;
  if (out_rel_ts_hns) *out_rel_ts_hns = rel_ts;
  return 1;
}

/* Trim an audio packet that may straddle a pause->resume boundary (in 100ns units).
 * Uses ceiling rounding so zero samples from inside the paused interval leak after resume.
 * Returns 1 if frames remain (setting out_skip_frames, out_keep_frames, out_adj_hns), or 0 to drop the packet.
 */
static inline int rec_trim_pause_packet_hns(int64_t total_frames, int64_t rate, int64_t pkt_hns,
                                            int64_t resume_hns, int64_t *out_skip_frames,
                                            int64_t *out_keep_frames, int64_t *out_adj_hns) {
  if (total_frames <= 0 || rate <= 0) return 0;
  if (resume_hns <= 0 || pkt_hns >= resume_hns) {
    if (out_skip_frames) *out_skip_frames = 0;
    if (out_keep_frames) *out_keep_frames = total_frames;
    if (out_adj_hns) *out_adj_hns = pkt_hns;
    return 1;
  }
  int64_t dur_hns = (total_frames * 10000000LL) / rate;
  if (pkt_hns + dur_hns <= resume_hns) return 0;
  int64_t skip_f = ((resume_hns - pkt_hns) * rate + 9999999LL) / 10000000LL;
  if (skip_f >= total_frames) return 0;
  if (out_skip_frames) *out_skip_frames = skip_f;
  if (out_keep_frames) *out_keep_frames = total_frames - skip_f;
  if (out_adj_hns) *out_adj_hns = resume_hns;
  return 1;
}

/* Drop an untimed packet (TIMESTAMP_ERROR / qpc_pos == 0) only while it could still
 * contain samples captured before resume_hns (packet duration + 10 ms jitter margin).
 */
static inline int rec_drop_untimed_after_resume_hns(int64_t now_hns, int64_t resume_hns,
                                                    int64_t pkt_dur_hns) {
  if (resume_hns <= 0) return 0;
  return (now_hns - resume_hns) < (pkt_dur_hns + 100000LL);
}

/* Sanity-clamp packet PTS (us) against wall/recording fallback (us): if drift exceeds +-5 s, use fallback. */
static inline int64_t rec_clamp_mic_pts_us(int64_t pts_us, int64_t fallback_us) {
  int64_t diff = pts_us - fallback_us;
  if (diff > 5000000LL || diff < -5000000LL) return fallback_us;
  return pts_us;
}

static inline int16_t rec_sat_s16(int32_t v) {
  if (v > 32767) return 32767;
  if (v < -32768) return -32768;
  return (int16_t)v;
}

static inline int16_t rec_float_to_s16(float v) {
  if (v >= 1.0f) return 32767;
  if (v <= -1.0f) return -32768;
  float scaled = v * 32767.0f;
  return (int16_t)(scaled >= 0.0f ? (scaled + 0.5f) : (scaled - 0.5f));
}

/* Peak dBFS of mono 16-bit PCM; returns -120.0 for silence or empty input. */
static inline double rec_mic_peak_dbfs(const int16_t *samples, size_t frame_count) {
  if (!samples || frame_count == 0) return -120.0;
  int32_t peak = 0;
  for (size_t i = 0; i < frame_count; i++) {
    int32_t s = (int32_t)samples[i];
    if (s < 0) s = -s;
    if (s > peak) peak = s;
  }
  if (peak <= 0) return -120.0;
  return 20.0 * log10((double)peak / 32768.0);
}

/* Normalized 0..1 level for the recording bar's mic meter. */
static inline double rec_mic_level_norm(double dbfs) {
  if (dbfs <= -65.0) return 0.0;
  if (dbfs >= -6.0) return 1.0;
  return (dbfs + 65.0) / 59.0;
}

/* Two-stage silence and disconnect detector for live microphone monitoring. */
typedef struct {
  int had_sound;
  int status; /* REC_MIC_STATUS_* */
  int64_t silent_frames;
  int64_t loud_frames;
  int64_t silent_ms;
  int64_t loud_ms;
  int64_t last_packet_ms;
  int64_t lost_at_ms; /* -1 if never lost */
  double level;
} RecMicMonitor;

static inline void rec_mic_monitor_init(RecMicMonitor *m) {
  if (!m) return;
  memset(m, 0, sizeof(*m));
  m->last_packet_ms = -1;
  m->lost_at_ms = -1;
}

static inline void rec_mic_monitor_on_packet(RecMicMonitor *m, int64_t rec_ms, const int16_t *samples,
                                             size_t frame_count, int paused) {
  if (!m) return;
  if (paused) {
    m->level = 0.0;
    return;
  }
  if (rec_ms < 0) rec_ms = 0;
  m->last_packet_ms = rec_ms;
  if (m->status == REC_MIC_STATUS_LOST) {
    m->status = REC_MIC_STATUS_NORMAL;
    m->silent_frames = 0;
    m->loud_frames = 0;
    m->silent_ms = 0;
    m->loud_ms = 0;
  }
  int64_t frames = (int64_t)frame_count;
  double dbfs = rec_mic_peak_dbfs(samples, frame_count);
  m->level = rec_mic_level_norm(dbfs);
  if (dbfs >= REC_MIC_SILENCE_DBFS) {
    m->had_sound = 1;
    m->silent_frames = 0;
    m->silent_ms = 0;
    if (m->status == REC_MIC_STATUS_SILENT) {
      m->loud_frames += frames;
      m->loud_ms = (m->loud_frames * 1000) / REC_AUDIO_RATE;
      if (m->loud_frames >= REC_MIC_RECOVER_FRAMES) {
        m->status = REC_MIC_STATUS_NORMAL;
        m->loud_frames = 0;
        m->loud_ms = 0;
      }
    } else {
      m->loud_frames = 0;
      m->loud_ms = 0;
    }
  } else {
    m->loud_frames = 0;
    m->loud_ms = 0;
    m->silent_frames += frames;
    m->silent_ms = (m->silent_frames * 1000) / REC_AUDIO_RATE;
    int64_t thresh = m->had_sound ? REC_MIC_AFTER_SOUND_SILENCE_FRAMES : REC_MIC_INIT_SILENCE_FRAMES;
    if (m->silent_frames >= thresh) {
      m->status = REC_MIC_STATUS_SILENT;
    }
  }
}

static inline void rec_mic_monitor_tick(RecMicMonitor *m, int64_t rec_ms, int paused) {
  if (!m) return;
  if (paused) {
    m->level = 0.0;
    return;
  }
  if (rec_ms < 0) rec_ms = 0;
  int64_t ref = m->last_packet_ms >= 0 ? m->last_packet_ms : 0;
  if (rec_ms - ref >= REC_MIC_LOST_MS) {
    if (m->status != REC_MIC_STATUS_LOST) {
      m->status = REC_MIC_STATUS_LOST;
      if (m->lost_at_ms < 0) m->lost_at_ms = rec_ms;
    }
    m->level = 0.0;
  }
}

static inline void rec_mic_monitor_mark_lost(RecMicMonitor *m, int64_t rec_ms) {
  if (!m) return;
  if (rec_ms < 0) rec_ms = 0;
  m->status = REC_MIC_STATUS_LOST;
  if (m->lost_at_ms < 0) m->lost_at_ms = rec_ms;
  m->level = 0.0;
}

/* Timeline placer for raw 48 kHz mono 16-bit LE PCM sidecar file. */
typedef struct {
  FILE *fp;
  int64_t written_frames;
  int failed;
} RecMicTimeline;

static inline void rec_mic_timeline_init(RecMicTimeline *tl, FILE *fp) {
  if (!tl) return;
  tl->fp = fp;
  tl->written_frames = 0;
  tl->failed = 0;
}

static inline int rec_mic_timeline_write_zeros(RecMicTimeline *tl, int64_t count) {
  if (!tl || !tl->fp || tl->failed || count <= 0) return !tl || !tl->failed;
  static const int16_t zeros[2048] = {0};
  while (count > 0) {
    size_t chunk = (count > 2048) ? 2048 : (size_t)count;
    if (fwrite(zeros, sizeof(int16_t), chunk, tl->fp) != chunk) {
      tl->failed = 1;
      return 0;
    }
    tl->written_frames += (int64_t)chunk;
    count -= (int64_t)chunk;
  }
  return 1;
}

/* Place a 48 kHz mono S16 packet at timestamp pts_us (microseconds from recording start, pause-adjusted).
 * - Trims leading samples if pts_us < 0
 * - Snaps within +-10 ms (480 frames) to written_frames
 * - Zero-fills gaps > +10 ms
 * - Drops overlapping frames < -10 ms
 * Returns number of payload frames written (excluding gap fill), or -1 on IO error.
 */
static inline int64_t rec_mic_timeline_write(RecMicTimeline *tl, int64_t pts_us, const int16_t *samples,
                                             size_t frame_count) {
  if (!tl || !tl->fp || tl->failed) return -1;
  if (!samples || frame_count == 0) return 0;

  int64_t target = (pts_us >= 0) ? ((pts_us * REC_AUDIO_RATE + 500000) / 1000000)
                                 : ((pts_us * REC_AUDIO_RATE - 500000) / 1000000);
  if (target < 0) {
    int64_t skip = -target;
    if ((uint64_t)skip >= (uint64_t)frame_count) return 0;
    samples += skip;
    frame_count -= (size_t)skip;
    target = 0;
  }

  int64_t diff = target - tl->written_frames;
  if (diff > REC_AUDIO_SNAP_FRAMES) {
    if (!rec_mic_timeline_write_zeros(tl, diff)) return -1;
  } else if (diff < -REC_AUDIO_SNAP_FRAMES) {
    int64_t drop = -diff;
    if ((uint64_t)drop >= (uint64_t)frame_count) return 0;
    samples += drop;
    frame_count -= (size_t)drop;
  }

  if (fwrite(samples, sizeof(int16_t), frame_count, tl->fp) != frame_count) {
    tl->failed = 1;
    return -1;
  }
  tl->written_frames += (int64_t)frame_count;
  return (int64_t)frame_count;
}

/* Pad sidecar file with silence up to target_ms if shorter. */
static inline int rec_mic_timeline_pad_to_ms(RecMicTimeline *tl, int64_t target_ms) {
  if (!tl || !tl->fp || tl->failed || target_ms <= 0) return !tl || !tl->failed;
  int64_t want = (target_ms * REC_AUDIO_RATE) / 1000;
  if (want > tl->written_frames) {
    return rec_mic_timeline_write_zeros(tl, want - tl->written_frames);
  }
  return 1;
}

/* Mix 48 kHz stereo system PCM (interleaved L,R) and 48 kHz mono mic PCM (upmixed centered)
 * into interleaved stereo S16 output with int32 saturation.
 * Either sys or mic may be NULL or shorter than out_frames (missing frames are treated as silence).
 */
static inline void rec_mix_stereo_s16(int16_t *out_stereo, size_t out_frames, const int16_t *sys_stereo,
                                      size_t sys_frames, const int16_t *mic_mono, size_t mic_frames, int mode) {
  if (!out_stereo || out_frames == 0) return;
  int use_sys = (mode == REC_AUDIO_MODE_MERGE || mode == REC_AUDIO_MODE_SYS_ONLY);
  int use_mic = (mode == REC_AUDIO_MODE_MERGE || mode == REC_AUDIO_MODE_MIC_ONLY || mode == REC_AUDIO_MODE_SEPARATE);
  for (size_t i = 0; i < out_frames; i++) {
    int32_t l = 0, r = 0;
    if (use_sys && sys_stereo && i < sys_frames) {
      l += (int32_t)sys_stereo[i * 2 + 0];
      r += (int32_t)sys_stereo[i * 2 + 1];
    }
    if (use_mic && mic_mono && i < mic_frames) {
      int32_t m = (int32_t)mic_mono[i];
      l += m;
      r += m;
    }
    out_stereo[i * 2 + 0] = rec_sat_s16(l);
    out_stereo[i * 2 + 1] = rec_sat_s16(r);
  }
}

/* Streaming reader for trimmed slice [start_ms, end_ms) of the mono S16 sidecar file. */
typedef struct {
  FILE *fp;
  int64_t pos_frames;
  int64_t end_frames;
  int64_t file_frames;
  int failed;
} RecMicPcmReader;

static inline int rec_mic_seek64(FILE *fp, int64_t off, int origin) {
#ifdef _WIN32
  return _fseeki64(fp, (__int64)off, origin) == 0;
#else
  return fseeko(fp, (off_t)off, origin) == 0;
#endif
}

static inline int64_t rec_mic_tell64(FILE *fp) {
#ifdef _WIN32
  return (int64_t)_ftelli64(fp);
#else
  return (int64_t)ftello(fp);
#endif
}

static inline int rec_mic_reader_init(RecMicPcmReader *r, FILE *fp, int64_t start_ms, int64_t end_ms) {
  if (!r) return 0;
  memset(r, 0, sizeof(*r));
  if (!fp) return 0;
  r->fp = fp;
  if (!rec_mic_seek64(fp, 0, SEEK_END)) {
    r->failed = 1;
    return 0;
  }
  int64_t sz = rec_mic_tell64(fp);
  if (sz < 0) {
    r->failed = 1;
    return 0;
  }
  r->file_frames = sz / 2;
  int64_t s = start_ms > 0 ? (start_ms * REC_AUDIO_RATE) / 1000 : 0;
  int64_t e = end_ms > 0 ? (end_ms * REC_AUDIO_RATE) / 1000 : r->file_frames;
  if (e < s) e = s;
  r->pos_frames = s;
  r->end_frames = e;
  if (s < r->file_frames) {
    if (!rec_mic_seek64(fp, s * 2, SEEK_SET)) {
      r->failed = 1;
      return 0;
    }
  }
  return 1;
}

/* Read up to want_frames mono S16 samples within [start_ms, end_ms). Zero-fills past file EOF up to end_frames.
 * Returns number of frames produced (0 when pos_frames >= end_frames or on IO error).
 */
static inline size_t rec_mic_reader_read(RecMicPcmReader *r, int16_t *out_mono, size_t want_frames) {
  if (!r || !out_mono || want_frames == 0 || r->failed || r->pos_frames >= r->end_frames) return 0;
  int64_t avail = r->end_frames - r->pos_frames;
  size_t n = ((int64_t)want_frames > avail) ? (size_t)avail : want_frames;
  size_t got = 0;
  if (r->fp && r->pos_frames < r->file_frames) {
    int64_t file_rem = r->file_frames - r->pos_frames;
    size_t to_read = ((int64_t)n > file_rem) ? (size_t)file_rem : n;
    got = fread(out_mono, sizeof(int16_t), to_read, r->fp);
    if (got < to_read && ferror(r->fp)) {
      r->failed = 1;
      return 0;
    }
  }
  if (got < n) {
    memset(out_mono + got, 0, (n - got) * sizeof(int16_t));
  }
  r->pos_frames += (int64_t)n;
  return n;
}

#ifdef __cplusplus
}
#endif
