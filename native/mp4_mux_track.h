#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

/* Minimal, strict ISO BMFF (MP4) second-audio-track appender.
 * Appends the first `trak` box and `mdat` payload from `m4a_fp` into `main_fp`, writing the result to `out_fp`:
 * - Updates `mvhd.next_track_id` and `tkhd.track_id` of the appended track
 * - Rescales `tkhd.duration` when `m4a` and `main` `mvhd.timescale` differ
 * - Rewrites `stco` / `co64` chunk offsets for both `main` tracks (if `mdat` moved) and the appended track,
 *   automatically promoting `stco` to `co64` if any offset exceeds UINT32_MAX
 * - Rejects truncated, zero-size-invalid, or malformed inputs without partial silent corruption.
 */

namespace mp4mux {

static inline uint32_t read_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint64_t read_be64(const uint8_t *p) {
  return ((uint64_t)read_be32(p) << 32) | (uint64_t)read_be32(p + 4);
}

static inline void write_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)(v & 0xFF);
}

static inline void write_be64(uint8_t *p, uint64_t v) {
  write_be32(p, (uint32_t)(v >> 32));
  write_be32(p + 4, (uint32_t)(v & 0xFFFFFFFFu));
}

static inline bool tag_eq(const uint8_t type[4], const char *fourcc) {
  return type[0] == (uint8_t)fourcc[0] && type[1] == (uint8_t)fourcc[1] && type[2] == (uint8_t)fourcc[2] &&
         type[3] == (uint8_t)fourcc[3];
}

struct TopBox {
  uint64_t offset;
  uint64_t size;
  uint64_t header_size;
  uint8_t type[4];
  bool size_zero;
};

typedef bool (*CancelFn)(void *ctx);

static inline bool seek64(FILE *fp, uint64_t off) {
#ifdef _WIN32
  return _fseeki64(fp, (__int64)off, SEEK_SET) == 0;
#else
  return fseeko(fp, (off_t)off, SEEK_SET) == 0;
#endif
}

static inline bool file_size64(FILE *fp, uint64_t &out_size) {
#ifdef _WIN32
  if (_fseeki64(fp, 0, SEEK_END) != 0) return false;
  __int64 sz = _ftelli64(fp);
#else
  if (fseeko(fp, 0, SEEK_END) != 0) return false;
  off_t sz = ftello(fp);
#endif
  if (sz < 0) return false;
  out_size = (uint64_t)sz;
  return true;
}

static inline bool parse_top_boxes(FILE *fp, uint64_t fsize, std::vector<TopBox> &boxes) {
  boxes.clear();
  uint64_t pos = 0;
  while (pos < fsize) {
    if (fsize - pos < 8) return false;
    if (!seek64(fp, pos)) return false;
    uint8_t hdr[16];
    if (fread(hdr, 1, 8, fp) != 8) return false;
    uint64_t sz = read_be32(hdr);
    uint64_t hsz = 8;
    bool sz_zero = false;
    if (sz == 1) {
      if (fsize - pos < 16) return false;
      if (fread(hdr + 8, 1, 8, fp) != 8) return false;
      sz = read_be64(hdr + 8);
      hsz = 16;
      if (sz < 16) return false;
    } else if (sz == 0) {
      sz = fsize - pos;
      sz_zero = true;
    } else if (sz < 8) {
      return false;
    }
    if (sz > fsize - pos) return false;
    TopBox b;
    b.offset = pos;
    b.size = sz;
    b.header_size = hsz;
    b.size_zero = sz_zero;
    memcpy(b.type, hdr + 4, 4);
    boxes.push_back(b);
    pos += sz;
  }
  return !boxes.empty();
}

static inline bool read_box_bytes(FILE *fp, const TopBox &b, std::vector<uint8_t> &out) {
  if (b.size > (1ULL << 28)) return false; /* reject >256MB moov */
  out.resize((size_t)b.size);
  if (!seek64(fp, b.offset)) return false;
  return fread(out.data(), 1, (size_t)b.size, fp) == (size_t)b.size;
}

static inline bool copy_range(FILE *src, uint64_t off, uint64_t len, FILE *dst, CancelFn cancel_fn = nullptr,
                              void *cancel_ctx = nullptr, bool *out_cancelled = nullptr) {
  if (!seek64(src, off)) return false;
  uint8_t buf[65536];
  uint64_t rem = len;
  while (rem > 0) {
    if (cancel_fn && cancel_fn(cancel_ctx)) {
      if (out_cancelled) *out_cancelled = true;
      return false;
    }
    size_t chunk = rem > sizeof(buf) ? sizeof(buf) : (size_t)rem;
    if (fread(buf, 1, chunk, src) != chunk) return false;
    if (fwrite(buf, 1, chunk, dst) != chunk) return false;
    rem -= chunk;
  }
  return true;
}

