#import "mac_platform.h"
#import <CoreText/CoreText.h>
#import <ImageIO/ImageIO.h>

extern void mb_post(const char *, const char *, size_t, const uint8_t *, size_t);

typedef struct {
  double x, y, w, h, lh, angle;
  int draw;
} TrBlockIn;

static double trClamp01(double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); }

static void trFailed(int32_t id, NSString *why) {
  NSData *json = [NSJSONSerialization dataWithJSONObject:@{@"do" : @"tr-pic", @"id" : @(id), @"ok" : @0, @"why" : why}
                                                 options:0
                                                   error:nil];
  mb_post("ps", json.bytes, json.length, NULL, 0);
}

static BOOL trUnspaced(unichar c) {
  return (c >= 0x2E80 && c <= 0x9FFF) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFE30 && c <= 0xFE4F) ||
         (c >= 0xFF00 && c <= 0xFFEF) || (c >= 0x3000 && c <= 0x303F) || (c >= 0xAC00 && c <= 0xD7AF);
}

static BOOL trBlank(unichar c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == 0x3000 || c == 0xA0; }

static int trMedian(NSMutableData *d) {
  NSUInteger n = d.length / sizeof(int);
  if (!n) return 255;
  int *v = (int *)d.mutableBytes;
  qsort_b(v, n, sizeof(int), ^int(const void *a, const void *b) { return *(const int *)a - *(const int *)b; });
  return v[n / 2];
}

static CTFrameRef trFrame(NSString *text, CGFloat size, CGFloat w, int zh, CGColorRef ink, CGFloat *height) {
  CTFontRef font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, size, (__bridge CFStringRef)(zh ? @"zh-Hans" : @"en"));
  CGFloat lineH = size * 1.3;
  CTParagraphStyleSetting ps[] = {
      {kCTParagraphStyleSpecifierMinimumLineHeight, sizeof lineH, &lineH},
      {kCTParagraphStyleSpecifierMaximumLineHeight, sizeof lineH, &lineH},
  };
  CTParagraphStyleRef para = CTParagraphStyleCreate(ps, 2);
  NSDictionary *attrs = @{
    (id)kCTFontAttributeName : (__bridge id)font,
    (id)kCTParagraphStyleAttributeName : (__bridge id)para,
    (id)kCTForegroundColorAttributeName : (__bridge id)ink,
  };
  NSAttributedString *as = [[NSAttributedString alloc] initWithString:text attributes:attrs];
  CTFramesetterRef fs = CTFramesetterCreateWithAttributedString((__bridge CFAttributedStringRef)as);
  CGSize fit = CTFramesetterSuggestFrameSizeWithConstraints(fs, CFRangeMake(0, 0), NULL, CGSizeMake(w, CGFLOAT_MAX), NULL);
  *height = ceil(fit.height);
  CGPathRef path = CGPathCreateWithRect(CGRectMake(0, 0, w, *height + 2), NULL);
  CTFrameRef frame = CTFramesetterCreateFrame(fs, CFRangeMake(0, 0), path, NULL);
  CGPathRelease(path);
  CFRelease(fs);
  CFRelease(para);
  CFRelease(font);
  return frame;
}

