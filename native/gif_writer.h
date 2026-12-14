#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __cplusplus
#include <algorithm>
#endif

typedef struct {
  uint16_t key;
  uint32_t cnt;
} PSGifHistEntry;

typedef struct {
  size_t lo, hi;
  uint8_t r0, r1, g0, g1, b0, b1;
  uint64_t pop;
} PSGifBox;

typedef struct {
  FILE *fp;
  int w, h;
  bool headerWritten;
  uint8_t globalPal[256 * 3];
  uint8_t globalLut[32768];
  int globalNcols;

  uint8_t *prevRgb;
  uint8_t *prevIdx;
  bool hasPending;
  int pendX, pendY, pendW, pendH;
  int pendDelayCs;
  bool pendLocalPal;
  uint8_t pendPal[256 * 3];
  uint8_t *pendIdx;
  size_t pendIdxLen, pendIdxCap;
  bool failed;

  int32_t htKey[8192];
  uint16_t htVal[8192];
  uint8_t *crop, *mask;
  size_t cropCap, maskCap;
} PSGifWriter;

static uint8_t gifLutOf(uint8_t lut[32768], const uint8_t pal[256 * 3], int ncols, uint32_t k) {
  uint8_t v = lut[k];
  if (v != 0xFF)
    return v;
  int r = (int)((k >> 10) & 31) * 255 / 31;
  int g = (int)((k >> 5) & 31) * 255 / 31;
  int b = (int)(k & 31) * 255 / 31;
  int bestI = 0, bestD = 1 << 30;
  for (int i = 0; i < ncols; i++) {
    int dr = r - (int)pal[i * 3 + 0];
    int dg = g - (int)pal[i * 3 + 1];
    int db = b - (int)pal[i * 3 + 2];
    int d = dr * dr * 2 + dg * dg * 4 + db * db;
    if (d < bestD) {
      bestD = d;
      bestI = i;
    }
  }
  lut[k] = (uint8_t)bestI;
  return (uint8_t)bestI;
}

static void gifFitBox(PSGifBox *bx, const PSGifHistEntry *entries) {
  bx->r0 = bx->g0 = bx->b0 = 31;
  bx->r1 = bx->g1 = bx->b1 = 0;
  bx->pop = 0;
  for (size_t i = bx->lo; i < bx->hi; i++) {
    uint16_t k = entries[i].key;
    uint8_t r = (uint8_t)((k >> 10) & 31);
    uint8_t g = (uint8_t)((k >> 5) & 31);
    uint8_t b = (uint8_t)(k & 31);
    if (r < bx->r0) bx->r0 = r;
    if (r > bx->r1) bx->r1 = r;
    if (g < bx->g0) bx->g0 = g;
    if (g > bx->g1) bx->g1 = g;
    if (b < bx->b0) bx->b0 = b;
    if (b > bx->b1) bx->b1 = b;
    bx->pop += entries[i].cnt;
  }
}