static inline bool parse_mem_box(const uint8_t *data, size_t len, size_t pos, size_t &hdr_sz, size_t &box_sz,
                                 uint8_t type[4]) {
  if (pos + 8 > len) return false;
  uint64_t sz = read_be32(data + pos);
  hdr_sz = 8;
  if (sz == 1) {
    if (pos + 16 > len) return false;
    sz = read_be64(data + pos + 8);
    hdr_sz = 16;
    if (sz < 16) return false;
  } else if (sz == 0) {
    sz = (uint64_t)(len - pos);
  } else if (sz < 8) {
    return false;
  }
  if (sz > (uint64_t)(len - pos)) return false;
  box_sz = (size_t)sz;
  memcpy(type, data + pos + 4, 4);
  return true;
}

static inline void append_box(std::vector<uint8_t> &dst, const uint8_t type[4], const uint8_t *payload,
                              size_t payload_len) {
  uint64_t total = 8ULL + payload_len;
  size_t base = dst.size();
  if (total <= 0xFFFFFFFFULL) {
    dst.resize(base + 8 + payload_len);
    write_be32(dst.data() + base, (uint32_t)total);
    memcpy(dst.data() + base + 4, type, 4);
    if (payload_len > 0) memcpy(dst.data() + base + 8, payload, payload_len);
  } else {
    total = 16ULL + payload_len;
    dst.resize(base + 16 + payload_len);
    write_be32(dst.data() + base, 1);
    memcpy(dst.data() + base + 4, type, 4);
    write_be64(dst.data() + base + 8, total);
    if (payload_len > 0) memcpy(dst.data() + base + 16, payload, payload_len);
  }
}

static inline bool is_container_box(const uint8_t type[4]) {
  return tag_eq(type, "moov") || tag_eq(type, "trak") || tag_eq(type, "mdia") || tag_eq(type, "minf") ||
         tag_eq(type, "stbl") || tag_eq(type, "edts");
}

struct MvhdInfo {
  bool found = false;
  uint32_t timescale = 0;
  uint32_t next_track_id = 0;
};

static inline bool read_mvhd(const uint8_t *payload, size_t len, MvhdInfo &info) {
  if (len < 100) return false;
  uint8_t ver = payload[0];
  if (ver == 0) {
    if (len < 100) return false;
    info.timescale = read_be32(payload + 12);
    info.next_track_id = read_be32(payload + 96);
    info.found = true;
    return true;
  } else if (ver == 1) {
    if (len < 112) return false;
    info.timescale = read_be32(payload + 20);
    info.next_track_id = read_be32(payload + 108);
    info.found = true;
    return true;
  }
  return false;
}

static inline uint32_t scan_max_track_id(const uint8_t *moov_payload, size_t len) {
  uint32_t max_id = 0;
  size_t pos = 0;
  while (pos < len) {
    size_t hsz = 0, bsz = 0;
    uint8_t type[4];
    if (!parse_mem_box(moov_payload, len, pos, hsz, bsz, type)) break;
    if (tag_eq(type, "trak")) {
      size_t tp = pos + hsz, tend = pos + bsz;
      while (tp < tend) {
        size_t th = 0, tb = 0;
        uint8_t tt[4];
        if (!parse_mem_box(moov_payload, tend, tp, th, tb, tt)) break;
        if (tag_eq(tt, "tkhd") && tb - th >= 24) {
          const uint8_t *p = moov_payload + tp + th;
          uint32_t tid = (p[0] == 1 && tb - th >= 32) ? read_be32(p + 20) : read_be32(p + 12);
          if (tid > max_id) max_id = tid;
        }
        tp += tb;
      }
    }
    pos += bsz;
  }
  return max_id;
}

static inline uint64_t rescale_u64_safe(uint64_t v, uint32_t src_ts, uint32_t dst_ts) {
  if (src_ts == 0 || dst_ts == 0 || src_ts == dst_ts) return v;
  uint64_t q = v / src_ts;
  uint64_t r = v % src_ts;
  if (q > std::numeric_limits<uint64_t>::max() / dst_ts) return std::numeric_limits<uint64_t>::max();
  uint64_t hi = q * dst_ts;
  uint64_t lo = (r * dst_ts + src_ts / 2) / src_ts;
  return (lo > std::numeric_limits<uint64_t>::max() - hi) ? std::numeric_limits<uint64_t>::max() : (hi + lo);
}