static void trRun(int32_t id, NSData *pic, NSString *spec, int zh) {
  CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)pic, NULL);
  CGImageRef img = src ? CGImageSourceCreateImageAtIndex(src, 0, NULL) : NULL;
  if (src) CFRelease(src);
  if (!img) {
    trFailed(id, @"decode");
    return;
  }
  size_t W = CGImageGetWidth(img), H = CGImageGetHeight(img);
  CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef ctx = CGBitmapContextCreate(NULL, W, H, 8, W * 4, cs, kCGImageAlphaPremultipliedLast);
  CGColorSpaceRelease(cs);
  if (!ctx) {
    CGImageRelease(img);
    trFailed(id, @"draw");
    return;
  }
  CGContextDrawImage(ctx, CGRectMake(0, 0, W, H), img);
  CGImageRelease(img);
  uint8_t *px = CGBitmapContextGetData(ctx);
  size_t stride = CGBitmapContextGetBytesPerRow(ctx);

  NSMutableArray<NSValue *> *rows = [NSMutableArray array];
  NSMutableArray<NSString *> *texts = [NSMutableArray array];
  for (NSString *row in [spec componentsSeparatedByString:@"\n"]) {
    NSArray<NSString *> *f = [row componentsSeparatedByString:@"\t"];
    if (f.count < 8) continue;
    TrBlockIn b = {f[0].doubleValue, f[1].doubleValue, f[2].doubleValue, f[3].doubleValue, f[4].doubleValue,
                   f[5].doubleValue, f[6].intValue};
    [rows addObject:[NSValue valueWithBytes:&b objCType:@encode(TrBlockIn)]];
    [texts addObject:[[f subarrayWithRange:NSMakeRange(7, f.count - 7)] componentsJoinedByString:@"\t"]];
  }
  NSUInteger count = rows.count;
  TrBlockIn *blocks = calloc(count ? count : 1, sizeof(TrBlockIn));
  for (NSUInteger i = 0; i < count; i++) [rows[i] getValue:&blocks[i]];

  // backgrounds first, from the picture as it was (no block drawn yet)
  int *bgs = calloc(count ? count * 3 : 3, sizeof(int));
  for (NSUInteger bi = 0; bi < count; bi++) {
    TrBlockIn b = blocks[bi];
    int r = 255, g = 255, bl = 255;
    {
      NSMutableData *rs = [NSMutableData data], *gs = [NSMutableData data], *bs = [NSMutableData data];
      CGFloat rp = MAX(2.0, b.lh * H * 0.25);
      void (^take)(long, long) = ^(long xx, long yy) {
        if (xx < 0 || yy < 0 || xx >= (long)W || yy >= (long)H) return;
        const uint8_t *p = px + (size_t)yy * stride + (size_t)xx * 4;
        if (p[3] < 128) return;
        int v[3] = {MIN(255, p[0] * 255 / p[3]), MIN(255, p[1] * 255 / p[3]), MIN(255, p[2] * 255 / p[3])};
        [rs appendBytes:&v[0] length:sizeof(int)];
        [gs appendBytes:&v[1] length:sizeof(int)];
        [bs appendBytes:&v[2] length:sizeof(int)];
      };
      if (fabs(b.angle) <= 0.25) {
        long x0 = MAX(0, (long)(b.x * W - rp)), y0 = MAX(0, (long)(b.y * H - rp));
        long x1 = MIN((long)W - 1, (long)((b.x + b.w) * W + rp)), y1 = MIN((long)H - 1, (long)((b.y + b.h) * H + rp));
        for (long xx = x0; xx <= x1; xx += 2) take(xx, y0), take(xx, y1);
        for (long yy = y0; yy <= y1; yy += 2) take(x0, yy), take(x1, yy);
      } else {
        double cx = (b.x + b.w * 0.5) * W, cy = (b.y + b.h * 0.5) * H;
        double hw = b.w * W * 0.5 + rp, hh = b.h * H * 0.5 + rp;
        double rad = b.angle * M_PI / 180.0;
        double ca = cos(rad), sa = sin(rad);
        for (double lx = -hw; lx <= hw; lx += 2.0) {
          take(llround(cx + lx * ca + hh * sa), llround(cy + lx * sa - hh * ca));
          take(llround(cx + lx * ca - hh * sa), llround(cy + lx * sa + hh * ca));
        }
        for (double ly = -hh; ly <= hh; ly += 2.0) {
          take(llround(cx - hw * ca - ly * sa), llround(cy - hw * sa + ly * ca));
          take(llround(cx + hw * ca - ly * sa), llround(cy + hw * sa + ly * ca));
        }
      }
      if (rs.length) r = trMedian(rs), g = trMedian(gs), bl = trMedian(bs);
    }
    bgs[bi * 3] = r, bgs[bi * 3 + 1] = g, bgs[bi * 3 + 2] = bl;
  }

  // (the context's rows run from the picture's top: Core Graphics' y is flipped for drawing below)
  NSMutableString *words = [NSMutableString string];
  int lineN = 0;
  for (NSUInteger bi = 0; bi < count; bi++) {
    TrBlockIn b = blocks[bi];
    NSString *text = texts[bi];
    if (!text.length) continue;
    BOOL rotated = fabs(b.angle) > 0.25;
    double rad = rotated ? b.angle * M_PI / 180.0 : 0.0;
    double ca = rotated ? cos(rad) : 1.0;
    double sa = rotated ? sin(rad) : 0.0;
    CGFloat pivX = (b.x + b.w * 0.5) * W, pivY = (b.y + b.h * 0.5) * H;
    CGFloat pad = MIN(MAX(b.lh * H * 0.12, 1.0), 6.0);
    CGFloat x = rotated ? b.x * W - pad : MAX(0.0, b.x * W - pad);
    CGFloat y = rotated ? b.y * H - pad : MAX(0.0, b.y * H - pad);
    CGFloat w = rotated ? b.w * W + pad * 2.0 : MIN((CGFloat)W - x, b.w * W + pad * 2.0);
    CGFloat h = b.h * H + pad * 2.0;
    void (^localOther)(TrBlockIn, CGFloat *, CGFloat *, CGFloat *, CGFloat *) =
        ^(TrBlockIn o, CGFloat *ox0, CGFloat *oy0, CGFloat *ox1, CGFloat *oy1) {
          CGFloat op = MIN(MAX(o.lh * H * 0.12, 1.0), 6.0);
          if (!rotated) {
            *ox0 = o.x * W - op;
            *oy0 = o.y * H - op;
            *ox1 = (o.x + o.w) * W + op;
            *oy1 = (o.y + o.h) * H + op;
          } else {
            double ocx = (o.x + o.w * 0.5) * W - pivX;
            double ocy = (o.y + o.h * 0.5) * H - pivY;
            double lcx = pivX + ocx * ca + ocy * sa;
            double lcy = pivY - ocx * sa + ocy * ca;
            double ohw = o.w * W * 0.5 + op;
            double ohh = o.h * H * 0.5 + op;
            *ox0 = lcx - ohw;
            *oy0 = lcy - ohh;
            *ox1 = lcx + ohw;
            *oy1 = lcy + ohh;
          }
        };
    CGFloat mostW = rotated ? MAX(w, w * 1.4) : (CGFloat)W - x - 1.0;
    for (NSUInteger j = 0; j < count; j++) {
      if (j == bi) continue;
      if (rotated && fabs(blocks[j].angle - b.angle) > 8.0) continue;
      CGFloat ox0, oy0, ox1, oy1;
      localOther(blocks[j], &ox0, &oy0, &ox1, &oy1);
      if (oy1 > y && oy0 < y + h && ox0 >= x + w * 0.5) mostW = MIN(mostW, ox0 - x - 2.0);
    }
    mostW = MAX(mostW, w);
    CGFloat (^roomFor)(CGFloat) = ^CGFloat(CGFloat width) {
      CGFloat room = rotated ? MAX(h, h * 1.6) : (CGFloat)H - y;
      for (NSUInteger j = 0; j < count; j++) {
        if (j == bi) continue;
        if (rotated && fabs(blocks[j].angle - b.angle) > 8.0) continue;
        CGFloat ox0, oy0, ox1, oy1;
        localOther(blocks[j], &ox0, &oy0, &ox1, &oy1);
        if (oy0 > y + 1.0 && ox1 > x && ox0 < x + width) room = MIN(room, oy0 - y - 1.0);
      }
      return MAX(room, h);
    };
    int r = bgs[bi * 3], g = bgs[bi * 3 + 1], bl = bgs[bi * 3 + 2];
    CGFloat lum = (0.299 * r + 0.587 * g + 0.114 * bl) / 255.0;
    CGColorRef ink = lum > 0.55 ? CGColorCreateSRGB(0.08, 0.08, 0.08, 1) : CGColorCreateSRGB(0.96, 0.96, 0.96, 1);
    CGFloat s0 = MIN(MAX(b.lh * H, 7.0), 160.0), size = s0, th = 0;
    CTFrameRef frame = NULL;
    if (!b.draw) {
      frame = trFrame(text, size, w + size, zh, ink, &th);
    } else {
      BOOL fit = NO;
      for (CGFloat s = s0; s >= MAX(7.0, s0 * 0.8); s -= MAX(0.5, s0 * 0.04)) {
        if (frame) CFRelease(frame);
        frame = trFrame(text, s, w, zh, ink, &th);
        size = s;
        if (th <= h + 1.0) {
          fit = YES;
          break;
        }
      }
      if (!fit) {
        CGFloat room = roomFor(mostW);
        for (CGFloat s = MAX(7.0, s0 * 0.8); s >= MAX(7.0, s0 * 0.45); s -= MAX(0.5, s0 * 0.04)) {
          if (frame) CFRelease(frame);
          frame = trFrame(text, s, mostW, zh, ink, &th);
          size = s;
          if (th <= room + 1.0) break;
        }
        CGFloat widest = 0;
        CFArrayRef ls = CTFrameGetLines(frame);
        for (CFIndex k = 0; k < CFArrayGetCount(ls); k++)
          widest = MAX(widest, CTLineGetTypographicBounds((CTLineRef)CFArrayGetValueAtIndex(ls, k), NULL, NULL, NULL));
        w = MAX(w, MIN(mostW, widest + 4.0));
        CFRelease(frame);
        frame = trFrame(text, size, w, zh, ink, &th);
        h = MIN(MAX(h, th + 2.0), roomFor(w));
      }
    }
    CGFloat ty = y + MAX(0.0, (h - th) / 2.0);
    CFArrayRef lines = CTFrameGetLines(frame);
    CFIndex nl = CFArrayGetCount(lines);
    CGPoint *origins = calloc(nl ? nl : 1, sizeof(CGPoint));
    CTFrameGetLineOrigins(frame, CFRangeMake(0, 0), origins);
    CGFloat frameH = th + 2;
    if (b.draw) {
      CGContextSaveGState(ctx);
      if (rotated) {
        CGContextTranslateCTM(ctx, pivX, (CGFloat)H - pivY);
        CGContextRotateCTM(ctx, -rad);
        CGContextTranslateCTM(ctx, -pivX, -((CGFloat)H - pivY));
      }
      CGRect box = CGRectMake(x, (CGFloat)H - y - h, w, h);
      CGFloat rad = MIN(4.0, size * 0.25);
      CGPathRef rr = CGPathCreateWithRoundedRect(box, rad, rad, NULL);
      CGContextSetRGBFillColor(ctx, r / 255.0, g / 255.0, bl / 255.0, 1);
      CGContextAddPath(ctx, rr);
      CGContextFillPath(ctx);
      CGPathRelease(rr);
      CGContextClipToRect(ctx, box);
      CGContextSetTextMatrix(ctx, CGAffineTransformIdentity);
      for (CFIndex k = 0; k < nl; k++) {
        CGContextSetTextPosition(ctx, x + 1.0 + origins[k].x, (CGFloat)H - ty - (frameH - origins[k].y));
        CTLineDraw((CTLineRef)CFArrayGetValueAtIndex(lines, k), ctx);
      }
      CGContextRestoreGState(ctx);
    }
    CGFloat lineH = size * 1.3;
    for (CFIndex k = 0; k < nl; k++) {
      CTLineRef line = (CTLineRef)CFArrayGetValueAtIndex(lines, k);
      CFRange rg = CTLineGetStringRange(line);
      CGFloat top = ty + (frameH - origins[k].y) - lineH * 0.8;
      if (top + lineH > y + h + 1.0) break;
      NSUInteger i = (NSUInteger)rg.location, end = (NSUInteger)(rg.location + rg.length);
      BOOL sp = k > 0 && i > 0 && trBlank([text characterAtIndex:i - 1]);
      while (i < end) {
        unichar c = [text characterAtIndex:i];
        if (trBlank(c)) {
          sp = YES;
          i++;
          continue;
        }
        NSUInteger j = i + (CFStringIsSurrogateHighCharacter(c) && i + 1 < end ? 2 : 1);
        if (!trUnspaced(c))
          while (j < end && !trBlank([text characterAtIndex:j]) && !trUnspaced([text characterAtIndex:j])) j++;
        CGFloat a = CTLineGetOffsetForStringIndex(line, (CFIndex)i, NULL);
        CGFloat e = CTLineGetOffsetForStringIndex(line, (CFIndex)j, NULL);
        double ww = MAX(1.0, e - a);
        double nx, ny, nw, nh;
        if (!rotated) {
          nx = trClamp01((x + 1.0 + origins[k].x + a) / W);
          ny = trClamp01(top / H);
          nw = trClamp01(ww / W);
          nh = trClamp01(lineH / H);
        } else {
          double lx = (x + 1.0 + origins[k].x + a) + ww * 0.5 - pivX;
          double ly = top + lineH * 0.5 - pivY;
          double wx = pivX + lx * ca - ly * sa;
          double wy = pivY + lx * sa + ly * ca;
          nx = trClamp01((wx - ww * 0.5) / W);
          ny = trClamp01((wy - lineH * 0.5) / H);
          nw = trClamp01(ww / W);
          nh = trClamp01(lineH / H);
        }
        if (nx + nw > 1.0) nw = 1.0 - nx;
        if (ny + nh > 1.0) nh = 1.0 - ny;
        [words appendFormat:@"%d\t%lu\t%d\t%.5f\t%.5f\t%.5f\t%.5f\t%.2f\t%@\n", lineN, (unsigned long)bi, sp ? 1 : 0,
                            nx, ny, nw, nh, rotated ? b.angle : 0.0,
                            [text substringWithRange:NSMakeRange(i, j - i)]];
        sp = NO;
        i = j;
      }
      lineN++;
    }
    free(origins);
    CFRelease(frame);
    CGColorRelease(ink);
  }
  free(blocks);
  free(bgs);

  CGImageRef done = CGBitmapContextCreateImage(ctx);
  CGContextRelease(ctx);
  NSMutableData *png = [NSMutableData data];
  CGImageDestinationRef dst =
      CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png, (__bridge CFStringRef) @"public.png", 1, NULL);
  BOOL ok = NO;
  if (dst && done) {
    CGImageDestinationAddImage(dst, done, NULL);
    ok = CGImageDestinationFinalize(dst);
  }
  if (dst) CFRelease(dst);
  if (done) CGImageRelease(done);
  if (!ok) {
    trFailed(id, @"encode");
    return;
  }
  NSData *wd = [words dataUsingEncoding:NSUTF8StringEncoding];
  NSData *wj = [NSJSONSerialization dataWithJSONObject:@{@"do" : @"tr-words", @"id" : @(id), @"fmt" : @"v2"} options:0 error:nil];
  mb_post("ps", wj.bytes, wj.length, wd.bytes, wd.length);
  NSData *json = [NSJSONSerialization
      dataWithJSONObject:@{@"do" : @"tr-pic", @"id" : @(id), @"ok" : @1, @"w" : @(W), @"h" : @(H)}
                 options:0
                   error:nil];
  mb_post("ps", json.bytes, json.length, png.bytes, png.length);
}

int32_t ps_tr_render(int32_t id, const uint8_t *pic, int64_t pic_len, const uint8_t *spec, int64_t spec_len, int32_t zh) {
  if (!pic || pic_len <= 0 || pic_len > 0x7FFFFFFF) return 0;
  NSData *data = [NSData dataWithBytes:pic length:(NSUInteger)pic_len];
  NSString *s = (spec && spec_len > 0)
                    ? ([[NSString alloc] initWithBytes:spec length:(NSUInteger)spec_len encoding:NSUTF8StringEncoding] ?: @"")
                    : @"";
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    @autoreleasepool {
      trRun(id, data, s, zh);
    }
  });
  return 1;
}