static int gifBuildPalette(const uint8_t *rgb, int nPixels, const uint8_t *mask, uint8_t pal[256 * 3],
                           uint8_t lut[32768]) {
  static const int MAX_COLORS = 255;
  uint32_t *hist = (uint32_t *)calloc(32768, sizeof(uint32_t));
  if (!hist) {
    memset(pal, 0, 256 * 3);
    memset(lut, 0, 32768);
    return 0;
  }
  for (int i = 0; i < nPixels; i++) {
    if (mask && !mask[i])
      continue;
    uint32_t r = rgb[i * 3 + 0] >> 3;
    uint32_t g = rgb[i * 3 + 1] >> 3;
    uint32_t b = rgb[i * 3 + 2] >> 3;
    hist[(r << 10) | (g << 5) | b]++;
  }
  size_t nEntries = 0;
  for (uint32_t k = 0; k < 32768; k++)
    if (hist[k])
      nEntries++;
  memset(pal, 0, 256 * 3);
  if (nEntries == 0) {
    free(hist);
    memset(lut, 0, 32768);
    return 1;
  }
  PSGifHistEntry *entries = (PSGifHistEntry *)malloc(nEntries * sizeof(PSGifHistEntry));
  if (!entries) {
    free(hist);
    memset(lut, 0, 32768);
    return 0;
  }
  size_t ei = 0;
  for (uint32_t k = 0; k < 32768; k++)
    if (hist[k]) {
      entries[ei].key = (uint16_t)k;
      entries[ei++].cnt = hist[k];
    }
  free(hist);

  PSGifBox boxes[255];
  int nBoxes = 1;
  boxes[0].lo = 0;
  boxes[0].hi = nEntries;
  gifFitBox(&boxes[0], entries);

  while (nBoxes < MAX_COLORS) {
    int best = -1;
    uint64_t bestScore = 0;
    for (int i = 0; i < nBoxes; i++) {
      if (boxes[i].hi - boxes[i].lo < 2)
        continue;
      int dr = boxes[i].r1 - boxes[i].r0;
      int dg = boxes[i].g1 - boxes[i].g0;
      int db = boxes[i].b1 - boxes[i].b0;
      int span = dr > dg ? (dr > db ? dr : db) : (dg > db ? dg : db);
      if (span == 0)
        continue;
      uint64_t score = (uint64_t)span * boxes[i].pop;
      if (score > bestScore) {
        bestScore = score;
        best = i;
      }
    }
    if (best < 0)
      break;
    PSGifBox bx = boxes[best];
    int dr = bx.r1 - bx.r0, dg = bx.g1 - bx.g0, db = bx.b1 - bx.b0;
    int shift = (dg >= dr && dg >= db) ? 5 : (dr >= db ? 10 : 0);
    // Preserve each platform's ordering of equal channels: ties affect subsequent palette splits.
#ifdef __cplusplus
    std::sort(entries + bx.lo, entries + bx.hi, [shift](const PSGifHistEntry &a, const PSGifHistEntry &b) {
      return ((a.key >> shift) & 31) < ((b.key >> shift) & 31);
    });
#else
    qsort_b(entries + bx.lo, bx.hi - bx.lo, sizeof(PSGifHistEntry), ^int(const void *pa, const void *pb) {
      int va = (((const PSGifHistEntry *)pa)->key >> shift) & 31;
      int vb = (((const PSGifHistEntry *)pb)->key >> shift) & 31;
      return va - vb;
    });
#endif
    uint64_t half = bx.pop / 2, acc = 0;
    size_t mid = bx.lo + 1;
    for (size_t i = bx.lo; i + 1 < bx.hi; i++) {
      acc += entries[i].cnt;
      mid = i + 1;
      if (acc >= half)
        break;
    }
    PSGifBox b1 = {bx.lo, mid, 0, 0, 0, 0, 0, 0, 0};
    PSGifBox b2 = {mid, bx.hi, 0, 0, 0, 0, 0, 0, 0};
    gifFitBox(&b1, entries);
    gifFitBox(&b2, entries);
    boxes[best] = b1;
    boxes[nBoxes++] = b2;
  }

  for (int i = 0; i < nBoxes; i++) {
    uint64_t sr = 0, sg = 0, sb = 0, cnt = 0;
    for (size_t j = boxes[i].lo; j < boxes[i].hi; j++) {
      uint16_t k = entries[j].key;
      uint64_t c = entries[j].cnt;
      sr += (((k >> 10) & 31) * 255 / 31) * c;
      sg += (((k >> 5) & 31) * 255 / 31) * c;
      sb += ((k & 31) * 255 / 31) * c;
      cnt += c;
    }
    pal[i * 3 + 0] = (uint8_t)(cnt ? sr / cnt : 0);
    pal[i * 3 + 1] = (uint8_t)(cnt ? sg / cnt : 0);
    pal[i * 3 + 2] = (uint8_t)(cnt ? sb / cnt : 0);
  }
  memset(lut, 0xFF, 32768);
  for (int i = 0; i < nBoxes; i++)
    for (size_t j = boxes[i].lo; j < boxes[i].hi; j++)
      lut[entries[j].key] = (uint8_t)i;
  free(entries);
  return nBoxes;
}