/* Recursively rebuild a trak (or container) box, shifting stco/co64 offsets by `offset_delta`
 * and optionally rewriting tkhd.track_id and rescaling tkhd.duration / elst.segment_duration.
 */
static inline bool rebuild_box(const uint8_t *data, size_t len, int64_t offset_delta, uint32_t set_track_id,
                               uint32_t src_mvhd_ts, uint32_t dst_mvhd_ts, uint32_t set_next_track_id,
                               std::vector<uint8_t> &out) {
  size_t hsz = 0, bsz = 0;
  uint8_t type[4];
  if (!parse_mem_box(data, len, 0, hsz, bsz, type) || bsz != len) return false;
  const uint8_t *payload = data + hsz;
  size_t plen = bsz - hsz;

  if (tag_eq(type, "stco")) {
    if (plen < 8) return false;
    uint32_t count = read_be32(payload + 4);
    if (plen < 8 + (size_t)count * 4) return false;
    bool need_co64 = false;
    std::vector<uint64_t> offs(count);
    for (uint32_t i = 0; i < count; i++) {
      int64_t v = (int64_t)read_be32(payload + 8 + i * 4) + offset_delta;
      if (v < 0) return false;
      offs[i] = (uint64_t)v;
      if (offs[i] > 0xFFFFFFFFULL) need_co64 = true;
    }
    if (!need_co64) {
      std::vector<uint8_t> np(payload, payload + plen);
      for (uint32_t i = 0; i < count; i++) write_be32(np.data() + 8 + i * 4, (uint32_t)offs[i]);
      append_box(out, type, np.data(), np.size());
    } else {
      uint8_t co64_tag[4] = {'c', 'o', '6', '4'};
      std::vector<uint8_t> np(8 + (size_t)count * 8);
      memcpy(np.data(), payload, 8);
      for (uint32_t i = 0; i < count; i++) write_be64(np.data() + 8 + i * 8, offs[i]);
      append_box(out, co64_tag, np.data(), np.size());
    }
    return true;
  }

  if (tag_eq(type, "co64")) {
    if (plen < 8) return false;
    uint32_t count = read_be32(payload + 4);
    if (plen < 8 + (size_t)count * 8) return false;
    std::vector<uint8_t> np(payload, payload + plen);
    for (uint32_t i = 0; i < count; i++) {
      uint64_t cur = read_be64(payload + 8 + i * 8);
      uint64_t nv = 0;
      if (offset_delta < 0) {
        uint64_t dec = (uint64_t)(-(offset_delta + 1)) + 1ULL;
        if (dec > cur) return false;
        nv = cur - dec;
      } else {
        uint64_t inc = (uint64_t)offset_delta;
        if (inc > std::numeric_limits<uint64_t>::max() - cur) return false;
        nv = cur + inc;
      }
      write_be64(np.data() + 8 + i * 8, nv);
    }
    append_box(out, type, np.data(), np.size());
    return true;
  }

  if (tag_eq(type, "mvhd") && set_next_track_id != 0) {
    if (plen < 100) return false;
    std::vector<uint8_t> np(payload, payload + plen);
    if (np[0] == 0) {
      write_be32(np.data() + 96, set_next_track_id);
    } else if (np[0] == 1 && plen >= 112) {
      write_be32(np.data() + 108, set_next_track_id);
    } else {
      return false;
    }
    append_box(out, type, np.data(), np.size());
    return true;
  }

  if (tag_eq(type, "tkhd") && set_track_id != 0) {
    if (plen < 24) return false;
    std::vector<uint8_t> np(payload, payload + plen);
    if (np[0] == 0) {
      write_be32(np.data() + 12, set_track_id);
      if (src_mvhd_ts > 0 && dst_mvhd_ts > 0 && src_mvhd_ts != dst_mvhd_ts) {
        uint64_t dur = read_be32(np.data() + 20);
        uint64_t ndur = (dur * dst_mvhd_ts + src_mvhd_ts / 2) / src_mvhd_ts;
        write_be32(np.data() + 20, ndur > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (uint32_t)ndur);
      }
    } else if (np[0] == 1 && plen >= 36) {
      write_be32(np.data() + 20, set_track_id);
      if (src_mvhd_ts > 0 && dst_mvhd_ts > 0 && src_mvhd_ts != dst_mvhd_ts) {
        uint64_t dur = read_be64(np.data() + 28);
        write_be64(np.data() + 28, rescale_u64_safe(dur, src_mvhd_ts, dst_mvhd_ts));
      }
    } else {
      return false;
    }
    append_box(out, type, np.data(), np.size());
    return true;
  }

  if (tag_eq(type, "elst") && set_track_id != 0 && src_mvhd_ts > 0 && dst_mvhd_ts > 0 && src_mvhd_ts != dst_mvhd_ts) {
    if (plen < 8) return false;
    uint8_t ver = payload[0];
    uint32_t count = read_be32(payload + 4);
    size_t entry_sz = (ver == 1) ? 20 : (ver == 0 ? 12 : 0);
    if (entry_sz == 0 || plen < 8 + (size_t)count * entry_sz) return false;
    std::vector<uint8_t> np(payload, payload + plen);
    for (uint32_t i = 0; i < count; i++) {
      size_t off = 8 + (size_t)i * entry_sz;
      if (ver == 0) {
        uint64_t sd = read_be32(np.data() + off);
        uint64_t nsd = rescale_u64_safe(sd, src_mvhd_ts, dst_mvhd_ts);
        write_be32(np.data() + off, nsd > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (uint32_t)nsd);
      } else {
        uint64_t sd = read_be64(np.data() + off);
        write_be64(np.data() + off, rescale_u64_safe(sd, src_mvhd_ts, dst_mvhd_ts));
      }
    }
    append_box(out, type, np.data(), np.size());
    return true;
  }

  if (is_container_box(type)) {
    std::vector<uint8_t> children;
    size_t pos = 0;
    while (pos < plen) {
      size_t ch = 0, cb = 0;
      uint8_t ct[4];
      if (!parse_mem_box(payload, plen, pos, ch, cb, ct)) return false;
      if (!rebuild_box(payload + pos, cb, offset_delta, set_track_id, src_mvhd_ts, dst_mvhd_ts, set_next_track_id,
                       children))
        return false;
      pos += cb;
    }
    append_box(out, type, children.data(), children.size());
    return true;
  }

  append_box(out, type, payload, plen);
  return true;
}

