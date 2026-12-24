#import "mac_platform.h"
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

static int isPngOrJpeg(const uint8_t *b, size_t n) {
  if (n >= 8 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G')
    return 1;
  return n >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF;
}

static CGImageRef decodedImage(const uint8_t *pic, int64_t pic_len) {
  if (!pic || pic_len <= 0)
    return NULL;
  size_t n = (size_t)pic_len;
  if (!isPngOrJpeg(pic, n))
    return NULL;
  NSData *data = [NSData dataWithBytesNoCopy:(void *)pic length:n freeWhenDone:NO];
  CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
  if (!src)
    return NULL;
  CGImageRef img = CGImageSourceCreateImageAtIndex(
      src, 0, (__bridge CFDictionaryRef) @{(id)kCGImageSourceShouldCacheImmediately : @YES});
  CFRelease(src);
  return img;
}

static uint8_t *encodedAs(CGImageRef img, NSString *type, NSDictionary *opts) {
  NSMutableData *out = [NSMutableData data];
  CGImageDestinationRef dst =
      CGImageDestinationCreateWithData((__bridge CFMutableDataRef)out, (__bridge CFStringRef)type, 1, NULL);
  if (!dst)
    return ps_buf_empty();
  CGImageDestinationAddImage(dst, img, (__bridge CFDictionaryRef)opts);
  BOOL ok = CGImageDestinationFinalize(dst);
  CFRelease(dst);
  return ok ? ps_data(out) : ps_buf_empty();
}

uint8_t *ps_picture_jpeg(const uint8_t *pic, int64_t pic_len, int32_t quality) {
  @autoreleasepool {
    CGImageRef img = decodedImage(pic, pic_len);
    if (!img)
      return ps_buf_empty();
    double q = (quality < 1 ? 1 : quality > 100 ? 100 : quality) / 100.0;
    uint8_t *out = encodedAs(img, UTTypeJPEG.identifier,
                             @{(id)kCGImageDestinationLossyCompressionQuality : @(q)});
    CGImageRelease(img);
    return out;
  }
}

uint8_t *ps_picture_oriented(const uint8_t *pic, int64_t pic_len, int32_t turns, int32_t flipped, int32_t shown) {
  @autoreleasepool {
    CGImageRef img = decodedImage(pic, pic_len);
    if (!img)
      return ps_buf_empty();
    size_t w = CGImageGetWidth(img), h = CGImageGetHeight(img);
    if (!w || !h || (uint64_t)w * h > 0x10000000ULL) {
      CGImageRelease(img);
      return ps_buf_empty();
    }
    CGBitmapInfo info = kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaPremultipliedFirst;
    CGColorSpaceRef own = CGImageGetColorSpace(img);
    CGColorSpaceRef space = (!shown && own && CGColorSpaceGetModel(own) == kCGColorSpaceModelRGB)
                                ? CGColorSpaceRetain(own)
                                : CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    uint32_t *src = calloc(w * h, 4);
    CGContextRef c = src ? CGBitmapContextCreate(src, w, h, 8, w * 4, space, info) : NULL;
    BOOL opaque = CGImageGetAlphaInfo(img) == kCGImageAlphaNone ||
                  CGImageGetAlphaInfo(img) == kCGImageAlphaNoneSkipFirst ||
                  CGImageGetAlphaInfo(img) == kCGImageAlphaNoneSkipLast;
    if (c) {
      CGContextSetBlendMode(c, kCGBlendModeCopy);
      CGContextDrawImage(c, CGRectMake(0, 0, w, h), img);
      CGContextRelease(c);
    }
    CGImageRelease(img);
    if (!c) {
      free(src);
      CGColorSpaceRelease(space);
      return ps_buf_empty();
    }
    if (!opaque) {
      opaque = YES;
      for (size_t i = 0; i < w * h && opaque; i++)
        opaque = (src[i] >> 24) == 0xFF;
    }
    turns = ((turns % 4) + 4) % 4;
    size_t ow = turns % 2 ? h : w, oh = turns % 2 ? w : h;
    size_t pix_bytes = ow * oh * 4;
    uint32_t *pix = malloc(pix_bytes);
    if (!pix) {
      free(src);
      CGColorSpaceRelease(space);
      return ps_buf_empty();
    }
    for (size_t y = 0; y < oh; y++) {
      uint32_t *row = pix + y * ow;
      for (size_t x = 0; x < ow; x++) {
        size_t mx, my;
        switch (turns) {
        case 1: mx = y, my = h - 1 - x; break;
        case 2: mx = w - 1 - x, my = h - 1 - y; break;
        case 3: mx = w - 1 - y, my = x; break;
        default: mx = x, my = y;
        }
        row[x] = src[my * w + (flipped ? w - 1 - mx : mx)];
      }
    }
    free(src);
    uint8_t *out;
    if (shown && opaque) {
      uint8_t *bmp = malloc(54 + pix_bytes);
      if (bmp) {
        ps_bmp_header(bmp, (int32_t)ow, (int32_t)oh);
        memcpy(bmp + 54, pix, pix_bytes);
        out = ps_buf_from_bytes(bmp, (uint32_t)(54 + pix_bytes));
        free(bmp);
      } else {
        out = ps_buf_empty();
      }
    } else {
      CGContextRef oc = CGBitmapContextCreate(pix, ow, oh, 8, ow * 4, space,
                                              opaque ? kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaNoneSkipFirst
                                                     : info);
      CGImageRef oimg = oc ? CGBitmapContextCreateImage(oc) : NULL;
      out = oimg ? encodedAs(oimg, UTTypePNG.identifier, @{}) : ps_buf_empty();
      if (oimg)
        CGImageRelease(oimg);
      if (oc)
        CGContextRelease(oc);
    }
    free(pix);
    CGColorSpaceRelease(space);
    return out;
  }
}