static bool gifOpen(PSGifWriter *g, FILE *fp, int w, int h) {
  memset(g, 0, sizeof *g);
  g->fp = fp;
  if (!g->fp)
    return false;
  g->w = w;
  g->h = h;
  size_t n = (size_t)w * h;
  g->prevRgb = (uint8_t *)calloc(n * 3, 1);
  g->prevIdx = (uint8_t *)malloc(n);
  if (!g->prevRgb || !g->prevIdx) {
    fclose(g->fp);
    g->fp = NULL;
    free(g->prevRgb);
    free(g->prevIdx);
    g->prevRgb = g->prevIdx = NULL;
    return false;
  }
  memset(g->prevIdx, 255, n);
  return true;
}

static void gifFree(PSGifWriter *g) {
  if (g->fp) {
    fclose(g->fp);
    g->fp = NULL;
  }
  free(g->prevRgb);
  free(g->prevIdx);
  free(g->pendIdx);
  free(g->crop);
  free(g->mask);
  g->prevRgb = g->prevIdx = g->pendIdx = g->crop = g->mask = NULL;
}

static void gifWriteU16(FILE *fp, uint16_t v) {
  uint8_t b[2] = {(uint8_t)(v & 0xFF), (uint8_t)((v >> 8) & 0xFF)};
  fwrite(b, 1, 2, fp);
}

static void gifWriteHeader(PSGifWriter *g) {
  fwrite("GIF89a", 1, 6, g->fp);
  gifWriteU16(g->fp, (uint16_t)g->w);
  gifWriteU16(g->fp, (uint16_t)g->h);
  fputc(0xF7, g->fp);
  fputc(0, g->fp);
  fputc(0, g->fp);
  fwrite(g->globalPal, 1, 256 * 3, g->fp);
  static const uint8_t netscape[] = {0x21, 0xFF, 0x0B, 'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0',
                                     0x03, 0x01, 0x00, 0x00, 0x00};
  fwrite(netscape, 1, sizeof netscape, g->fp);
  g->headerWritten = true;
}

typedef struct {
  FILE *fp;
  uint8_t sub[256];
  int subLen;
  uint32_t bitBuf;
  int bitCnt;
} PSGifBits;

static inline void gifFlushSub(PSGifBits *b) {
  if (b->subLen > 0) {
    fputc(b->subLen, b->fp);
    fwrite(b->sub, 1, (size_t)b->subLen, b->fp);
    b->subLen = 0;
  }
}

static inline void gifEmitCode(PSGifBits *b, int code, int bits) {
  b->bitBuf |= ((uint32_t)code << b->bitCnt);
  b->bitCnt += bits;
  while (b->bitCnt >= 8) {
    b->sub[b->subLen++] = (uint8_t)(b->bitBuf & 0xFF);
    b->bitBuf >>= 8;
    b->bitCnt -= 8;
    if (b->subLen == 255)
      gifFlushSub(b);
  }
}