static inline bool mp4_mux_append_audio_track_fp(FILE *main_fp, FILE *m4a_fp, FILE *out_fp,
                                                 CancelFn cancel_fn = nullptr, void *cancel_ctx = nullptr,
                                                 bool *out_cancelled = nullptr) {
  if (out_cancelled) *out_cancelled = false;
  if (!main_fp || !m4a_fp || !out_fp) return false;
  if (cancel_fn && cancel_fn(cancel_ctx)) {
    if (out_cancelled) *out_cancelled = true;
    return false;
  }
  uint64_t main_sz = 0, m4a_sz = 0;
  if (!file_size64(main_fp, main_sz) || !file_size64(m4a_fp, m4a_sz)) return false;
  if (main_sz < 16 || m4a_sz < 16) return false;

  std::vector<TopBox> main_boxes, m4a_boxes;
  if (!parse_top_boxes(main_fp, main_sz, main_boxes)) return false;
  if (!parse_top_boxes(m4a_fp, m4a_sz, m4a_boxes)) return false;

  int main_moov_idx = -1, main_mdat_idx = -1, main_mdat_cnt = 0;
  for (size_t i = 0; i < main_boxes.size(); i++) {
    if (main_boxes[i].size_zero) return false;
    if (tag_eq(main_boxes[i].type, "moov") && main_moov_idx < 0) main_moov_idx = (int)i;
    if (tag_eq(main_boxes[i].type, "mdat")) {
      if (main_mdat_idx < 0) main_mdat_idx = (int)i;
      main_mdat_cnt++;
    }
  }
  int m4a_moov_idx = -1, m4a_mdat_idx = -1, m4a_mdat_cnt = 0;
  for (size_t i = 0; i < m4a_boxes.size(); i++) {
    if (m4a_boxes[i].size_zero) return false;
    if (tag_eq(m4a_boxes[i].type, "moov") && m4a_moov_idx < 0) m4a_moov_idx = (int)i;
    if (tag_eq(m4a_boxes[i].type, "mdat")) {
      if (m4a_mdat_idx < 0) m4a_mdat_idx = (int)i;
      m4a_mdat_cnt++;
    }
  }
  if (main_moov_idx < 0 || main_mdat_idx < 0 || main_mdat_cnt != 1) return false;
  if (m4a_moov_idx < 0 || m4a_mdat_idx < 0 || m4a_mdat_cnt != 1) return false;

  std::vector<uint8_t> main_moov, m4a_moov;
  if (!read_box_bytes(main_fp, main_boxes[(size_t)main_moov_idx], main_moov)) return false;
  if (!read_box_bytes(m4a_fp, m4a_boxes[(size_t)m4a_moov_idx], m4a_moov)) return false;

  size_t mh = 0, mb = 0, ah = 0, ab = 0;
  uint8_t mt[4], at[4];
  if (!parse_mem_box(main_moov.data(), main_moov.size(), 0, mh, mb, mt) || mb != main_moov.size()) return false;
  if (!parse_mem_box(m4a_moov.data(), m4a_moov.size(), 0, ah, ab, at) || ab != m4a_moov.size()) return false;

  MvhdInfo main_mvhd, m4a_mvhd;
  size_t pos = mh;
  while (pos < mb) {
    size_t ch = 0, cb = 0;
    uint8_t ct[4];
    if (!parse_mem_box(main_moov.data(), mb, pos, ch, cb, ct)) return false;
    if (tag_eq(ct, "mvhd")) {
      if (!read_mvhd(main_moov.data() + pos + ch, cb - ch, main_mvhd)) return false;
    }
    pos += cb;
  }
  if (!main_mvhd.found || main_mvhd.timescale == 0) return false;

  size_t m4a_trak_pos = 0, m4a_trak_sz = 0;
  pos = ah;
  while (pos < ab) {
    size_t ch = 0, cb = 0;
    uint8_t ct[4];
    if (!parse_mem_box(m4a_moov.data(), ab, pos, ch, cb, ct)) return false;
    if (tag_eq(ct, "mvhd")) {
      if (!read_mvhd(m4a_moov.data() + pos + ch, cb - ch, m4a_mvhd)) return false;
    } else if (tag_eq(ct, "trak") && m4a_trak_sz == 0) {
      m4a_trak_pos = pos;
      m4a_trak_sz = cb;
    }
    pos += cb;
  }
  if (!m4a_mvhd.found || m4a_mvhd.timescale == 0 || m4a_trak_sz == 0) return false;

  uint32_t max_tid = scan_max_track_id(main_moov.data() + mh, mb - mh);
  if (max_tid >= std::numeric_limits<uint32_t>::max() - 1) return false;
  uint32_t new_tid = main_mvhd.next_track_id > max_tid ? main_mvhd.next_track_id : (max_tid + 1);
  if (new_tid == 0 || new_tid >= std::numeric_limits<uint32_t>::max()) return false;

  /* Write all non-moov top-level boxes from main_fp first so main_mdat is placed cleanly. */
  uint64_t out_pos = 0;
  uint64_t new_main_mdat_off = 0;
  for (size_t i = 0; i < main_boxes.size(); i++) {
    if ((int)i == main_moov_idx) continue;
    if ((int)i == main_mdat_idx) new_main_mdat_off = out_pos;
    if (!copy_range(main_fp, main_boxes[i].offset, main_boxes[i].size, out_fp, cancel_fn, cancel_ctx, out_cancelled))
      return false;
    out_pos += main_boxes[i].size;
  }
  int64_t main_delta = (int64_t)new_main_mdat_off - (int64_t)main_boxes[(size_t)main_mdat_idx].offset;

  /* Append m4a's mdat box directly after main's boxes. */
  const TopBox &amdat = m4a_boxes[(size_t)m4a_mdat_idx];
  uint64_t new_m4a_mdat_off = out_pos;
  if (!copy_range(m4a_fp, amdat.offset, amdat.size, out_fp, cancel_fn, cancel_ctx, out_cancelled)) return false;
  out_pos += amdat.size;
  int64_t m4a_delta = (int64_t)new_m4a_mdat_off - (int64_t)amdat.offset;

  /* Rebuild main's moov children (patching mvhd.next_track_id and any stco/co64 if main's mdat moved). */
  std::vector<uint8_t> moov_children;
  pos = mh;
  while (pos < mb) {
    size_t ch = 0, cb = 0;
    uint8_t ct[4];
    if (!parse_mem_box(main_moov.data(), mb, pos, ch, cb, ct)) return false;
    if (!rebuild_box(main_moov.data() + pos, cb, main_delta, 0, 0, 0, new_tid + 1, moov_children)) return false;
    pos += cb;
  }

  /* Rebuild m4a's trak box with new_tid and shifted stco/co64 offsets, then append to moov. */
  if (!rebuild_box(m4a_moov.data() + m4a_trak_pos, m4a_trak_sz, m4a_delta, new_tid, m4a_mvhd.timescale,
                   main_mvhd.timescale, 0, moov_children))
    return false;

  std::vector<uint8_t> final_moov;
  uint8_t moov_tag[4] = {'m', 'o', 'o', 'v'};
  append_box(final_moov, moov_tag, moov_children.data(), moov_children.size());
  if (fwrite(final_moov.data(), 1, final_moov.size(), out_fp) != final_moov.size()) return false;
  return fflush(out_fp) == 0;
}

} /* namespace mp4mux */