static void gifWriteLzw(PSGifWriter *g, const uint8_t *indices, size_t count) {
  const int minCodeSize = 8, clearCode = 256, eoiCode = 257;
  fputc(minCodeSize, g->fp);
  for (int i = 0; i < 8192; i++)
    g->htKey[i] = -1;
  PSGifBits bits = {g->fp, {0}, 0, 0, 0};
  int nextCode = eoiCode + 1, codeBits = minCodeSize + 1;
  gifEmitCode(&bits, clearCode, codeBits);
  if (count > 0) {
    int prefix = indices[0];
    for (size_t i = 1; i < count; i++) {
      int ch = indices[i];
      int32_t key = (prefix << 8) | ch;
      int slot = (int)(((uint32_t)key * 2654435761u) >> 19) & 8191;
      int found = -1;
      while (g->htKey[slot] != -1) {
        if (g->htKey[slot] == key) {
          found = g->htVal[slot];
          break;
        }
        slot = (slot + 1) & 8191;
      }
      if (found >= 0) {
        prefix = found;
      } else {
        gifEmitCode(&bits, prefix, codeBits);
        if (nextCode < 4096) {
          g->htKey[slot] = key;
          g->htVal[slot] = (uint16_t)nextCode++;
          if (nextCode > (1 << codeBits) && codeBits < 12)
            codeBits++;
        } else {
          gifEmitCode(&bits, clearCode, codeBits);
          for (int j = 0; j < 8192; j++)
            g->htKey[j] = -1;
          nextCode = eoiCode + 1;
          codeBits = minCodeSize + 1;
        }
        prefix = ch;
      }
    }
    gifEmitCode(&bits, prefix, codeBits);
  }
  gifEmitCode(&bits, eoiCode, codeBits);
  if (bits.bitCnt > 0) {
    bits.sub[bits.subLen++] = (uint8_t)(bits.bitBuf & 0xFF);
    if (bits.subLen == 255)
      gifFlushSub(&bits);
  }
  gifFlushSub(&bits);
  fputc(0, g->fp);
}

static void gifFlushPending(PSGifWriter *g) {
  if (!g->hasPending || !g->fp)
    return;
  if (!g->headerWritten)
    gifWriteHeader(g);
  uint16_t delay = (uint16_t)(g->pendDelayCs < 2 ? 2 : (g->pendDelayCs > 65535 ? 65535 : g->pendDelayCs));
  uint8_t gce[8] = {0x21, 0xF9, 0x04, 0x05, (uint8_t)(delay & 0xFF), (uint8_t)((delay >> 8) & 0xFF), 255, 0x00};
  fwrite(gce, 1, sizeof gce, g->fp);
  fputc(0x2C, g->fp);
  gifWriteU16(g->fp, (uint16_t)g->pendX);
  gifWriteU16(g->fp, (uint16_t)g->pendY);
  gifWriteU16(g->fp, (uint16_t)g->pendW);
  gifWriteU16(g->fp, (uint16_t)g->pendH);
  fputc(g->pendLocalPal ? 0x87 : 0x00, g->fp);
  if (g->pendLocalPal)
    fwrite(g->pendPal, 1, 256 * 3, g->fp);
  gifWriteLzw(g, g->pendIdx, g->pendIdxLen);
  g->hasPending = false;
}

static void gifExtendPendingDelay(PSGifWriter *g, int extraCs) {
  if (g->hasPending && extraCs > 0) {
    int total = g->pendDelayCs + extraCs;
    g->pendDelayCs = total > 65535 ? 65535 : total;
  }
}

static bool gifReservePend(PSGifWriter *g, size_t n) {
  if (n > g->pendIdxCap) {
    uint8_t *p = (uint8_t *)realloc(g->pendIdx, n);
    if (!p) {
      g->failed = true;
      return false;
    }
    g->pendIdx = p;
    g->pendIdxCap = n;
  }
  g->pendIdxLen = n;
  return true;
}

static void gifAddFrame(PSGifWriter *g, const uint8_t *rgb, int delayCs) {
  if (!g->fp || g->failed)
    return;
  static const int DIFF_THRESH = 18;
  int w = g->w, h = g->h, n = w * h;
  if (!g->headerWritten && !g->hasPending) {
    g->globalNcols = gifBuildPalette(rgb, n, NULL, g->globalPal, g->globalLut);
    if (!g->globalNcols) {
      g->failed = true;
      return;
    }
    g->pendX = 0;
    g->pendY = 0;
    g->pendW = w;
    g->pendH = h;
    g->pendDelayCs = delayCs;
    g->pendLocalPal = false;
    if (!gifReservePend(g, (size_t)n))
      return;
    memcpy(g->prevRgb, rgb, (size_t)n * 3);
    for (int i = 0; i < n; i++) {
      uint32_t k = (((uint32_t)rgb[i * 3 + 0] >> 3) << 10) | (((uint32_t)rgb[i * 3 + 1] >> 3) << 5) |
                   ((uint32_t)rgb[i * 3 + 2] >> 3);
      uint8_t idx = gifLutOf(g->globalLut, g->globalPal, g->globalNcols, k);
      g->pendIdx[i] = idx;
      g->prevIdx[i] = idx;
    }
    g->hasPending = true;
    return;
  }
  int x0 = w, y0 = h, x1 = -1, y1 = -1, changed = 0;
  uint64_t errSum = 0;
  for (int y = 0; y < h; y++) {
    const uint8_t *cur = rgb + (size_t)y * w * 3;
    const uint8_t *prv = g->prevRgb + (size_t)y * w * 3;
    const uint8_t *pidx = g->prevIdx + (size_t)y * w;
    for (int x = 0; x < w; x++) {
      int dr = abs((int)cur[x * 3 + 0] - (int)prv[x * 3 + 0]);
      int dg = abs((int)cur[x * 3 + 1] - (int)prv[x * 3 + 1]);
      int db = abs((int)cur[x * 3 + 2] - (int)prv[x * 3 + 2]);
      if (dr + dg + db <= DIFF_THRESH)
        continue;
      uint32_t k = (((uint32_t)cur[x * 3 + 0] >> 3) << 10) | (((uint32_t)cur[x * 3 + 1] >> 3) << 5) |
                   ((uint32_t)cur[x * 3 + 2] >> 3);
      uint8_t gidx = gifLutOf(g->globalLut, g->globalPal, g->globalNcols, k);
      int gerr = abs((int)cur[x * 3 + 0] - (int)g->globalPal[gidx * 3 + 0]) +
                 abs((int)cur[x * 3 + 1] - (int)g->globalPal[gidx * 3 + 1]) +
                 abs((int)cur[x * 3 + 2] - (int)g->globalPal[gidx * 3 + 2]);
      if (pidx[x] == gidx && gerr <= 24)
        continue;
      if (x < x0) x0 = x;
      if (x > x1) x1 = x;
      if (y < y0) y0 = y;
      if (y > y1) y1 = y;
      changed++;
      errSum += (uint64_t)gerr;
    }
  }
  if (changed == 0 && g->hasPending && g->pendDelayCs + delayCs <= 500) {
    g->pendDelayCs += delayCs;
    return;
  }
  gifFlushPending(g);
  if (changed == 0) {
    g->pendX = 0;
    g->pendY = 0;
    g->pendW = 1;
    g->pendH = 1;
    g->pendDelayCs = delayCs;
    g->pendLocalPal = false;
    if (!gifReservePend(g, 1))
      return;
    g->pendIdx[0] = 255;
    g->hasPending = true;
    return;
  }
  int dw = x1 - x0 + 1, dh = y1 - y0 + 1;
  bool useLocal = (changed > 256 && (errSum / (uint64_t)changed) > 26);
  uint8_t localLut[32768];
  uint8_t *lut = g->globalLut;
  const uint8_t *lutPal = g->globalPal;
  int lutN = g->globalNcols;
  if (useLocal) {
    size_t cropNeed = (size_t)dw * dh * 3, maskNeed = (size_t)dw * dh;
    if (cropNeed > g->cropCap) {
      uint8_t *p = (uint8_t *)realloc(g->crop, cropNeed);
      if (!p) {
        g->failed = true;
        return;
      }
      g->crop = p;
      g->cropCap = cropNeed;
    }
    if (maskNeed > g->maskCap) {
      uint8_t *p = (uint8_t *)realloc(g->mask, maskNeed);
      if (!p) {
        g->failed = true;
        return;
      }
      g->mask = p;
      g->maskCap = maskNeed;
    }
    for (int y = 0; y < dh; y++) {
      const uint8_t *cur = rgb + ((size_t)(y0 + y) * w + x0) * 3;
      const uint8_t *prv = g->prevRgb + ((size_t)(y0 + y) * w + x0) * 3;
      memcpy(g->crop + (size_t)y * dw * 3, cur, (size_t)dw * 3);
      for (int x = 0; x < dw; x++) {
        int d = abs((int)cur[x * 3 + 0] - (int)prv[x * 3 + 0]) + abs((int)cur[x * 3 + 1] - (int)prv[x * 3 + 1]) +
                abs((int)cur[x * 3 + 2] - (int)prv[x * 3 + 2]);
        g->mask[(size_t)y * dw + x] = d > DIFF_THRESH ? 1 : 0;
      }
    }
    lutN = gifBuildPalette(g->crop, dw * dh, g->mask, g->pendPal, localLut);
    if (!lutN) {
      g->failed = true;
      return;
    }
    lut = localLut;
    lutPal = g->pendPal;
  }
  g->pendX = x0;
  g->pendY = y0;
  g->pendW = dw;
  g->pendH = dh;
  g->pendDelayCs = delayCs;
  g->pendLocalPal = useLocal;
  if (!gifReservePend(g, (size_t)dw * dh))
    return;
  for (int y = 0; y < dh; y++) {
    const uint8_t *cur = rgb + ((size_t)(y0 + y) * w + x0) * 3;
    uint8_t *prv = g->prevRgb + ((size_t)(y0 + y) * w + x0) * 3;
    uint8_t *pidx = g->prevIdx + ((size_t)(y0 + y) * w + x0);
    for (int x = 0; x < dw; x++) {
      int d = abs((int)cur[x * 3 + 0] - (int)prv[x * 3 + 0]) + abs((int)cur[x * 3 + 1] - (int)prv[x * 3 + 1]) +
              abs((int)cur[x * 3 + 2] - (int)prv[x * 3 + 2]);
      if (d <= DIFF_THRESH) {
        g->pendIdx[(size_t)y * dw + x] = 255;
      } else {
        uint32_t k = (((uint32_t)cur[x * 3 + 0] >> 3) << 10) | (((uint32_t)cur[x * 3 + 1] >> 3) << 5) |
                     ((uint32_t)cur[x * 3 + 2] >> 3);
        uint8_t idx = gifLutOf(lut, lutPal, lutN, k);
        if (!useLocal && pidx[x] == idx) {
          int gerr = abs((int)cur[x * 3 + 0] - (int)g->globalPal[idx * 3 + 0]) +
                     abs((int)cur[x * 3 + 1] - (int)g->globalPal[idx * 3 + 1]) +
                     abs((int)cur[x * 3 + 2] - (int)g->globalPal[idx * 3 + 2]);
          if (gerr <= 24) {
            g->pendIdx[(size_t)y * dw + x] = 255;
            continue;
          }
        }
        g->pendIdx[(size_t)y * dw + x] = idx;
        prv[x * 3 + 0] = cur[x * 3 + 0];
        prv[x * 3 + 1] = cur[x * 3 + 1];
        prv[x * 3 + 2] = cur[x * 3 + 2];
        pidx[x] = useLocal ? 255 : idx;
      }
    }
  }
  g->hasPending = true;
}

static uint64_t gifFinish(PSGifWriter *g) {
  if (!g->fp)
    return 0;
  if (!g->failed) gifFlushPending(g);
  if (!g->failed && g->headerWritten)
    fputc(0x3B, g->fp);
  bool ok = !g->failed && !ferror(g->fp) && fflush(g->fp) == 0;
#ifdef _WIN32
  int64_t sz = ok ? _ftelli64(g->fp) : 0;
#else
  off_t sz = ok ? ftello(g->fp) : 0;
#endif
  if (fclose(g->fp) != 0) sz = 0;
  g->fp = NULL;
  return sz > 0 ? (uint64_t)sz : 0;
}
