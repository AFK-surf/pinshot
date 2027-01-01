#include "gif_writer.h"
#include "rec_audio_mix.h"
#include "rec_click_fx.h"
#include <os/lock.h>
#include <pion_rt.h>
#include "test_mode.h"
#import "mac_platform.h"
#import <AVFoundation/AVFoundation.h>
#import <ApplicationServices/ApplicationServices.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudio/CoreAudio.h>
#import <CoreMedia/CoreMedia.h>
#import <ImageIO/ImageIO.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <VideoToolbox/VideoToolbox.h>
#import <stdatomic.h>
#include <fcntl.h>
#include <unistd.h>

extern void mb_post(const char *, const char *, size_t, const uint8_t *, size_t);
extern void mb_app_window_clear(int wid);

static void recPostEx(NSString *state, int64_t ms, int frames, uint64_t bytes, uint64_t orig, int pct, int audio,
                      NSString *codec, NSString *path, NSString *err, int micHadSound, int64_t micLostMs) {
  NSDictionary *o = @{
    @"do" : @"rec",
    @"state" : state,
    @"ms" : @(ms),
    @"frames" : @(frames),
    @"bytes" : @(bytes),
    @"orig" : @(orig),
    @"pct" : @(pct),
    @"audio" : @(audio),
    @"codec" : codec ?: @"",
    @"path" : path ?: @"",
    @"err" : err ?: @"",
    @"mic_had_sound" : @(micHadSound),
    @"mic_lost_ms" : @(micLostMs)
  };
  NSData *json = [NSJSONSerialization dataWithJSONObject:o options:0 error:nil];
  mb_post("ps", json.bytes, json.length, NULL, 0);
}

static void recPost(NSString *state, int64_t ms, int frames, uint64_t bytes, uint64_t orig, int pct, int audio,
                    NSString *codec, NSString *path, NSString *err) {
  recPostEx(state, ms, frames, bytes, orig, pct, audio, codec, path, err, 1, -1);
}

static void recPostMicLevel(double level, int status) {
  NSDictionary *o = @{@"do" : @"rec-mic", @"level" : @(level), @"status" : @(status)};
  NSData *json = [NSJSONSerialization dataWithJSONObject:o options:0 error:nil];
  mb_post("ps", json.bytes, json.length, NULL, 0);
}

static NSString *macDefaultMicUID(void) {
  AudioDeviceID devId = kAudioObjectUnknown;
  UInt32 sz = sizeof(devId);
  AudioObjectPropertyAddress addr = {
      kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &sz, &devId) != noErr ||
      devId == kAudioObjectUnknown) {
    return @"";
  }
  CFStringRef uid = NULL;
  sz = sizeof(uid);
  AudioObjectPropertyAddress uidAddr = {
      kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
  if (AudioObjectGetPropertyData(devId, &uidAddr, 0, NULL, &sz, &uid) != noErr || !uid) {
    return @"";
  }
  NSString *res = [(__bridge NSString *)uid copy];
  CFRelease(uid);
  return res ?: @"";
}

static NSArray<AVCaptureDevice *> *macMicDevicesList(void) {
  NSArray<AVCaptureDeviceType> *types = nil;
  if (@available(macOS 14.0, *)) {
    types = @[ AVCaptureDeviceTypeMicrophone ];
  } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    types = @[ AVCaptureDeviceTypeBuiltInMicrophone, AVCaptureDeviceTypeExternalUnknown ];
#pragma clang diagnostic pop
  }
  AVCaptureDeviceDiscoverySession *sess =
      [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:types
                                                             mediaType:AVMediaTypeAudio
                                                              position:AVCaptureDevicePositionUnspecified];
  return sess.devices ?: @[];
}

int32_t ps_mic_perm(void) {
  AVAuthorizationStatus st = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
  if (st == AVAuthorizationStatusAuthorized) return 1;
  if (st == AVAuthorizationStatusNotDetermined) return 0;
  return 2;
}

void ps_mic_request_perm(void) {
  [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio
                           completionHandler:^(BOOL granted) {
                             NSDictionary *o = @{@"do" : @"rec-mic-perm", @"perm" : @(granted ? 1 : 2)};
                             NSData *json = [NSJSONSerialization dataWithJSONObject:o options:0 error:nil];
                             mb_post("ps", json.bytes, json.length, NULL, 0);
                           }];
}

uint8_t *ps_mic_devices(void) {
  NSArray<AVCaptureDevice *> *devs = macMicDevicesList();
  NSString *defUid = macDefaultMicUID();
  NSString *defName = @"";
  NSMutableArray *arr = [NSMutableArray arrayWithCapacity:devs.count];
  for (AVCaptureDevice *d in devs) {
    NSString *uid = d.uniqueID ?: @"";
    NSString *name = d.localizedName ?: @"";
    if (!uid.length || !name.length) continue;
    [arr addObject:@{@"id" : uid, @"name" : name}];
    if (defUid.length && [uid isEqualToString:defUid]) {
      defName = name;
    }
  }
  if (!defName.length && arr.count > 0) {
    defUid = arr[0][@"id"];
    defName = arr[0][@"name"];
  }
  NSDictionary *o = @{@"default_id" : defUid ?: @"", @"default_name" : defName ?: @"", @"devices" : arr};
  NSData *json = [NSJSONSerialization dataWithJSONObject:o options:0 error:nil];
  if (!json) return ps_buf_empty();
  return ps_buf_from_bytes(json.bytes, json.length);
}

static BOOL micWatchOn = NO;
static dispatch_queue_t micWatchQueue;
static AudioObjectPropertyListenerBlock micWatchBlock;
static void recNotifyMicDevicesChanged(void);

void ps_mic_watch(int32_t on) {
  AudioObjectPropertyAddress defAddr = {
      kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
  AudioObjectPropertyAddress devAddr = {
      kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
  if (on && !micWatchOn) {
    if (!micWatchQueue) {
      micWatchQueue = dispatch_queue_create("pinshot.mic.watch", DISPATCH_QUEUE_SERIAL);
    }
    micWatchBlock = ^(UInt32 inNumberAddresses, const AudioObjectPropertyAddress *inAddresses) {
      (void)inNumberAddresses;
      (void)inAddresses;
      const char *msg = "{\"do\":\"rec-mic-devices\"}";
      mb_post("ps", msg, strlen(msg), NULL, 0);
      recNotifyMicDevicesChanged();
    };
    AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &defAddr, micWatchQueue, micWatchBlock);
    AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &devAddr, micWatchQueue, micWatchBlock);
    micWatchOn = YES;
  } else if (!on && micWatchOn) {
    if (micWatchBlock && micWatchQueue) {
      AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &defAddr, micWatchQueue, micWatchBlock);
      AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &devAddr, micWatchQueue, micWatchBlock);
    }
    micWatchBlock = nil;
    micWatchOn = NO;
  }
}

static uint64_t fileSize(NSString *path) {
  return [[NSFileManager.defaultManager attributesOfItemAtPath:path error:nil] fileSize];
}


static double targetBps(int codec, int qual, int w, int h, int fps) {
  double ef = fps > 30 ? 30.0 + (fps - 30) * 0.35 : fps;
  double px = (double)w * h * ef;
  int qi = qual < 0 ? 0 : qual > 3 ? 3 : qual;
  double hiMul = fps > 60 ? 1.5 : 1.0;
  static const double bppH[] = {0.075, 0.048, 0.024, 0.011}, loH[] = {900000, 550000, 280000, 150000},
                      hiH[] = {16000000, 8000000, 3500000, 1500000};
  static const double bpp4[] = {0.115, 0.072, 0.038, 0.018}, lo4[] = {1300000, 800000, 420000, 220000},
                      hi4[] = {24000000, 12000000, 5200000, 2200000};
  double v = px * (codec == 0 ? bppH[qi] : bpp4[qi]);
  double lo = codec == 0 ? loH[qi] : lo4[qi], hi = (codec == 0 ? hiH[qi] : hi4[qi]) * hiMul;
  return v < lo ? lo : v > hi ? hi : v;
}

static NSData *previewBmp(CVPixelBufferRef pb) {
  if (!pb)
    return nil;
  OSType fmt = CVPixelBufferGetPixelFormatType(pb);
  BOOL isNv12 = fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
                fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
  if (!isNv12 && fmt != kCVPixelFormatType_32BGRA)
    return nil;
  BOOL fullRange = fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
  CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
  int w = (int)CVPixelBufferGetWidth(pb), h = (int)CVPixelBufferGetHeight(pb);
  const uint8_t *bgra = isNv12 ? NULL : (const uint8_t *)CVPixelBufferGetBaseAddress(pb);
  size_t pitch = isNv12 ? 0 : CVPixelBufferGetBytesPerRow(pb);
  const uint8_t *yPlane = isNv12 ? (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0) : NULL;
  const uint8_t *uvPlane = isNv12 ? (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1) : NULL;
  size_t yPitch = isNv12 ? CVPixelBufferGetBytesPerRowOfPlane(pb, 0) : 0;
  size_t uvPitch = isNv12 ? CVPixelBufferGetBytesPerRowOfPlane(pb, 1) : 0;
  if (w <= 0 || h <= 0 || (isNv12 && (!yPlane || !uvPlane)) || (!isNv12 && !bgra)) {
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return nil;
  }
  const int pw = 352, ph = 368;
  double srcAsp = (double)w / h, dstAsp = (double)pw / ph;
  int cx0 = 0, cy0 = 0, cw = w, ch = h;
  if (srcAsp > dstAsp) {
    cw = MAX(1, MIN(w, (int)(h * dstAsp + 0.5)));
    cx0 = (w - cw) / 2;
  } else {
    ch = MAX(1, MIN(h, (int)(w / dstAsp + 0.5)));
    cy0 = (h - ch) / 2;
  }
  NSMutableData *out = [NSMutableData dataWithLength:54 + (size_t)pw * ph * 4];
  uint8_t *hdr = out.mutableBytes;
  rec_bmp_header(hdr, pw, ph);
  uint8_t *dst = hdr + 54;
  for (int y = 0; y < ph; y++) {
    double t = (double)y / (ph - 1), scrim = 0;
    if (t < 0.22)
      scrim = 0.06 * (1.0 - t / 0.22);
    else if (t > 0.42) {
      double u = (t - 0.42) / 0.58;
      scrim = 0.88 * u * u * (1.45 - 0.45 * u);
    }
    double keep = 1.0 - scrim;
    int y0 = cy0 + y * ch / ph, y1 = cy0 + (y + 1) * ch / ph;
    if (y1 <= y0)
      y1 = y0 + 1;
    if (y1 > h)
      y1 = h;
    uint8_t *d = dst + (size_t)y * pw * 4;
    for (int x = 0; x < pw; x++) {
      int x0 = cx0 + x * cw / pw, x1 = cx0 + (x + 1) * cw / pw;
      if (x1 <= x0)
        x1 = x0 + 1;
      if (x1 > w)
        x1 = w;
      uint32_t sb = 0, sg = 0, sr = 0, cnt = 0;
      if (isNv12) {
        for (int yy = y0; yy < y1; yy++) {
          const uint8_t *yr = yPlane + (size_t)yy * yPitch;
          const uint8_t *uvr = uvPlane + (size_t)(yy >> 1) * uvPitch;
          for (int xx = x0; xx < x1; xx++, cnt++) {
            int Y = (int)yr[xx];
            int U = (int)uvr[(xx & ~1)] - 128;
            int V = (int)uvr[(xx & ~1) + 1] - 128;
            int r, g, b;
            if (fullRange) {
              r = Y + ((403 * V + 128) >> 8);
              g = Y - ((48 * U + 120 * V + 128) >> 8);
              b = Y + ((475 * U + 128) >> 8);
            } else {
              int c = 298 * (Y - 16);
              r = (c + 459 * V + 128) >> 8;
              g = (c - 55 * U - 136 * V + 128) >> 8;
              b = (c + 541 * U + 128) >> 8;
            }
            sr += (uint32_t)(r < 0 ? 0 : (r > 255 ? 255 : r));
            sg += (uint32_t)(g < 0 ? 0 : (g > 255 ? 255 : g));
            sb += (uint32_t)(b < 0 ? 0 : (b > 255 ? 255 : b));
          }
        }
      } else {
        for (int yy = y0; yy < y1; yy++) {
          const uint8_t *s = bgra + (size_t)yy * pitch;
          for (int xx = x0; xx < x1; xx++, cnt++) {
            sb += s[xx * 4];
            sg += s[xx * 4 + 1];
            sr += s[xx * 4 + 2];
          }
        }
      }
      d[x * 4] = (uint8_t)((double)sb / cnt * keep + 17.0 * scrim + 0.5);
      d[x * 4 + 1] = (uint8_t)((double)sg / cnt * keep + 13.0 * scrim + 0.5);
      d[x * 4 + 2] = (uint8_t)((double)sr / cnt * keep + 12.0 * scrim + 0.5);
      d[x * 4 + 3] = 255;
    }
  }
  CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
  return out;
}

static struct {
  BOOL prepared;
  int x, y, w, h;
  int mx, my, mw, mh;
  int aspectW, aspectH;
  int session;
  BOOL inputShow;
} R;
static NSScreen *recScreen;
static NSMutableSet<NSNumber *> *excluded;
static NSMutableSet<NSNumber *> *recUiWids;

static BOOL recPointOverUi(NSPoint screenPt) {
  BOOL hit = NO;
  for (NSNumber *wid in [recUiWids.allObjects copy]) {
    if (ps_window_hit_solid(wid.intValue, screenPt))
      hit = YES;
  }
  if (hit)
    ps_hit_inset_sync_now();
  return hit;
}

static NSRect regionPoints(void) {
  return ps_screen_points(recScreen, NSMakeRect(R.x, R.y, R.w, R.h));
}

static void postRect(void) {
  NSString *s =
      [NSString stringWithFormat:@"{\"do\":\"rec-rect\",\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d}", R.x, R.y, R.w, R.h];
  mb_post("ps", s.UTF8String, strlen(s.UTF8String), NULL, 0);
}

static NSColor *rgb(int c) {
  return [NSColor colorWithSRGBRed:((c >> 16) & 255) / 255.0 green:((c >> 8) & 255) / 255.0 blue:(c & 255) / 255.0
                             alpha:1];
}

@interface PSRecFrameView : NSView
@property NSScreen *screen;
@property NSColor *color;
@property BOOL dashed, handles;
@end

@interface PSRecFrameWindow : NSPanel
@end
@implementation PSRecFrameWindow
- (BOOL)canBecomeKeyWindow {
  return NO;
}
- (BOOL)canBecomeMainWindow {
  return NO;
}
@end

static const CGFloat framePad = 10;
static PSRecFrameWindow *frameWin;
static PSRecFrameView *frameView;
static void recDrawRegion(void);

static void framePlace(void) {
  if (!frameWin)
    return;
  NSRect r = NSInsetRect(regionPoints(), -framePad, -framePad);
  [frameWin setFrame:r display:YES];
  frameView.needsDisplay = YES;
}

static NSBezierPath *ps_superellipse_path(NSRect r, CGFloat rad) {
  CGFloat w = NSWidth(r), h = NSHeight(r);
  CGFloat room = MIN(w, h) * 0.5;
  CGFloat rc = MAX(0.0, MIN(rad, room));
  if (rc <= 0.01)
    return [NSBezierPath bezierPathWithRect:r];
  CGFloat s = MAX(0.0, MIN(1.0, (room - rc) / (0.25 * rc)));
  CGFloat rr = MIN(rc * (1.0 + 0.25 * s), room);
  CGFloat kappa = 0.55228475 + (0.7621 - 0.55228475) * s;
  CGFloat c = rr * (1.0 - kappa);
  CGFloat x0 = NSMinX(r), y0 = NSMinY(r), x1 = NSMaxX(r), y1 = NSMaxY(r);
  NSBezierPath *p = [NSBezierPath bezierPath];
  [p moveToPoint:NSMakePoint(x0 + rr, y0)];
  [p lineToPoint:NSMakePoint(x1 - rr, y0)];
  [p curveToPoint:NSMakePoint(x1, y0 + rr)
      controlPoint1:NSMakePoint(x1 - c, y0)
      controlPoint2:NSMakePoint(x1, y0 + c)];
  [p lineToPoint:NSMakePoint(x1, y1 - rr)];
  [p curveToPoint:NSMakePoint(x1 - rr, y1)
      controlPoint1:NSMakePoint(x1, y1 - c)
      controlPoint2:NSMakePoint(x1 - c, y1)];
  [p lineToPoint:NSMakePoint(x0 + rr, y1)];
  [p curveToPoint:NSMakePoint(x0, y1 - rr)
      controlPoint1:NSMakePoint(x0 + c, y1)
      controlPoint2:NSMakePoint(x0, y1 - c)];
  [p lineToPoint:NSMakePoint(x0, y0 + rr)];
  [p curveToPoint:NSMakePoint(x0 + rr, y0)
      controlPoint1:NSMakePoint(x0, y0 + c)
      controlPoint2:NSMakePoint(x0 + c, y0)];
  [p closePath];
  return p;
}

@implementation PSRecFrameView {
  int dragMode;
  int dragX, dragY;
  NSPoint dragFrom;
  int fromX, fromY, fromW, fromH;
}
- (BOOL)isFlipped {
  return YES;
}
- (BOOL)acceptsFirstMouse:(NSEvent *)e {
  return YES;
}
- (NSRect)borderRect {
  NSRect b = NSInsetRect(self.bounds, framePad - 2, framePad - 2);
  NSRect s = self.screen.frame;
  NSRect onScreen = [self.window convertRectFromScreen:NSInsetRect(s, 2, 2)];
  onScreen = [self convertRect:onScreen fromView:nil];
  return NSIntersectionRect(b, onScreen);
}
- (NSBezierPath *)roundRect:(NSRect)r {
  CGFloat rad = MIN(6, MIN(NSWidth(r), NSHeight(r)) * 0.5 * 0.35);
  return ps_superellipse_path(r, rad);
}
- (void)drawRect:(NSRect)dirty {
  NSRect r = [self borderRect];
  if (NSIsEmptyRect(r))
    return;
  CGContextRef c = NSGraphicsContext.currentContext.CGContext;
  NSColor *col = [self.color colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
  if (self.handles) {
    [[NSColor colorWithWhite:0 alpha:0.004] setFill];
    [NSBezierPath fillRect:r];
    NSBezierPath *grip = [self roundRect:r];
    grip.lineWidth = 20;
    [[NSColor colorWithWhite:0 alpha:0.01] setStroke];
    [grip stroke];
  }
  CGFloat halfW = self.handles ? 0.95 : 1.1;
  CGContextSaveGState(c);
  CGContextSetShadowWithColor(c, CGSizeZero, 6, [col colorWithAlphaComponent:0.55].CGColor);
  NSBezierPath *p = [self roundRect:r];
  p.lineWidth = halfW * 2;
  [[col colorWithAlphaComponent:0.28] setStroke];
  [p stroke];
  CGContextRestoreGState(c);
  p.lineWidth = (halfW + 1.35) * 2;
  [[NSColor colorWithWhite:0 alpha:0.32] setStroke];
  [p stroke];
  p.lineWidth = halfW * 2;
  if (self.dashed) {
    CGFloat dash[] = {7, 6};
    [p setLineDash:dash count:2 phase:0];
  }
  [[col colorWithAlphaComponent:0.9] setStroke];
  [p stroke];
  if (!self.handles)
    return;
  NSColor *light = [NSColor colorWithSRGBRed:MIN(1, col.redComponent + 0.28)
                                       green:MIN(1, col.greenComponent + 0.28)
                                        blue:MIN(1, col.blueComponent + 0.28)
                                       alpha:1];
  CGFloat blen = MAX(MIN(MIN(NSWidth(r), NSHeight(r)) * 0.16, 16), 9);
  blen = MIN(blen, MIN(NSWidth(r), NSHeight(r)) * 0.45);
  CGFloat rad = MIN(6, MIN(NSWidth(r), NSHeight(r)) * 0.5 * 0.35);
  NSBezierPath *marks = [NSBezierPath bezierPath];
  CGFloat x0 = NSMinX(r), y0 = NSMinY(r), x1 = NSMaxX(r), y1 = NSMaxY(r);
  CGFloat xs[] = {x0, x1}, ys[] = {y0, y1};
  for (int i = 0; i < 2; i++)
    for (int j = 0; j < 2; j++) {
      CGFloat x = xs[i], y = ys[j], sx = i ? -1 : 1, sy = j ? -1 : 1;
      [marks moveToPoint:NSMakePoint(x + sx * blen, y)];
      [marks lineToPoint:NSMakePoint(x + sx * rad, y)];
      [marks curveToPoint:NSMakePoint(x, y + sy * rad) controlPoint1:NSMakePoint(x, y) controlPoint2:NSMakePoint(x, y)];
      [marks lineToPoint:NSMakePoint(x, y + sy * blen)];
    }
  if (R.w >= 54 * recScreen.backingScaleFactor) {
    CGFloat mx = NSMidX(r);
    [marks moveToPoint:NSMakePoint(mx - 7, y0)];
    [marks lineToPoint:NSMakePoint(mx + 7, y0)];
    [marks moveToPoint:NSMakePoint(mx - 7, y1)];
    [marks lineToPoint:NSMakePoint(mx + 7, y1)];
  }
  if (R.h >= 54 * recScreen.backingScaleFactor) {
    CGFloat my = NSMidY(r);
    [marks moveToPoint:NSMakePoint(x0, my - 7)];
    [marks lineToPoint:NSMakePoint(x0, my + 7)];
    [marks moveToPoint:NSMakePoint(x1, my - 7)];
    [marks lineToPoint:NSMakePoint(x1, my + 7)];
  }
  marks.lineCapStyle = NSLineCapStyleRound;
  marks.lineJoinStyle = NSLineJoinStyleRound;
  marks.lineWidth = 3.3 + 2.7;
  [[NSColor colorWithWhite:0 alpha:0.42] setStroke];
  [marks stroke];
  marks.lineWidth = 3.3;
  [light setStroke];
  [marks stroke];
}
- (int)hitKind:(NSPoint)p x:(int *)hx y:(int *)hy {
  NSRect r = [self borderRect];
  CGFloat reach = 11, corner = 20;
  *hx = *hy = 0;
  if (!NSPointInRect(p, NSInsetRect(r, -reach, -reach)))
    return 0;
  if (NSPointInRect(p, NSInsetRect(r, reach, reach)))
    return 2;
  if (fabs(p.x - NSMinX(r)) <= reach)
    *hx = -1;
  else if (fabs(p.x - NSMaxX(r)) <= reach)
    *hx = 1;
  if (fabs(p.y - NSMinY(r)) <= reach)
    *hy = -1;
  else if (fabs(p.y - NSMaxY(r)) <= reach)
    *hy = 1;
  if (*hx && !*hy)
    *hy = p.y <= NSMinY(r) + corner ? -1 : p.y >= NSMaxY(r) - corner ? 1 : 0;
  else if (*hy && !*hx)
    *hx = p.x <= NSMinX(r) + corner ? -1 : p.x >= NSMaxX(r) - corner ? 1 : 0;
  return (*hx || *hy) ? 1 : 0;
}
- (NSView *)hitTest:(NSPoint)p {
  if (!self.handles)
    return nil;
  NSPoint inWin = self.superview ? [self.superview convertPoint:p toView:nil] : p;
  if (recPointOverUi([self.window convertPointToScreen:inWin]))
    return nil;
  int hx, hy;
  return [self hitKind:[self convertPoint:p fromView:self.superview] x:&hx y:&hy] ? self : nil;
}
static NSCursor *cursorFor(int mode, int hx, int hy, BOOL dragging) {
  if (mode == 2)
    return dragging ? NSCursor.closedHandCursor : NSCursor.openHandCursor;
  if (@available(macOS 15.0, *)) {
    NSCursorFrameResizePosition pos = hx < 0   ? (hy < 0 ? NSCursorFrameResizePositionTopLeft
                                                         : hy > 0 ? NSCursorFrameResizePositionBottomLeft
                                                                  : NSCursorFrameResizePositionLeft)
                                      : hx > 0 ? (hy < 0 ? NSCursorFrameResizePositionTopRight
                                                         : hy > 0 ? NSCursorFrameResizePositionBottomRight
                                                                  : NSCursorFrameResizePositionRight)
                                               : (hy < 0 ? NSCursorFrameResizePositionTop
                                                         : NSCursorFrameResizePositionBottom);
    return [NSCursor frameResizeCursorFromPosition:pos inDirections:NSCursorFrameResizeDirectionsAll];
  }
  if (hx && !hy)
    return NSCursor.resizeLeftRightCursor;
  if (hy && !hx)
    return NSCursor.resizeUpDownCursor;
  return NSCursor.crosshairCursor;
}
- (void)updateTrackingAreas {
  [super updateTrackingAreas];
  for (NSTrackingArea *a in self.trackingAreas)
    [self removeTrackingArea:a];
  [self addTrackingArea:[[NSTrackingArea alloc]
                            initWithRect:self.bounds
                                 options:NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited |
                                         NSTrackingActiveAlways | NSTrackingInVisibleRect
                                   owner:self
                                userInfo:nil]];
}
- (void)mouseMoved:(NSEvent *)e {
  if (self.handles && recPointOverUi([self.window convertPointToScreen:e.locationInWindow])) {
    [NSCursor.arrowCursor set];
    return;
  }
  int hx, hy;
  int mode = self.handles ? [self hitKind:[self convertPoint:e.locationInWindow fromView:nil] x:&hx y:&hy] : 0;
  if (mode)
    [cursorFor(mode, hx, hy, NO) set];
  else
    [NSCursor.arrowCursor set];
}
- (void)mouseExited:(NSEvent *)e {
  if (!dragMode)
    [NSCursor.arrowCursor set];
}
- (void)mouseDown:(NSEvent *)e {
  if (self.handles && recPointOverUi([self.window convertPointToScreen:e.locationInWindow]))
    return;
  int hx, hy;
  int mode = self.handles ? [self hitKind:[self convertPoint:e.locationInWindow fromView:nil] x:&hx y:&hy] : 0;
  if (!mode)
    return;
  dragMode = mode;
  dragX = hx;
  dragY = hy;
  dragFrom = [self.window convertPointToScreen:e.locationInWindow];
  fromX = R.x, fromY = R.y, fromW = R.w, fromH = R.h;
  [cursorFor(mode, hx, hy, YES) set];
}
- (void)mouseDragged:(NSEvent *)e {
  if (!dragMode)
    return;
  CGFloat k = recScreen.backingScaleFactor;
  NSPoint p = [self.window convertPointToScreen:e.locationInWindow];
  int dx = (int)lround((p.x - dragFrom.x) * k), dy = (int)lround((dragFrom.y - p.y) * k);
  int minSz = (int)(64 * k / 2) * 2;
  int ml = R.mx, mt = R.my, mr = R.mx + R.mw, mb = R.my + R.mh;
  if (dragMode == 2) {
    int nx = MAX(ml, MIN(mr - fromW, fromX + dx));
    int ny = MAX(mt, MIN(mb - fromH, fromY + dy));
    if (nx != R.x || ny != R.y) {
      R.x = nx, R.y = ny;
      framePlace();
      postRect();
    }
    return;
  }
  int arw = R.aspectW, arh = R.aspectH;
  if ((arw <= 0 || arh <= 0) && (e.modifierFlags & NSEventModifierFlagShift) != 0 && fromW > 0 && fromH > 0) {
    arw = fromW;
    arh = fromH;
  }
  int nx = R.x, ny = R.y, nw = R.w, nh = R.h;
  BOOL ok = NO;
  if (arw > 0 && arh > 0) {
    ok = rec_resize_aspect(dragX, dragY, fromX, fromY, fromW, fromH, dx, dy, arw, arh, ml, mt, mr, mb, minSz,
                           &nx, &ny, &nw, &nh);
  } else {
    int x0 = fromX, y0 = fromY, x1 = fromX + fromW, y1 = fromY + fromH;
    if (dragX < 0)
      x0 = MAX(ml, MIN(x1 - minSz, x0 + dx));
    else if (dragX > 0)
      x1 = MIN(mr, MAX(x0 + minSz, x1 + dx));
    if (dragY < 0)
      y0 = MAX(mt, MIN(y1 - minSz, y0 + dy));
    else if (dragY > 0)
      y1 = MIN(mb, MAX(y0 + minSz, y1 + dy));
    nw = MAX(minSz, (x1 - x0) & ~1), nh = MAX(minSz, (y1 - y0) & ~1);
    nx = MAX(ml, dragX < 0 ? x1 - nw : x0), ny = MAX(mt, dragY < 0 ? y1 - nh : y0);
    if (nx + nw > mr)
      nw = (mr - nx) & ~1;
    if (ny + nh > mb)
      nh = (mb - ny) & ~1;
    ok = nw >= minSz && nh >= minSz;
  }
  if (ok && (nx != R.x || ny != R.y || nw != R.w || nh != R.h)) {
    R.x = nx, R.y = ny, R.w = nw, R.h = nh;
    framePlace();
    postRect();
  }
}
- (void)mouseUp:(NSEvent *)e {
  if (!dragMode)
    return;
  dragMode = 0;
  dragX = dragY = 0;
  recDrawRegion();
  postRect();
}
@end

static PSRecFrameWindow *frameWindowMade(void) {
  PSRecFrameWindow *w = [[PSRecFrameWindow alloc] initWithContentRect:NSMakeRect(0, 0, 16, 16)
                                                            styleMask:NSWindowStyleMaskBorderless |
                                                                      NSWindowStyleMaskNonactivatingPanel
                                                              backing:NSBackingStoreBuffered
                                                                defer:NO];
  w.opaque = NO;
  w.backgroundColor = NSColor.clearColor;
  w.hasShadow = NO;
  w.releasedWhenClosed = NO;
  w.level = NSFloatingWindowLevel;
  w.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary |
                         NSWindowCollectionBehaviorStationary | NSWindowCollectionBehaviorIgnoresCycle;
  w.ignoresMouseEvents = YES;
  w.contentView = [[PSRecFrameView alloc] initWithFrame:NSMakeRect(0, 0, 16, 16)];
  return w;
}

static void frameShow(NSColor *color, BOOL dashed, BOOL handles) {
  const char *cl = getenv("PINSHOT_TEST_CLOAKED");
  if (cl && cl[0])
    return;
  if (!frameWin) {
    frameWin = frameWindowMade();
    if (!getenv("PINSHOT_REC_SHOW"))
      frameWin.sharingType = NSWindowSharingNone;
    frameView = (PSRecFrameView *)frameWin.contentView;
    [excluded addObject:@(frameWin.windowNumber)];
  }
  frameView.screen = recScreen;
  frameView.color = color;
  frameView.dashed = dashed;
  frameView.handles = handles;
  frameWin.ignoresMouseEvents = !handles;
  framePlace();
  [frameWin orderFrontRegardless];
}

NSWindow *ps_region_frame(NSWindow *w, NSScreen *s, NSRect px, int c, int dashed) {
  if (!w)
    w = frameWindowMade();
  PSRecFrameView *v = (PSRecFrameView *)w.contentView;
  v.screen = s;
  v.color = rgb(c);
  v.dashed = dashed != 0;
  v.handles = NO;
  [w setFrame:NSInsetRect(ps_screen_points(s, px), -framePad, -framePad) display:YES];
  v.needsDisplay = YES;
  [w orderFrontRegardless];
  return w;
}

void ps_region_frame_close(NSWindow *w) {
  [w orderOut:nil];
  [w close];
}

static void frameHide(void) {
  if (!frameWin)
    return;
  [excluded removeObject:@(frameWin.windowNumber)];
  [frameWin orderOut:nil];
  [frameWin close];
  frameWin = nil;
  frameView = nil;
}

typedef struct {
  float x, y;
  double start_host;
  int button;
} MacClickRaw;

static os_unfair_lock gClickLock = OS_UNFAIR_LOCK_INIT;
static MacClickRaw gMacClicks[REC_CLICK_MAX];
static int gMacClickCount = 0;

static void macClearClicks(void) {
  os_unfair_lock_lock(&gClickLock);
  gMacClickCount = 0;
  os_unfair_lock_unlock(&gClickLock);
}

static void macPushClick(float x, float y, double host_s, int button) {
  os_unfair_lock_lock(&gClickLock);
  if (gMacClickCount >= REC_CLICK_MAX) {
    memmove(gMacClicks, gMacClicks + 1, sizeof(MacClickRaw) * (REC_CLICK_MAX - 1));
    gMacClickCount = REC_CLICK_MAX - 1;
  }
  gMacClicks[gMacClickCount++] = (MacClickRaw){x, y, host_s, button};
  os_unfair_lock_unlock(&gClickLock);
}

static int macSampleClicks(double host_s, RecClickEvent out[REC_CLICK_MAX]) {
  os_unfair_lock_lock(&gClickLock);
  int n = 0;
  for (int i = 0; i < gMacClickCount; i++) {
    double age = host_s - gMacClicks[i].start_host;
    if (age >= 0.0 && age < (double)REC_CLICK_DUR_S) {
      out[n].x = gMacClicks[i].x;
      out[n].y = gMacClicks[i].y;
      out[n].age_s = (float)age;
      out[n].button = gMacClicks[i].button;
      n++;
    }
  }
  os_unfair_lock_unlock(&gClickLock);
  return n;
}

static double hostSeconds(void);
static void macWakeClickPump(void);

@interface PSRecDrawView : NSView
@end

static NSWindow *drawWin;
static PSRecDrawView *drawView;
static id mouseMonitor, keyMonitor;
static NSTimer *drawTimer;
static BOOL drawRecording;
static BOOL drawCursor;
static NSArray<NSString *> *caps;
static double capsStart;
static const double keyHoldMs = 1100, keyFadeMs = 350;

static BOOL drawBusy(double now) {
  return caps && now < capsStart + keyHoldMs + keyFadeMs;
}

@implementation PSRecDrawView
- (BOOL)isFlipped {
  return YES;
}
- (NSView *)hitTest:(NSPoint)p {
  return nil;
}
- (void)drawRect:(NSRect)dirty {
  (void)dirty;
  double now = ps_now_ms();
  if (!caps.count)
    return;
  double age = now - capsStart;
  double alpha = age > keyHoldMs ? 1 - (age - keyHoldMs) / keyFadeMs : 1;
  if (alpha <= 0.01)
    return;
  CGFloat ch = NSHeight(self.bounds) < 320 / 2.0 * 2 ? 28 : 34, gap = 6, total = 0;
  NSFont *font = [NSFont systemFontOfSize:ch * 0.48 weight:NSFontWeightBold];
  NSMutableParagraphStyle *mid = [NSMutableParagraphStyle new];
  mid.alignment = NSTextAlignmentCenter;
  NSDictionary *look = @{
    NSFontAttributeName : font,
    NSForegroundColorAttributeName : [NSColor colorWithWhite:1 alpha:245 / 255.0 * alpha],
    NSParagraphStyleAttributeName : mid
  };
  NSMutableArray<NSNumber *> *ws = [NSMutableArray array];
  for (NSString *c in caps) {
    CGFloat w = MAX(ch, [c sizeWithAttributes:look].width + 18);
    [ws addObject:@(w)];
    total += w;
  }
  total += gap * (caps.count - 1);
  CGFloat h = NSHeight(self.bounds), x = (NSWidth(self.bounds) - total) / 2;
  CGFloat y = MAX(8, h - ch - MIN(28, h * 0.08));
  for (NSUInteger i = 0; i < caps.count; i++) {
    CGFloat w = ws[i].doubleValue;
    NSBezierPath *shade = ps_superellipse_path(NSMakeRect(x, y + 2.5, w, ch), 8);
    [[NSColor colorWithWhite:0 alpha:95 / 255.0 * alpha] setFill];
    [shade fill];
    NSBezierPath *cap = ps_superellipse_path(NSMakeRect(x, y, w, ch), 8);
    [[NSColor colorWithSRGBRed:24 / 255.0 green:26 / 255.0 blue:31 / 255.0 alpha:230 / 255.0 * alpha] setFill];
    [cap fill];
    cap.lineWidth = 1.2;
    [[NSColor colorWithWhite:1 alpha:56 / 255.0 * alpha] setStroke];
    [cap stroke];
    CGFloat th = font.ascender - font.descender;
    [caps[i] drawInRect:NSMakeRect(x, y + (ch - th) / 2, w, th) withAttributes:look];
    x += w + gap;
  }
}
@end

static BOOL drawShown;

static void drawSchedule(double now);

static void drawTick(void) {
  [drawTimer invalidate];
  drawTimer = nil;
  double now = ps_now_ms();
  if (caps && now >= capsStart + keyHoldMs + keyFadeMs)
    caps = nil;
  if (!drawBusy(now)) {
    if (drawShown) {
      [drawWin orderOut:nil];
      drawShown = NO;
    }
    return;
  }
  if (!drawShown && drawWin) {
    [drawWin orderFrontRegardless];
    drawShown = YES;
  }
  drawView.needsDisplay = YES;
  drawSchedule(now);
}

static void drawSchedule(double now) {
  [drawTimer invalidate];
  drawTimer = nil;
  double delaySec = 0;
  if (caps) {
    double fadeAt = capsStart + keyHoldMs;
    delaySec = now >= fadeAt ? (1.0 / 60.0) : MAX(0.004, (fadeAt - now) / 1000.0);
  }
  if (delaySec > 0) {
    drawTimer = [NSTimer scheduledTimerWithTimeInterval:delaySec
                                                repeats:NO
                                                  block:^(NSTimer *t) {
                                                    (void)t;
                                                    drawTick();
                                                  }];
  }
}

static void drawWake(void) {
  if (!drawWin)
    return;
  if (!drawShown) {
    [drawWin orderFrontRegardless];
    drawShown = YES;
  }
  drawView.needsDisplay = YES;
  drawSchedule(ps_now_ms());
}

static NSString *keyLabel(NSEvent *e) {
  switch (e.keyCode) {
  case 36:
  case 76:
    return @"↩";
  case 53:
    return @"Esc";
  case 49:
    return @"Space";
  case 48:
    return @"⇥";
  case 51:
    return @"⌫";
  case 117:
    return @"⌦";
  case 115:
    return @"Home";
  case 119:
    return @"End";
  case 116:
    return @"PgUp";
  case 121:
    return @"PgDn";
  case 123:
    return @"←";
  case 124:
    return @"→";
  case 125:
    return @"↓";
  case 126:
    return @"↑";
  }
  static const int fkeys[] = {122, 120, 99, 118, 96, 97, 98, 100, 101, 109, 103, 111};
  for (int i = 0; i < 12; i++)
    if (e.keyCode == fkeys[i])
      return [NSString stringWithFormat:@"F%d", i + 1];
  NSString *s = e.charactersIgnoringModifiers.uppercaseString;
  if (!s.length || [s characterAtIndex:0] < 0x20 || ([s characterAtIndex:0] >= 0xF700 && [s characterAtIndex:0] <= 0xF8FF))
    return nil;
  return s;
}

static void drawSync(void) {
  BOOL wantKeys = R.prepared && R.inputShow && drawRecording;
  BOOL wantClicks = wantKeys && drawCursor;
  if (!wantClicks) {
    if (mouseMonitor) {
      [NSEvent removeMonitor:mouseMonitor];
      mouseMonitor = nil;
    }
    macClearClicks();
  }
  if (!wantKeys) {
    if (keyMonitor)
      [NSEvent removeMonitor:keyMonitor];
    keyMonitor = nil;
    [drawTimer invalidate];
    drawTimer = nil;
    caps = nil;
    [drawWin orderOut:nil];
    [drawWin close];
    drawWin = nil;
    drawView = nil;
    drawShown = NO;
    return;
  }
  if (!drawWin) {
    drawWin = [[NSWindow alloc] initWithContentRect:regionPoints()
                                          styleMask:NSWindowStyleMaskBorderless
                                            backing:NSBackingStoreBuffered
                                              defer:NO];
    drawWin.opaque = NO;
    drawWin.backgroundColor = NSColor.clearColor;
    drawWin.hasShadow = NO;
    drawWin.releasedWhenClosed = NO;
    drawWin.ignoresMouseEvents = YES;
    drawWin.level = NSStatusWindowLevel;
    drawWin.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                 NSWindowCollectionBehaviorFullScreenAuxiliary |
                                 NSWindowCollectionBehaviorStationary | NSWindowCollectionBehaviorIgnoresCycle;
    drawView = [[PSRecDrawView alloc] initWithFrame:NSMakeRect(0, 0, 1, 1)];
    drawWin.contentView = drawView;
  }
  [drawWin setFrame:regionPoints() display:NO];
  if (drawShown)
    [drawWin orderFrontRegardless];
  if (wantClicks && !mouseMonitor)
    mouseMonitor = [NSEvent
        addGlobalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown |
                                              NSEventMaskOtherMouseDown
                                      handler:^(NSEvent *e) {
                                        NSPoint p = e.window ? [e.window convertPointToScreen:e.locationInWindow] : e.locationInWindow;
                                        NSRect r = regionPoints();
                                        if (!NSPointInRect(p, r))
                                          return;
                                        CGFloat k = recScreen ? recScreen.backingScaleFactor : 1.0;
                                        int btn = e.type == NSEventTypeRightMouseDown   ? 2
                                                  : e.type == NSEventTypeOtherMouseDown ? 1
                                                                                        : 0;
                                        macPushClick((float)((p.x - NSMinX(r)) * k), (float)((NSMaxY(r) - p.y) * k),
                                                     hostSeconds(), btn);
                                        macWakeClickPump();
                                      }];
  if (!keyMonitor && AXIsProcessTrusted())
    keyMonitor = [NSEvent addGlobalMonitorForEventsMatchingMask:NSEventMaskKeyDown
                                                        handler:^(NSEvent *e) {
                                                          NSString *k = keyLabel(e);
                                                          if (!k)
                                                            return;
                                                          NSEventModifierFlags m = e.modifierFlags;
                                                          NSMutableArray *c = [NSMutableArray array];
                                                          if (m & NSEventModifierFlagControl)
                                                            [c addObject:@"⌃"];
                                                          if (m & NSEventModifierFlagOption)
                                                            [c addObject:@"⌥"];
                                                          if (m & NSEventModifierFlagShift)
                                                            [c addObject:@"⇧"];
                                                          if (m & NSEventModifierFlagCommand)
                                                            [c addObject:@"⌘"];
                                                          [c addObject:k];
                                                          caps = c;
                                                          capsStart = ps_now_ms();
                                                          drawWake();
                                                        }];
}

static void recDrawRegion(void) {
  if (drawWin)
    [drawWin setFrame:regionPoints() display:NO];
}

void ps_rec_input_show(int32_t on) {
  R.inputShow = on != 0;
  drawSync();
}

@interface PSRecorder : NSObject <SCStreamOutput, SCStreamDelegate>
@end

static PSRecorder *recorder;
static atomic_int recRunning;
static atomic_int recPaused;

static NSString *masterPath, *masterMicPath, *masterCodec;
static uint64_t masterBytes;
static int64_t masterMs;
static int masterW, masterH, masterFps, masterAudio;
static int masterMicHadSound = 1;
static int64_t masterMicLostMs = -1;
static NSData *masterPreview;

static NSString *tempPath(void) {
  return [NSTemporaryDirectory()
      stringByAppendingPathComponent:[NSString stringWithFormat:@"PinShot_rec_%d_%llu.mp4",
                                                                NSProcessInfo.processInfo.processIdentifier,
                                                                (unsigned long long)(ps_now_ms() * 1000)]];
}

static NSString *tempMicPathFor(NSString *mp4Path) {
  return [[mp4Path stringByDeletingPathExtension] stringByAppendingPathExtension:@"pcm"];
}

static double hostSeconds(void) { return CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock())); }

@implementation PSRecorder {
 @public
  int session, fps, w, h;
  BOOL cursor, wantAudio, wantMic;
  NSString *micId;
  NSString *lockedMicId;
  SCStream *stream;
  SCStreamConfiguration *streamCfg;
  BOOL micRebinding;
  dispatch_queue_t q;
  AVAssetWriter *writer;
  AVAssetWriterInput *vin, *ain;
  AVAssetWriterInputPixelBufferAdaptor *adaptor;
  NSString *path, *micPath, *codec;
  BOOL hasAudio, hasMicActive;
  FILE *micFp;
  RecMicTimeline micTl;
  RecMicMonitor micMon;
  AVAudioConverter *micConverter;
  AVAudioFormat *micDstFmt;
  AudioStreamBasicDescription lastMicAsbd;
  BOOL hasMicAsbd;
  double lastMicPostMs;
  int lastMicPostedStatus;
  BOOL postedPauseMicZero;
  BOOL started, stopping, failed;
  CMTime origin;
  double pausedTotal;
  double pauseBegan;
  double lastResumeHost;
  BOOL wasPaused;
  CMTime lastPts;
  CVPixelBufferRef lastFrame;
  CVPixelBufferPoolRef fxPool;
  dispatch_source_t clickPump;
  double lastFrameHost;
  float dpiScale;
  int frames;
  double startedAt;
  dispatch_source_t ticker;
}

- (void)stopClickPump {
  if (clickPump) {
    dispatch_source_cancel(clickPump);
    clickPump = nil;
  }
}

- (void)freeFxPool {
  if (fxPool) {
    CVPixelBufferPoolRelease(fxPool);
    fxPool = NULL;
  }
}

- (CVPixelBufferRef)refractFrame:(CVPixelBufferRef)src clicks:(const RecClickEvent *)clicks count:(int)n {
  if (!src || n <= 0) return NULL;
  if (CVPixelBufferGetPixelFormatType(src) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) return NULL;
  if (!fxPool) {
    NSDictionary *attrs = @{
      (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
      (id)kCVPixelBufferWidthKey : @(w),
      (id)kCVPixelBufferHeightKey : @(h),
      (id)kCVPixelBufferIOSurfacePropertiesKey : @{}
    };
    CVPixelBufferPoolCreate(kCFAllocatorDefault, NULL, (__bridge CFDictionaryRef)attrs, &fxPool);
  }
  if (!fxPool) return NULL;
  CVPixelBufferRef dst = NULL;
  if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, fxPool, &dst) != kCVReturnSuccess || !dst) return NULL;
  CVPixelBufferLockBaseAddress(src, kCVPixelBufferLock_ReadOnly);
  CVPixelBufferLockBaseAddress(dst, 0);
  int sw = (int)CVPixelBufferGetWidth(src);
  int sh = (int)CVPixelBufferGetHeight(src);
  int dw = (int)CVPixelBufferGetWidth(dst);
  int dh = (int)CVPixelBufferGetHeight(dst);
  if (sw == dw && sh == dh && CVPixelBufferGetPlaneCount(src) >= 2 && CVPixelBufferGetPlaneCount(dst) >= 2) {
    const uint8_t *sy = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(src, 0);
    const uint8_t *suv = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(src, 1);
    uint8_t *dy = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(dst, 0);
    uint8_t *duv = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(dst, 1);
    size_t sy_p = CVPixelBufferGetBytesPerRowOfPlane(src, 0);
    size_t suv_p = CVPixelBufferGetBytesPerRowOfPlane(src, 1);
    size_t dy_p = CVPixelBufferGetBytesPerRowOfPlane(dst, 0);
    size_t duv_p = CVPixelBufferGetBytesPerRowOfPlane(dst, 1);
    size_t y_copy = MIN(sy_p, dy_p);
    size_t uv_copy = MIN(suv_p, duv_p);
    for (int y = 0; y < sh; y++) memcpy(dy + (size_t)y * dy_p, sy + (size_t)y * sy_p, y_copy);
    for (int y = 0; y < sh / 2; y++) memcpy(duv + (size_t)y * duv_p, suv + (size_t)y * suv_p, uv_copy);
    rec_click_apply_nv12_cpu(sy, sy_p, suv, suv_p, dy, dy_p, duv, duv_p, sw, sh, clicks, n, dpiScale);
  }
  CVPixelBufferUnlockBaseAddress(dst, 0);
  CVPixelBufferUnlockBaseAddress(src, kCVPixelBufferLock_ReadOnly);
  return dst;
}

- (void)ensureClickPump {
  if (stopping || clickPump) return;
  clickPump = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
  uint64_t stepNs = (uint64_t)(NSEC_PER_SEC / MAX(fps, 10));
  dispatch_source_set_timer(clickPump, dispatch_time(DISPATCH_TIME_NOW, (int64_t)stepNs), stepNs, NSEC_PER_MSEC * 2);
  __weak PSRecorder *weak = self;
  dispatch_source_set_event_handler(clickPump, ^{
    PSRecorder *s = weak;
    if (!s || s->stopping) return;
    double now = hostSeconds();
    RecClickEvent clicks[REC_CLICK_MAX];
    int n = macSampleClicks(now, clicks);
    if (n == 0 || [s pausedNow]) {
      [s stopClickPump];
      return;
    }
    if (!s->started || !s->lastFrame || !s->vin.readyForMoreMediaData) return;
    if (now - s->lastFrameHost < 0.85 / (double)MAX(s->fps, 10)) return;
    CMTime t = [s recTime:CMTimeMakeWithSeconds(now, 1000000)];
    if (s->frames > 0 && CMTimeCompare(t, s->lastPts) <= 0) return;
    CVPixelBufferRef fx = [s refractFrame:s->lastFrame clicks:clicks count:n];
    CVPixelBufferRef outPb = fx ? fx : s->lastFrame;
    if ([s->adaptor appendPixelBuffer:outPb withPresentationTime:t]) {
      s->lastPts = t;
      s->lastFrameHost = now;
      s->frames++;
    }
    if (fx) CVPixelBufferRelease(fx);
  });
  dispatch_resume(clickPump);
}

- (int64_t)elapsedMs {
  double now = hostSeconds();
  double paused = pausedTotal + (wasPaused ? now - pauseBegan : 0);
  double t = started ? now - CMTimeGetSeconds(origin) - paused : 0;
  return (int64_t)(MAX(0, t) * 1000);
}

- (BOOL)makeWriter {
  NSError *err = nil;
  writer = [AVAssetWriter assetWriterWithURL:[NSURL fileURLWithPath:path] fileType:AVFileTypeMPEG4 error:&err];
  if (!writer)
    return NO;
  writer.shouldOptimizeForNetworkUse = YES;
  for (int tryCodec = 0; tryCodec < 2 && !vin; tryCodec++) {
    NSDictionary *s = @{
      AVVideoCodecKey : tryCodec == 0 ? AVVideoCodecTypeHEVC : AVVideoCodecTypeH264,
      AVVideoWidthKey : @(w),
      AVVideoHeightKey : @(h),
      AVVideoColorPropertiesKey : @{
        AVVideoColorPrimariesKey : AVVideoColorPrimaries_ITU_R_709_2,
        AVVideoTransferFunctionKey : AVVideoTransferFunction_ITU_R_709_2,
        AVVideoYCbCrMatrixKey : AVVideoYCbCrMatrix_ITU_R_709_2
      },
      AVVideoCompressionPropertiesKey : @{
        AVVideoAverageBitRateKey : @(targetBps(tryCodec, 0, w, h, fps)),
        AVVideoExpectedSourceFrameRateKey : @(fps),
        AVVideoMaxKeyFrameIntervalKey : @(fps * 2),
        AVVideoAllowFrameReorderingKey : @NO,
        AVVideoProfileLevelKey : tryCodec == 0 ? (id)kVTProfileLevel_HEVC_Main_AutoLevel
                                               : AVVideoProfileLevelH264HighAutoLevel,
      }
    };
    if (![writer canApplyOutputSettings:s forMediaType:AVMediaTypeVideo])
      continue;
    vin = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:s];
    codec = tryCodec == 0 ? @"HEVC (HW)" : @"H.264 (HW)";
  }
  if (!vin || ![writer canAddInput:vin])
    return NO;
  vin.expectsMediaDataInRealTime = YES;
  [writer addInput:vin];
  adaptor = [AVAssetWriterInputPixelBufferAdaptor
      assetWriterInputPixelBufferAdaptorWithAssetWriterInput:vin
                                 sourcePixelBufferAttributes:nil];
  if (wantAudio) {
    NSDictionary *as = @{
      AVFormatIDKey : @(kAudioFormatMPEG4AAC),
      AVSampleRateKey : @48000,
      AVNumberOfChannelsKey : @2,
      AVEncoderBitRateKey : @128000
    };
    ain = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio outputSettings:as];
    ain.expectsMediaDataInRealTime = YES;
    if ([writer canAddInput:ain]) {
      [writer addInput:ain];
      hasAudio = YES;
    } else
      ain = nil;
  }
  return [writer startWriting];
}

- (void)closeMicSidecar:(BOOL)removeFile {
  if (micFp) {
    if (fclose(micFp) != 0) micTl.failed = 1;
    micFp = NULL;
  }
  micConverter = nil;
  if (removeFile && micPath) {
    [NSFileManager.defaultManager removeItemAtPath:micPath error:nil];
    micPath = nil;
  }
}

- (void)maybePostMicStatus:(BOOL)force {
  if (!hasMicActive) return;
  if (micTl.failed) {
    if (lastMicPostedStatus != REC_MIC_STATUS_LOST) {
      lastMicPostMs = ps_now_ms();
      lastMicPostedStatus = REC_MIC_STATUS_LOST;
      recPostMicLevel(0.0, REC_MIC_STATUS_LOST);
    }
    return;
  }
  int paused = atomic_load(&recPaused) != 0;
  if (paused) {
    if (!postedPauseMicZero || micMon.status != lastMicPostedStatus) {
      postedPauseMicZero = YES;
      lastMicPostMs = ps_now_ms();
      lastMicPostedStatus = micMon.status;
      recPostMicLevel(0.0, micMon.status);
    }
    return;
  }
  postedPauseMicZero = NO;
  double now = ps_now_ms();
  if (force || micMon.status != lastMicPostedStatus || now - lastMicPostMs >= 83.0) {
    lastMicPostMs = now;
    lastMicPostedStatus = micMon.status;
    recPostMicLevel(micMon.level, micMon.status);
  }
}

- (void)tryRebindMicIfLost {
  dispatch_async(q, ^{
    if (self->stopping || !self->hasMicActive || self->micTl.failed || !self->stream || !self->streamCfg ||
        self->micRebinding)
      return;
    if (self->micMon.status != REC_MIC_STATUS_LOST)
      return;
    if (@available(macOS 15.0, *)) {
      if (self->lockedMicId.length > 0) {
        BOOL present = NO;
        for (AVCaptureDevice *d in macMicDevicesList()) {
          if ([d.uniqueID isEqualToString:self->lockedMicId]) {
            present = YES;
            break;
          }
        }
        if (!present) return;
        self->streamCfg.microphoneCaptureDeviceID = self->lockedMicId;
      }
      self->micRebinding = YES;
      self->streamCfg.captureMicrophone = YES;
      [self->stream updateConfiguration:self->streamCfg
                      completionHandler:^(NSError *err) {
                        dispatch_async(self->q, ^{
                          self->micRebinding = NO;
                          if (err) {
                            NSLog(@"PinShot mic rebind failed: %@", err);
                          }
                        });
                      }];
    }
  });
}

- (void)tick {
  if (stopping)
    return;
  int paused = atomic_load(&recPaused) != 0;
  int64_t ms = [self elapsedMs];
  if (hasMicActive && started && !micTl.failed) {
    rec_mic_monitor_tick(&micMon, ms, paused);
    [self maybePostMicStatus:NO];
    if (!paused && micMon.status == REC_MIC_STATUS_LOST) {
      [self tryRebindMicIfLost];
    }
  }
  int mask = (hasAudio ? 1 : 0) | (hasMicActive ? 2 : 0);
  recPost(paused ? @"paused" : @"recording", ms, frames, 0, 0, 0, mask, codec, nil, nil);
}

- (void)begin:(SCContentFilter *)filter {
  SCStreamConfiguration *c = [SCStreamConfiguration new];
  CGFloat k = recScreen.backingScaleFactor;
  c.sourceRect = CGRectMake((R.x - R.mx) / k, (R.y - R.my) / k, w / k, h / k);
  c.width = w;
  c.height = h;
  c.scalesToFit = NO;
  c.minimumFrameInterval = CMTimeMake(1, fps);
  c.queueDepth = 6;
  c.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  c.colorSpaceName = kCGColorSpaceITUR_709;
  c.colorMatrix = kCGDisplayStreamYCbCrMatrix_ITU_R_709_2;
  c.showsCursor = cursor;
  c.capturesAudio = wantAudio;
  c.sampleRate = 48000;
  c.channelCount = 2;
  c.excludesCurrentProcessAudio = YES;
  BOOL enableMic = NO;
  NSString *resolvedMicId = nil;
  if (wantMic && ps_mic_perm() == 1) {
    NSArray<AVCaptureDevice *> *devs = macMicDevicesList();
    if (devs.count > 0) {
      enableMic = YES;
      if (micId.length > 0) {
        for (AVCaptureDevice *d in devs) {
          if ([d.uniqueID isEqualToString:micId]) {
            resolvedMicId = micId;
            break;
          }
        }
        /* Selected mic unplugged while other mics exist: fall back to system default. */
      }
      if (!resolvedMicId.length) {
        NSString *defUid = macDefaultMicUID();
        if (defUid.length > 0) {
          for (AVCaptureDevice *d in devs) {
            if ([d.uniqueID isEqualToString:defUid]) {
              resolvedMicId = defUid;
              break;
            }
          }
        }
        if (!resolvedMicId.length && devs.count > 0) {
          resolvedMicId = devs.firstObject.uniqueID;
        }
      }
    }
  }
  rec_mic_monitor_init(&micMon);
  if (enableMic) {
    if (@available(macOS 15.0, *)) {
      micPath = tempMicPathFor(path);
      micFp = fopen(micPath.fileSystemRepresentation, "wb");
      if (micFp) {
        rec_mic_timeline_init(&micTl, micFp);
        micDstFmt = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatInt16
                                                     sampleRate:REC_AUDIO_RATE
                                                       channels:1
                                                    interleaved:YES];
        c.captureMicrophone = YES;
        lockedMicId = resolvedMicId.length > 0 ? [resolvedMicId copy] : nil;
        if (lockedMicId.length > 0) {
          c.microphoneCaptureDeviceID = lockedMicId;
        }
        hasMicActive = YES;
      } else {
        micPath = nil;
        enableMic = NO;
        hasMicActive = NO;
        rec_mic_monitor_mark_lost(&micMon, 0);
        lastMicPostedStatus = REC_MIC_STATUS_LOST;
        recPostMicLevel(0.0, REC_MIC_STATUS_LOST);
      }
    } else {
      enableMic = NO;
    }
  } else if (wantMic) {
    rec_mic_monitor_mark_lost(&micMon, 0);
    lastMicPostedStatus = REC_MIC_STATUS_LOST;
    recPostMicLevel(0.0, REC_MIC_STATUS_LOST);
  }
  streamCfg = c;
  stream = [[SCStream alloc] initWithFilter:filter configuration:c delegate:self];
  NSError *err = nil;
  if (![stream addStreamOutput:self type:SCStreamOutputTypeScreen sampleHandlerQueue:q error:&err] ||
      (wantAudio && ![stream addStreamOutput:self type:SCStreamOutputTypeAudio sampleHandlerQueue:q error:&err])) {
    [self fail:@"录屏失败"];
    return;
  }
  if (hasMicActive) {
    if (@available(macOS 15.0, *)) {
      NSError *micErr = nil;
      if (![stream addStreamOutput:self type:SCStreamOutputTypeMicrophone sampleHandlerQueue:q error:&micErr]) {
        NSLog(@"PinShot mic output failed (continuing video): %@", micErr);
        hasMicActive = NO;
        [self closeMicSidecar:YES];
        rec_mic_monitor_mark_lost(&micMon, 0);
        lastMicPostedStatus = REC_MIC_STATUS_LOST;
        recPostMicLevel(0.0, REC_MIC_STATUS_LOST);
      }
    }
  }
  [stream startCaptureWithCompletionHandler:^(NSError *e) {
    if (e) {
      NSLog(@"PinShot rec: %@", e);
      [self fail:@"录屏失败"];
    }
  }];
}

- (void)fail:(NSString *)why {
  dispatch_async(q, ^{
    if (self->failed || self->stopping)
      return;
    self->failed = YES;
    self->stopping = YES;
    [self->stream stopCaptureWithCompletionHandler:nil];
    self->stream = nil;
    [self->writer cancelWriting];
    self->writer = nil;
    self->vin = nil;
    self->ain = nil;
    self->adaptor = nil;
    [self closeMicSidecar:YES];
    [NSFileManager.defaultManager removeItemAtPath:self->path error:nil];
    [self stopClickPump];
    [self freeFxPool];
    if (self->lastFrame)
      CVPixelBufferRelease(self->lastFrame);
    self->lastFrame = NULL;
    atomic_store(&recRunning, 0);
    dispatch_async(dispatch_get_main_queue(), ^{
      [self stopTicker];
      if (recorder == self)
        recorder = nil;
    });
    recPost(@"error", [self elapsedMs], self->frames, 0, 0, 0, 0, self->codec, nil, why);
  });
}

- (void)stream:(SCStream *)s didStopWithError:(NSError *)error {
  NSLog(@"PinShot rec stopped: %@", error);
  dispatch_async(q, ^{
    if (self->stopping) return;
    if (self->frames > 0) {
      dispatch_async(dispatch_get_main_queue(), ^{
        frameHide();
        drawRecording = NO;
        drawCursor = NO;
        drawSync();
      });
      [self finish:NO];
    } else {
      [self fail:@"录屏失败"];
    }
  });
}

- (void)stopTicker {
  if (ticker)
    dispatch_source_cancel(ticker);
  ticker = nil;
}

- (BOOL)pausedNow {
  BOOL p = atomic_load(&recPaused) != 0;
  if (p && !wasPaused) {
    wasPaused = YES;
    pauseBegan = hostSeconds();
  } else if (!p && wasPaused) {
    wasPaused = NO;
    double now = hostSeconds();
    pausedTotal += now - pauseBegan;
    lastResumeHost = now;
  }
  return p;
}

- (CMTime)recTime:(CMTime)pts {
  return CMTimeSubtract(CMTimeSubtract(pts, origin), CMTimeMakeWithSeconds(pausedTotal, 1000000));
}

- (void)stream:(SCStream *)s didOutputSampleBuffer:(CMSampleBufferRef)sb ofType:(SCStreamOutputType)type {
  if (stopping || !CMSampleBufferIsValid(sb))
    return;
  if (type == SCStreamOutputTypeScreen) {
    CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, NO);
    if (!att || CFArrayGetCount(att) == 0)
      return;
    NSDictionary *info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(att, 0);
    if ([info[SCStreamFrameInfoStatus] integerValue] != SCFrameStatusComplete)
      return;
    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
    if (!pb)
      return;
    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
    if (!started) {
      started = YES;
      origin = pts;
      [writer startSessionAtSourceTime:kCMTimeZero];
    }
    if ([self pausedNow])
      return;
    CMTime t = [self recTime:pts];
    if (frames > 0 && CMTimeCompare(t, lastPts) <= 0)
      return;
    if (lastFrame)
      CVPixelBufferRelease(lastFrame);
    lastFrame = CVPixelBufferRetain(pb);
    double nowHost = hostSeconds();
    RecClickEvent clicks[REC_CLICK_MAX];
    int nClicks = macSampleClicks(nowHost, clicks);
    CVPixelBufferRef fxPb = nClicks > 0 ? [self refractFrame:pb clicks:clicks count:nClicks] : NULL;
    CVPixelBufferRef encPb = fxPb ? fxPb : pb;
    if (vin.readyForMoreMediaData && [adaptor appendPixelBuffer:encPb withPresentationTime:t]) {
      lastPts = t;
      lastFrameHost = nowHost;
      frames++;
    } else if (writer.status == AVAssetWriterStatusFailed) {
      NSLog(@"PinShot rec writer: %@", writer.error);
      if (fxPb) CVPixelBufferRelease(fxPb);
      [self fail:@"无法初始化视频编码器"];
      return;
    }
    if (fxPb) CVPixelBufferRelease(fxPb);
  } else if (type == SCStreamOutputTypeAudio && ain) {
    if (!started || [self pausedNow])
      return;
    if (lastResumeHost > 0 && CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sb)) < lastResumeHost)
      return;
    CMItemCount n = 0;
    CMSampleBufferGetSampleTimingInfoArray(sb, 0, NULL, &n);
    if (n <= 0)
      return;
    CMSampleTimingInfo *ti = calloc(n, sizeof *ti);
    CMSampleBufferGetSampleTimingInfoArray(sb, n, ti, &n);
    for (CMItemCount i = 0; i < n; i++) {
      ti[i].presentationTimeStamp = [self recTime:ti[i].presentationTimeStamp];
      ti[i].decodeTimeStamp = kCMTimeInvalid;
    }
    CMSampleBufferRef out = NULL;
    CMSampleBufferCreateCopyWithNewTiming(kCFAllocatorDefault, sb, n, ti, &out);
    free(ti);
    if (out) {
      if (CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(out)) >= 0 && ain.readyForMoreMediaData)
        [ain appendSampleBuffer:out];
      CFRelease(out);
    }
  } else {
    if (@available(macOS 15.0, *)) {
      if (type == SCStreamOutputTypeMicrophone && hasMicActive && micFp && started && ![self pausedNow]) {
        [self handleMicSampleBuffer:sb];
      }
    }
  }
}

- (void)handleMicSampleBuffer:(CMSampleBufferRef)sb {
  if (micTl.failed) return;
  CMFormatDescriptionRef fmtDesc = CMSampleBufferGetFormatDescription(sb);
  if (!fmtDesc) return;
  const AudioStreamBasicDescription *asbd = CMAudioFormatDescriptionGetStreamBasicDescription(fmtDesc);
  if (!asbd || asbd->mSampleRate <= 0 || asbd->mChannelsPerFrame == 0) return;
  CMItemCount numFrames = CMSampleBufferGetNumSamples(sb);
  if (numFrames <= 0) return;

  CMTime origPts = CMSampleBufferGetPresentationTimeStamp(sb);
  double pktHost = CMTimeGetSeconds(origPts);
  int64_t skipFrames = 0;
  int64_t keepFrames = (int64_t)numFrames;
  CMTime effPts = origPts;
  if (lastResumeHost > 0.0) {
    int64_t adjHns = 0;
    if (!rec_trim_pause_packet_hns((int64_t)numFrames, (int64_t)llround(asbd->mSampleRate),
                                   (int64_t)llround(pktHost * 10000000.0),
                                   (int64_t)llround(lastResumeHost * 10000000.0),
                                   &skipFrames, &keepFrames, &adjHns)) {
      return;
    }
    if (skipFrames > 0) {
      effPts = CMTimeMakeWithSeconds(lastResumeHost, 1000000);
    }
  }

  if (!micConverter || !hasMicAsbd ||
      memcmp(&lastMicAsbd, asbd, sizeof(AudioStreamBasicDescription)) != 0) {
    AVAudioFormat *srcFmt = [[AVAudioFormat alloc] initWithStreamDescription:asbd];
    if (!srcFmt || !micDstFmt) return;
    micConverter = [[AVAudioConverter alloc] initFromFormat:srcFmt toFormat:micDstFmt];
    if (!micConverter) return;
    lastMicAsbd = *asbd;
    hasMicAsbd = YES;
  }

  size_t ablSize = 0;
  CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
      sb, &ablSize, NULL, 0, NULL, NULL, kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, NULL);
  if (ablSize == 0) return;
  AudioBufferList *abl = (AudioBufferList *)malloc(ablSize);
  if (!abl) return;
  CMBlockBufferRef blockBuf = NULL;
  OSStatus st = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
      sb, NULL, abl, ablSize, NULL, NULL, kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &blockBuf);
  if (st != noErr) {
    free(abl);
    if (blockBuf) CFRelease(blockBuf);
    return;
  }

  AVAudioFormat *srcFmt = micConverter.inputFormat;
  AVAudioPCMBuffer *inBuf =
      [[AVAudioPCMBuffer alloc] initWithPCMFormat:srcFmt frameCapacity:(AVAudioFrameCount)keepFrames];
  inBuf.frameLength = (AVAudioFrameCount)keepFrames;
  const AudioBufferList *dstAbl = inBuf.audioBufferList;
  size_t bpf = asbd->mBytesPerFrame > 0 ? (size_t)asbd->mBytesPerFrame : 0;
  size_t skipBytes = (size_t)skipFrames * bpf;
  UInt32 copyBufs = MIN(abl->mNumberBuffers, dstAbl->mNumberBuffers);
  for (UInt32 i = 0; i < copyBufs; i++) {
    if (!abl->mBuffers[i].mData || !dstAbl->mBuffers[i].mData) continue;
    size_t srcBytes = abl->mBuffers[i].mDataByteSize;
    if (skipBytes >= srcBytes) continue;
    size_t avail = srcBytes - skipBytes;
    size_t n = MIN(avail, (size_t)dstAbl->mBuffers[i].mDataByteSize);
    if (n > 0) {
      memcpy(dstAbl->mBuffers[i].mData, (const uint8_t *)abl->mBuffers[i].mData + skipBytes, n);
    }
  }
  free(abl);
  if (blockBuf) CFRelease(blockBuf);

  double ratio = (double)REC_AUDIO_RATE / asbd->mSampleRate;
  AVAudioFrameCount outCap = (AVAudioFrameCount)ceil((double)keepFrames * ratio) + 64;
  AVAudioPCMBuffer *outBuf = [[AVAudioPCMBuffer alloc] initWithPCMFormat:micDstFmt frameCapacity:outCap];
  __block BOOL provided = NO;
  NSError *convErr = nil;
  AVAudioConverterOutputStatus convStatus =
      [micConverter convertToBuffer:outBuf
                              error:&convErr
                 withInputFromBlock:^AVAudioBuffer *(AVAudioPacketCount inNumberOfPackets,
                                                     AVAudioConverterInputStatus *outStatus) {
                   (void)inNumberOfPackets;
                   if (provided) {
                     *outStatus = AVAudioConverterInputStatus_NoDataNow;
                     return nil;
                   }
                   provided = YES;
                   *outStatus = AVAudioConverterInputStatus_HaveData;
                   return inBuf;
                 }];
  if (convStatus == AVAudioConverterOutputStatus_Error || outBuf.frameLength == 0) {
    return;
  }

  const int16_t *pcm = outBuf.int16ChannelData ? outBuf.int16ChannelData[0] : NULL;
  if (!pcm || micTl.failed) return;
  CMTime t = [self recTime:effPts];
  int64_t ptsUs = (int64_t)llround(CMTimeGetSeconds(t) * 1000000.0);
  if (rec_mic_timeline_write(&micTl, ptsUs, pcm, (size_t)outBuf.frameLength) < 0) {
    micTl.failed = 1;
    rec_mic_monitor_mark_lost(&micMon, [self elapsedMs]);
    lastMicPostedStatus = REC_MIC_STATUS_LOST;
    recPostMicLevel(0.0, REC_MIC_STATUS_LOST);
    return;
  }
  rec_mic_monitor_on_packet(&micMon, [self elapsedMs], pcm, (size_t)outBuf.frameLength, 0);
  [self maybePostMicStatus:NO];
}

- (void)finish:(BOOL)cancel {
  [self stopTicker];
  dispatch_async(q, ^{
    if (self->stopping)
      return;
    self->stopping = YES;
    int64_t ms = [self elapsedMs];
    int mask = (self->hasAudio ? 1 : 0) | (self->hasMicActive ? 2 : 0);
    if (!cancel)
      recPost(@"saving", ms, self->frames, 0, 0, 0, mask, self->codec, nil, nil);
    if (!self->stream) {
      [self written:cancel ms:ms];
      return;
    }
    [self->stream stopCaptureWithCompletionHandler:^(NSError *e) {
      dispatch_async(self->q, ^{ [self written:cancel ms:ms]; });
    }];
  });
}

- (void)written:(BOOL)cancel ms:(int64_t)ms {
  [self stopClickPump];
  [self freeFxPool];
  if (cancel || self->frames == 0) {
    self->stream = nil;
    [writer cancelWriting];
    self->writer = nil;
    self->vin = nil;
    self->ain = nil;
    self->adaptor = nil;
    [self closeMicSidecar:YES];
    [NSFileManager.defaultManager removeItemAtPath:path error:nil];
    if (lastFrame)
      CVPixelBufferRelease(lastFrame);
    lastFrame = NULL;
    atomic_store(&recRunning, 0);
    if (cancel)
      recPost(@"cancelled", ms, frames, 0, 0, 0, 0, codec, nil, nil);
    else
      recPost(@"error", ms, frames, 0, 0, 0, 0, codec, nil, @"保存录屏文件失败");
    dispatch_async(dispatch_get_main_queue(), ^{
      if (recorder == self)
        recorder = nil;
    });
    return;
  }
  BOOL hasMic = NO;
  if (hasMicActive && micFp) {
    if (!micTl.failed && !rec_mic_timeline_pad_to_ms(&micTl, ms)) micTl.failed = 1;
    [self closeMicSidecar:NO];
    hasMic = (micTl.written_frames > 0 && !micTl.failed);
    if (!hasMic && micPath) {
      [NSFileManager.defaultManager removeItemAtPath:micPath error:nil];
      micPath = nil;
    }
  } else {
    [self closeMicSidecar:YES];
  }
  int audioMask = (self->hasAudio ? 1 : 0) | (hasMic ? 2 : 0);
  int micHadSound = hasMic ? self->micMon.had_sound : (self->wantMic ? 0 : 1);
  int64_t micLostMs =
      hasMic ? self->micMon.lost_at_ms : (self->wantMic ? (self->micMon.lost_at_ms >= 0 ? self->micMon.lost_at_ms : 0) : -1);
  NSString *savedMicPath = hasMic ? self->micPath : nil;

  CMTime end = CMTimeMakeWithSeconds(ms / 1000.0, 600);
  if (lastFrame && CMTimeCompare(end, lastPts) > 0 && vin.readyForMoreMediaData)
    [adaptor appendPixelBuffer:lastFrame withPresentationTime:end];
  [vin markAsFinished];
  [ain markAsFinished];
  [writer endSessionAtSourceTime:CMTimeCompare(end, lastPts) > 0 ? end : lastPts];
  NSData *preview = previewBmp(lastFrame);
  if (lastFrame)
    CVPixelBufferRelease(lastFrame);
  lastFrame = NULL;
  self->stream = nil;
  [writer finishWritingWithCompletionHandler:^{
    BOOL ok = self->writer.status == AVAssetWriterStatusCompleted;
    uint64_t bytes = ok ? fileSize(self->path) : 0;
    self->writer = nil;
    self->vin = nil;
    self->ain = nil;
    self->adaptor = nil;
    dispatch_async(dispatch_get_main_queue(), ^{
      atomic_store(&recRunning, 0);
      if (recorder == self)
        recorder = nil;
      if (!ok || bytes == 0) {
        [NSFileManager.defaultManager removeItemAtPath:self->path error:nil];
        if (savedMicPath) [NSFileManager.defaultManager removeItemAtPath:savedMicPath error:nil];
        recPost(@"error", ms, self->frames, 0, 0, 0, 0, self->codec, nil, @"保存录屏文件失败");
        return;
      }
      if (self->session != R.session) {
        [NSFileManager.defaultManager removeItemAtPath:self->path error:nil];
        if (savedMicPath) [NSFileManager.defaultManager removeItemAtPath:savedMicPath error:nil];
        return;
      }
      if (masterPath && ![masterPath isEqual:self->path])
        [NSFileManager.defaultManager removeItemAtPath:masterPath error:nil];
      if (masterMicPath && ![masterMicPath isEqual:savedMicPath])
        [NSFileManager.defaultManager removeItemAtPath:masterMicPath error:nil];
      masterPath = self->path;
      masterMicPath = savedMicPath;
      masterBytes = bytes;
      masterMs = ms;
      masterW = self->w;
      masterH = self->h;
      masterFps = self->fps;
      masterAudio = audioMask;
      masterMicHadSound = micHadSound;
      masterMicLostMs = micLostMs;
      masterCodec = self->codec;
      masterPreview = preview;
      recPostEx(@"recorded", ms, self->frames, bytes, bytes, 100, audioMask, self->codec, self->path, nil,
                micHadSound, micLostMs);
    });
  }];
}
@end

static void recNotifyMicDevicesChanged(void) {
  dispatch_async(dispatch_get_main_queue(), ^{
    if (recorder) {
      [recorder tryRebindMicIfLost];
    }
  });
}

static atomic_int expGen;
static atomic_int expRunning;
static dispatch_group_t expGroup;

int32_t ps_rec_prepare(int32_t x, int32_t y, int32_t w, int32_t h) {
  static BOOL swept;
  if (atomic_load(&recRunning) || atomic_load(&expRunning) || recorder)
    return 0;
  if (!excluded)
    excluded = [NSMutableSet set];
  if (!swept) {
    swept = YES;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
      NSString *dir = NSTemporaryDirectory();
      for (NSString *f in [NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil]) {
        if (![f hasPrefix:@"PinShot_rec_"] || (![f hasSuffix:@".mp4"] && ![f hasSuffix:@".pcm"]))
          continue;
        pid_t pid = (pid_t)[[f substringFromIndex:12] intValue];
        if (pid > 0 && (kill(pid, 0) == 0 || errno == EPERM))
          continue;
        [NSFileManager.defaultManager removeItemAtPath:[dir stringByAppendingPathComponent:f] error:nil];
      }
    });
    [NSNotificationCenter.defaultCenter addObserverForName:NSApplicationWillTerminateNotification
                                                    object:nil
                                                     queue:nil
                                                usingBlock:^(NSNotification *n) {
                                                  if (masterPath)
                                                    [NSFileManager.defaultManager removeItemAtPath:masterPath
                                                                                             error:nil];
                                                  if (masterMicPath)
                                                    [NSFileManager.defaultManager removeItemAtPath:masterMicPath
                                                                                             error:nil];
                                                }];
  }
  frameHide();
  [recUiWids removeAllObjects];
  if (w < 16 || h < 16)
    return 0;
  NSScreen *screen = ps_screen_at_pixel(NSMakePoint(x + w / 2, y + h / 2)) ?: ps_capture_screen() ?: ps_mouse_screen();
  NSRect sp = ps_screen_pixels(screen, screen.frame);
  int mx = (int)NSMinX(sp), my = (int)NSMinY(sp), mw = (int)NSWidth(sp), mh = (int)NSHeight(sp);
  if (x < mx)
    w -= mx - x, x = mx;
  if (y < my)
    h -= my - y, y = my;
  if (x + w > mx + mw)
    w = mx + mw - x;
  if (y + h > my + mh)
    h = my + mh - y;
  w &= ~1;
  h &= ~1;
  if (w < 16 || h < 16)
    return 0;
  recScreen = screen;
  R.prepared = YES;
  R.x = x, R.y = y, R.w = w, R.h = h;
  R.mx = mx, R.my = my, R.mw = mw, R.mh = mh;
  R.aspectW = 0, R.aspectH = 0;
  frameShow(rgb(0x2F9BFF), NO, YES);
  return 1;
}

uint8_t *ps_rec_rect(void) {
  if (!R.prepared)
    return ps_buf_empty();
  return ps_string([NSString stringWithFormat:@"%d,%d,%d,%d", R.x, R.y, R.w, R.h]);
}

void ps_rec_set_aspect(int32_t rw, int32_t rh) {
  if (rw > 0 && rh > 0) {
    R.aspectW = rw;
    R.aspectH = rh;
  } else {
    R.aspectW = 0;
    R.aspectH = 0;
  }
}

void ps_rec_set_rect(int32_t x, int32_t y, int32_t w, int32_t h) {
  if (!R.prepared || atomic_load(&recRunning) || recorder)
    return;
  int ml = R.mx, mt = R.my, mr = R.mx + R.mw, mb = R.my + R.mh;
  if (x < ml)
    w -= ml - x, x = ml;
  if (y < mt)
    h -= mt - y, y = mt;
  if (x + w > mr)
    w = mr - x;
  if (y + h > mb)
    h = mb - y;
  w &= ~1;
  h &= ~1;
  if (w < 16 || h < 16)
    return;
  R.x = x, R.y = y, R.w = w, R.h = h;
  framePlace();
  recDrawRegion();
}

int32_t ps_rec_start_mic(int32_t fps, int32_t cursor, int32_t audio_mask, const uint8_t *mic_id, int64_t mic_id_len) {
  if (!R.prepared || recorder || atomic_load(&recRunning))
    return 0;
  if (!CGPreflightScreenCaptureAccess())
    return 0;
  PSRecorder *r = [PSRecorder new];
  r->session = R.session;
  r->fps = fps < 10 ? 10 : fps > 120 ? 120 : fps;
  r->cursor = cursor != 0;
  r->wantAudio = (audio_mask & 1) != 0;
  r->wantMic = (audio_mask & 2) != 0;
  r->micId = (mic_id && mic_id_len > 0) ? ps_nsstr(mic_id, mic_id_len) : @"";
  r->w = R.w;
  r->h = R.h;
  r->dpiScale = recScreen ? (float)recScreen.backingScaleFactor : 1.0f;
  r->path = tempPath();
  r->q = dispatch_queue_create("pinshot.rec", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
                                                                                   QOS_CLASS_USER_INTERACTIVE, 0));
  if (![r makeWriter]) {
    [NSFileManager.defaultManager removeItemAtPath:r->path error:nil];
    return 0;
  }
  atomic_store(&recPaused, 0);
  atomic_store(&recRunning, 1);
  recorder = r;
  r->startedAt = hostSeconds();
  CGDirectDisplayID displayID = ps_display_id(recScreen);
  NSSet<NSNumber *> *keepOut = [excluded copy];
  [SCShareableContent
      getShareableContentExcludingDesktopWindows:NO
                             onScreenWindowsOnly:YES
                               completionHandler:^(SCShareableContent *content, NSError *error) {
                                 SCDisplay *display = nil;
                                 for (SCDisplay *d in content.displays)
                                   if (d.displayID == displayID)
                                     display = d;
                                 if (!display) {
                                   [r fail:@"录屏失败"];
                                   return;
                                 }
                                 NSMutableArray<SCWindow *> *out = [NSMutableArray array];
                                 for (SCWindow *win in content.windows)
                                   if ([keepOut containsObject:@(win.windowID)])
                                     [out addObject:win];
                                 SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:display
                                                                                excludingWindows:out];
                                 dispatch_async(r->q, ^{
                                   if (!r->stopping)
                                     [r begin:filter];
                                 });
                               }];
  r->ticker = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, r->q);
  dispatch_source_set_timer(r->ticker, dispatch_time(DISPATCH_TIME_NOW, 0), NSEC_PER_SEC / 10, NSEC_PER_MSEC * 10);
  __weak PSRecorder *weak = r;
  dispatch_source_set_event_handler(r->ticker, ^{ [weak tick]; });
  dispatch_resume(r->ticker);
  frameShow(rgb(0xEF4444), NO, NO);
  drawRecording = YES;
  drawCursor = r->cursor;
  drawSync();
  return 1;
}

static void macWakeClickPump(void) {
  PSRecorder *r = recorder;
  if (!r || !r->q) return;
  dispatch_async(r->q, ^{ [r ensureClickPump]; });
}

int32_t ps_rec_start(int32_t fps, int32_t cursor, int32_t audio) {
  return ps_rec_start_mic(fps, cursor, audio ? 1 : 0, NULL, 0);
}

void ps_rec_pause(int32_t on) {
  if (!recorder)
    return;
  atomic_store(&recPaused, on ? 1 : 0);
  drawRecording = !on;
  drawSync();
  frameShow(on ? rgb(0xF5A524) : rgb(0xEF4444), on != 0, NO);
  PSRecorder *r = recorder;
  dispatch_async(r->q, ^{
    [r pausedNow];
    [r tick];
  });
}

void ps_rec_stop(int32_t cancel) {
  frameHide();
  drawRecording = NO;
  drawCursor = NO;
  drawSync();
  if (recorder)
    [recorder finish:cancel != 0];
}

static BOOL expLive(int gen) { return atomic_load(&expGen) == gen; }

static int effAudioMode(int mask, int reqMode) {
  if (reqMode == REC_AUDIO_MODE_MUTE || mask == 0) return REC_AUDIO_MODE_MUTE;
  if (mask == 1) return REC_AUDIO_MODE_SYS_ONLY;
  if (mask == 2) return REC_AUDIO_MODE_MIC_ONLY;
  if (reqMode >= 0 && reqMode <= 4) return reqMode;
  return REC_AUDIO_MODE_MERGE;
}

static CMSampleBufferRef createStereoPcmSampleBuffer(const int16_t *pcm, int frameCount, CMTime pts) {
  if (!pcm || frameCount <= 0) return NULL;
  AudioStreamBasicDescription asbd = {0};
  asbd.mSampleRate = REC_AUDIO_RATE;
  asbd.mFormatID = kAudioFormatLinearPCM;
  asbd.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
  asbd.mBitsPerChannel = 16;
  asbd.mChannelsPerFrame = 2;
  asbd.mBytesPerFrame = 4;
  asbd.mFramesPerPacket = 1;
  asbd.mBytesPerPacket = 4;
  CMAudioFormatDescriptionRef fmt = NULL;
  if (CMAudioFormatDescriptionCreate(kCFAllocatorDefault, &asbd, 0, NULL, 0, NULL, NULL, &fmt) != noErr || !fmt) {
    return NULL;
  }
  size_t byteLen = (size_t)frameCount * 4;
  CMBlockBufferRef block = NULL;
  OSStatus st = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, NULL, byteLen, kCFAllocatorDefault, NULL, 0,
                                                   byteLen, kCMBlockBufferAssureMemoryNowFlag, &block);
  if (st != noErr || !block) {
    CFRelease(fmt);
    return NULL;
  }
  st = CMBlockBufferReplaceDataBytes(pcm, block, 0, byteLen);
  if (st != noErr) {
    CFRelease(block);
    CFRelease(fmt);
    return NULL;
  }
  CMSampleBufferRef sb = NULL;
  st = CMAudioSampleBufferCreateReadyWithPacketDescriptions(kCFAllocatorDefault, block, fmt, frameCount, pts, NULL, &sb);
  CFRelease(block);
  CFRelease(fmt);
  return st == noErr ? sb : NULL;
}

static void exportMp4(int gen, NSString *src, NSString *micPath, NSString *mcodec, NSString *dst, int fmt, int qual,
                      int sw, int sh, int ow, int oh, int fps, int64_t totalMs, uint64_t orig, int64_t startMs,
                      int64_t endMs, int effAudio) {
  NSString *cname = fmt == 0 ? @"HEVC (HW)" : @"H.264 (HW)";
  AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:src] options:nil];
  NSError *err = nil;
  AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:&err];
  AVAssetTrack *vt = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
  AVAssetTrack *at = [asset tracksWithMediaType:AVMediaTypeAudio].firstObject;
  if (!reader || !vt) {
    recPost(@"export-error", totalMs, 0, 0, orig, 0, 0, @"", dst, @"读取源视频失败");
    return;
  }
  BOOL trimmed = startMs > 0 || (endMs > 0 && endMs < totalMs);
  int64_t sMs = trimmed ? MAX(0, startMs) : 0;
  int64_t eMs = trimmed ? MIN(totalMs, endMs > sMs ? endMs : totalMs) : totalMs;
  CMTime startT = CMTimeMake(sMs, 1000);
  CMTime endT = CMTimeMake(eMs, 1000);
  CMTime sessionStart = trimmed ? startT : kCMTimeZero;
  if (trimmed)
    reader.timeRange = CMTimeRangeMake(startT, CMTimeSubtract(endT, startT));

  BOOL sameCodec = (fmt == 0) == [mcodec hasPrefix:@"HEVC"];
  BOOL videoPassthrough = !trimmed && qual == 0 && ow == sw && oh == sh && sameCodec;

  AVAssetReaderTrackOutput *vout = nil;
  if (videoPassthrough) {
    vout = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:vt outputSettings:nil];
  } else {
    vout = [AVAssetReaderTrackOutput
        assetReaderTrackOutputWithTrack:vt
                         outputSettings:@{
                           (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                           (id)kCVPixelBufferIOSurfacePropertiesKey : @{}
                         }];
  }
  vout.alwaysCopiesSampleData = NO;
  [reader addOutput:vout];

  AVAssetReaderTrackOutput *aoutSysPass = nil;
  AVAssetReaderTrackOutput *aoutSysPcm = nil;
  if (at && (effAudio == REC_AUDIO_MODE_SYS_ONLY || effAudio == REC_AUDIO_MODE_SEPARATE)) {
    aoutSysPass = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:at outputSettings:nil];
    if ([reader canAddOutput:aoutSysPass])
      [reader addOutput:aoutSysPass];
    else
      aoutSysPass = nil;
  } else if (at && effAudio == REC_AUDIO_MODE_MERGE) {
    NSDictionary *pcmSet = @{
      AVFormatIDKey : @(kAudioFormatLinearPCM),
      AVSampleRateKey : @(REC_AUDIO_RATE),
      AVNumberOfChannelsKey : @2,
      AVLinearPCMBitDepthKey : @16,
      AVLinearPCMIsFloatKey : @NO,
      AVLinearPCMIsBigEndianKey : @NO,
      AVLinearPCMIsNonInterleavedKey : @NO
    };
    aoutSysPcm = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:at outputSettings:pcmSet];
    if ([reader canAddOutput:aoutSysPcm])
      [reader addOutput:aoutSysPcm];
    else
      aoutSysPcm = nil;
  }

  NSString *tmpDst = [dst stringByAppendingFormat:@".tmp.%d.mp4", gen];
  [NSFileManager.defaultManager removeItemAtPath:tmpDst error:nil];
  [NSFileManager.defaultManager createDirectoryAtPath:dst.stringByDeletingLastPathComponent
                          withIntermediateDirectories:YES
                                           attributes:nil
                                                error:nil];
  AVAssetWriter *writer = [AVAssetWriter assetWriterWithURL:[NSURL fileURLWithPath:tmpDst]
                                                   fileType:AVFileTypeMPEG4
                                                      error:&err];
  if (!writer) {
    recPost(@"export-error", totalMs, 0, 0, orig, 0, 0, @"", dst, @"无法启动压缩编码");
    return;
  }
  writer.shouldOptimizeForNetworkUse = YES;

  AVAssetWriterInput *vin = nil;
  AVAssetWriterInputPixelBufferAdaptor *adaptor = nil;
  if (videoPassthrough) {
    CMFormatDescriptionRef vhint = (__bridge CMFormatDescriptionRef)vt.formatDescriptions.firstObject;
    vin = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:nil sourceFormatHint:vhint];
    if (!vin || ![writer canAddInput:vin]) {
      recPost(@"export-error", totalMs, 0, 0, orig, 0, 0, @"", dst, @"无法启动压缩编码");
      return;
    }
    [writer addInput:vin];
  } else {
    NSDictionary *vs = @{
      AVVideoCodecKey : fmt == 0 ? AVVideoCodecTypeHEVC : AVVideoCodecTypeH264,
      AVVideoWidthKey : @(ow),
      AVVideoHeightKey : @(oh),
      AVVideoColorPropertiesKey : @{
        AVVideoColorPrimariesKey : AVVideoColorPrimaries_ITU_R_709_2,
        AVVideoTransferFunctionKey : AVVideoTransferFunction_ITU_R_709_2,
        AVVideoYCbCrMatrixKey : AVVideoYCbCrMatrix_ITU_R_709_2
      },
      AVVideoCompressionPropertiesKey : @{
        AVVideoAverageBitRateKey : @(targetBps(fmt == 0 ? 0 : 1, qual, ow, oh, fps)),
        AVVideoExpectedSourceFrameRateKey : @(fps),
        AVVideoMaxKeyFrameIntervalKey : @(fps * 5),
        AVVideoProfileLevelKey : fmt == 0 ? (id)kVTProfileLevel_HEVC_Main_AutoLevel
                                          : AVVideoProfileLevelH264HighAutoLevel,
      }
    };
    if (![writer canApplyOutputSettings:vs forMediaType:AVMediaTypeVideo]) {
      recPost(@"export-error", totalMs, 0, 0, orig, 0, 0, @"", dst, @"无法启动压缩编码");
      return;
    }
    vin = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:vs];
    [writer addInput:vin];
    adaptor = [AVAssetWriterInputPixelBufferAdaptor
        assetWriterInputPixelBufferAdaptorWithAssetWriterInput:vin
                                   sourcePixelBufferAttributes:@{
                                     (id)kCVPixelBufferPixelFormatTypeKey :
                                         @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                                     (id)kCVPixelBufferWidthKey : @(ow),
                                     (id)kCVPixelBufferHeightKey : @(oh),
                                     (id)kCVPixelBufferIOSurfacePropertiesKey : @{}
                                   }];
  }

  NSDictionary *aacSet = @{
    AVFormatIDKey : @(kAudioFormatMPEG4AAC),
    AVSampleRateKey : @(REC_AUDIO_RATE),
    AVNumberOfChannelsKey : @2,
    AVEncoderBitRateKey : @128000
  };
  AVAssetWriterInput *ainPcm = nil;  /* Track 1 for MERGE, MIC_ONLY, or SEPARATE (mic) */
  AVAssetWriterInput *ainSys = nil;  /* Track 1 for SYS_ONLY, Track 2 for SEPARATE (sys) */
  if (effAudio == REC_AUDIO_MODE_MERGE || effAudio == REC_AUDIO_MODE_MIC_ONLY || effAudio == REC_AUDIO_MODE_SEPARATE) {
    ainPcm = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio outputSettings:aacSet];
    if ([writer canAddInput:ainPcm])
      [writer addInput:ainPcm];
    else
      ainPcm = nil;
  }
  if (aoutSysPass && (effAudio == REC_AUDIO_MODE_SYS_ONLY || effAudio == REC_AUDIO_MODE_SEPARATE)) {
    CMFormatDescriptionRef hint = (__bridge CMFormatDescriptionRef)at.formatDescriptions.firstObject;
    ainSys = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio outputSettings:nil sourceFormatHint:hint];
    if ([writer canAddInput:ainSys])
      [writer addInput:ainSys];
    else
      ainSys = nil;
  }

  FILE *micFp = NULL;
  RecMicPcmReader micReader;
  BOOL hasMicReader = NO;
  BOOL needMicTrack =
      (effAudio == REC_AUDIO_MODE_MERGE || effAudio == REC_AUDIO_MODE_MIC_ONLY || effAudio == REC_AUDIO_MODE_SEPARATE);
  if (needMicTrack && micPath.length > 0) {
    micFp = fopen(micPath.fileSystemRepresentation, "rb");
    if (micFp && rec_mic_reader_init(&micReader, micFp, sMs, eMs)) {
      hasMicReader = YES;
    } else if (micFp) {
      fclose(micFp);
      micFp = NULL;
    }
  }
  if ((effAudio == REC_AUDIO_MODE_MERGE && (!at || !aoutSysPcm || !ainPcm || !hasMicReader)) ||
      (effAudio == REC_AUDIO_MODE_MIC_ONLY && (!ainPcm || !hasMicReader)) ||
      (effAudio == REC_AUDIO_MODE_SEPARATE && (!at || !ainPcm || !hasMicReader || !ainSys)) ||
      (effAudio == REC_AUDIO_MODE_SYS_ONLY && (!at || !ainSys))) {
    if (micFp) fclose(micFp);
    [NSFileManager.defaultManager removeItemAtPath:tmpDst error:nil];
    recPost(@"export-error", totalMs, 0, 0, orig, 0, 0, @"", dst, @"音轨初始化失败");
    return;
  }

  if (![reader startReading] || ![writer startWriting]) {
    if (micFp) fclose(micFp);
    [reader cancelReading];
    [NSFileManager.defaultManager removeItemAtPath:tmpDst error:nil];
    recPost(@"export-error", totalMs, 0, 0, orig, 0, 0, @"", dst, @"初始化转码失败");
    return;
  }
  [writer startSessionAtSourceTime:sessionStart];
  BOOL resize = !videoPassthrough && (ow != sw || oh != sh);
  VTPixelTransferSessionRef xfer = NULL;
  if (resize)
    VTPixelTransferSessionCreate(kCFAllocatorDefault, &xfer);
  double startSec = sMs / 1000.0;
  double span = MAX(0.001, (eMs - sMs) / 1000.0);
  int outAudioFlag = (ainPcm != nil || ainSys != nil) ? 1 : 0;
  __block int lastPct = -1;
  __block _Atomic BOOL bad = NO;
  __block BOOL hasLastT = NO;
  __block CMTime lastOutT = kCMTimeZero;
  __block CVPixelBufferRef prePb = NULL;
  BOOL (^emitPb)(CVPixelBufferRef, CMTime) = ^BOOL(CVPixelBufferRef pb, CMTime t) {
    if (hasLastT && CMTimeCompare(t, lastOutT) <= 0)
      t = CMTimeAdd(lastOutT, CMTimeMake(1, 600));
    BOOL ok = YES;
    if (resize) {
      CVPixelBufferRef outPb = NULL;
      if (adaptor.pixelBufferPool)
        CVPixelBufferPoolCreatePixelBuffer(NULL, adaptor.pixelBufferPool, &outPb);
      if (outPb && xfer && VTPixelTransferSessionTransferImage(xfer, pb, outPb) == noErr)
        ok = [adaptor appendPixelBuffer:outPb withPresentationTime:t];
      else
        ok = NO;
      if (outPb)
        CVPixelBufferRelease(outPb);
    } else {
      ok = [adaptor appendPixelBuffer:pb withPresentationTime:t];
    }
    if (ok) {
      hasLastT = YES;
      lastOutT = t;
    }
    return ok;
  };
  dispatch_group_t g = dispatch_group_create();
  dispatch_queue_t vq = dispatch_queue_create("pinshot.export.v", DISPATCH_QUEUE_SERIAL);
  dispatch_queue_t aq1 = dispatch_queue_create("pinshot.export.a1", DISPATCH_QUEUE_SERIAL);
  dispatch_queue_t aq2 = dispatch_queue_create("pinshot.export.a2", DISPATCH_QUEUE_SERIAL);
  __block BOOL videoDone = NO, audio1Done = NO, audio2Done = NO;
  void (^finishVideo)(void) = ^{
    if (videoDone) return;
    videoDone = YES;
    if (prePb) {
      CVPixelBufferRelease(prePb);
      prePb = NULL;
    }
    [vin markAsFinished];
    dispatch_group_leave(g);
  };
  void (^finishAudio1)(void) = ^{
    if (audio1Done) return;
    audio1Done = YES;
    [ainPcm markAsFinished];
    dispatch_group_leave(g);
  };
  void (^finishAudio2)(void) = ^{
    if (audio2Done) return;
    audio2Done = YES;
    [ainSys markAsFinished];
    dispatch_group_leave(g);
  };
  dispatch_group_enter(g);
  [vin requestMediaDataWhenReadyOnQueue:vq
                             usingBlock:^{
                               if (videoDone) return;
                               while (vin.readyForMoreMediaData) {
                                 if (!expLive(gen) || atomic_load(&bad)) {
                                   finishVideo();
                                   return;
                                 }
                                 CMSampleBufferRef sb = [vout copyNextSampleBuffer];
                                 if (!sb) {
                                   if (!videoPassthrough && prePb) {
                                     if (!emitPb(prePb, startT))
                                       atomic_store(&bad, YES);
                                     CVPixelBufferRelease(prePb);
                                     prePb = NULL;
                                   }
                                   finishVideo();
                                   return;
                                 }
                                 CMTime t = CMSampleBufferGetPresentationTimeStamp(sb);
                                 if (videoPassthrough) {
                                   BOOL ok = [vin appendSampleBuffer:sb];
                                   CFRelease(sb);
                                   if (!ok) {
                                     atomic_store(&bad, YES);
                                     continue;
                                   }
                                 } else {
                                   CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
                                   if (trimmed && CMTimeCompare(t, startT) < 0) {
                                     if (pb) {
                                       CVPixelBufferRetain(pb);
                                       if (prePb) CVPixelBufferRelease(prePb);
                                       prePb = pb;
                                     }
                                     CFRelease(sb);
                                     continue;
                                   }
                                   if (trimmed && CMTimeCompare(t, endT) > 0) {
                                     CFRelease(sb);
                                     continue;
                                   }
                                   BOOL ok = YES;
                                   if (prePb) {
                                     if (CMTimeCompare(t, startT) > 0)
                                       ok = emitPb(prePb, startT);
                                     CVPixelBufferRelease(prePb);
                                     prePb = NULL;
                                   }
                                   if (ok && pb)
                                     ok = emitPb(pb, t);
                                   CFRelease(sb);
                                   if (!ok) {
                                     atomic_store(&bad, YES);
                                     continue;
                                   }
                                 }
                                 int pct = (int)MIN(99, MAX(0, (CMTimeGetSeconds(t) - startSec) / span * 100));
                                 if (pct != lastPct) {
                                   lastPct = pct;
                                   recPost(@"exporting", totalMs, 0, 0, orig, pct, outAudioFlag, cname, dst, nil);
                                 }
                               }
                             }];
  if (ainPcm) {
    int64_t totalOutFrames = MAX(0, ((eMs - sMs) * REC_AUDIO_RATE) / 1000);
    __block int64_t outPos = 0;
    __block RecMicPcmReader localMic = micReader;
    __block BOOL sysEof = (aoutSysPcm == nil);
    __block NSMutableData *sysBuf = [NSMutableData data];
    __block int64_t sysBufStart = 0;
    dispatch_group_enter(g);
    [ainPcm requestMediaDataWhenReadyOnQueue:aq1
                                  usingBlock:^{
                                    if (audio1Done) return;
                                    int16_t sysChunk[1024 * 2];
                                    int16_t micChunk[1024];
                                    int16_t mixChunk[1024 * 2];
                                    while (ainPcm.readyForMoreMediaData) {
                                      @autoreleasepool {
                                        if (!expLive(gen) || atomic_load(&bad) || outPos >= totalOutFrames) {
                                          finishAudio1();
                                          return;
                                        }
                                        int64_t rem = totalOutFrames - outPos;
                                        int chunk = (int)(rem > 1024 ? 1024 : rem);
                                        memset(sysChunk, 0, (size_t)chunk * 4);
                                        if (effAudio == REC_AUDIO_MODE_MERGE && aoutSysPcm) {
                                          while (!sysEof) {
                                            int64_t haveEnd = sysBufStart + (int64_t)(sysBuf.length / 4);
                                            if (haveEnd >= outPos + chunk) break;
                                            CMSampleBufferRef asb = [aoutSysPcm copyNextSampleBuffer];
                                            if (!asb) {
                                              sysEof = YES;
                                              break;
                                            }
                                            CMTime pt = CMSampleBufferGetPresentationTimeStamp(asb);
                                            int64_t sbStart =
                                                (int64_t)llround((CMTimeGetSeconds(pt) - startSec) * REC_AUDIO_RATE);
                                            CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(asb);
                                            size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0;
                                            if (bb && len >= 4) {
                                              size_t sbFrames = len / 4;
                                              NSMutableData *tmp = [NSMutableData dataWithLength:len];
                                              CMBlockBufferCopyDataBytes(bb, 0, len, tmp.mutableBytes);
                                              int64_t sbEnd = sbStart + (int64_t)sbFrames;
                                              if (sbEnd > outPos) {
                                                if (sysBuf.length == 0) {
                                                  if (sbStart < outPos) {
                                                    size_t skipBytes = (size_t)(outPos - sbStart) * 4;
                                                    if (skipBytes < len) {
                                                      [sysBuf appendBytes:(const uint8_t *)tmp.bytes + skipBytes
                                                                   length:len - skipBytes];
                                                      sysBufStart = outPos;
                                                    }
                                                  } else {
                                                    [sysBuf appendData:tmp];
                                                    sysBufStart = sbStart;
                                                  }
                                                } else {
                                                  int64_t curEnd = sysBufStart + (int64_t)(sysBuf.length / 4);
                                                  if (sbStart > curEnd + REC_AUDIO_SNAP_FRAMES) {
                                                    size_t gapBytes = (size_t)(sbStart - curEnd) * 4;
                                                    [sysBuf increaseLengthBy:gapBytes];
                                                  } else if (sbStart < curEnd - REC_AUDIO_SNAP_FRAMES) {
                                                    size_t drop = (size_t)(curEnd - sbStart) * 4;
                                                    if (drop < len) {
                                                      [sysBuf appendBytes:(const uint8_t *)tmp.bytes + drop
                                                                   length:len - drop];
                                                    }
                                                    CFRelease(asb);
                                                    continue;
                                                  }
                                                  [sysBuf appendData:tmp];
                                                }
                                              }
                                            }
                                            CFRelease(asb);
                                          }
                                          if (sysBuf.length > 0) {
                                            int64_t bufFrames = (int64_t)(sysBuf.length / 4);
                                            if (sysBufStart < outPos) {
                                              int64_t dropF = MIN(bufFrames, outPos - sysBufStart);
                                              [sysBuf replaceBytesInRange:NSMakeRange(0, (size_t)dropF * 4)
                                                                withBytes:NULL
                                                                   length:0];
                                              sysBufStart += dropF;
                                              bufFrames = (int64_t)(sysBuf.length / 4);
                                            }
                                            int64_t overlapStart = MAX(outPos, sysBufStart);
                                            int64_t overlapEnd = MIN(outPos + chunk, sysBufStart + bufFrames);
                                            if (overlapEnd > overlapStart) {
                                              size_t dstOff = (size_t)(overlapStart - outPos);
                                              size_t srcOff = (size_t)(overlapStart - sysBufStart);
                                              size_t copyF = (size_t)(overlapEnd - overlapStart);
                                              memcpy(sysChunk + dstOff * 2, (const int16_t *)sysBuf.bytes + srcOff * 2,
                                                     copyF * 4);
                                              int64_t consumed = overlapEnd - sysBufStart;
                                              [sysBuf replaceBytesInRange:NSMakeRange(0, (size_t)consumed * 4)
                                                                withBytes:NULL
                                                                   length:0];
                                              sysBufStart += consumed;
                                            }
                                          }
                                        }
                                        size_t gotMic = 0;
                                        if (hasMicReader) {
                                          gotMic = rec_mic_reader_read(&localMic, micChunk, (size_t)chunk);
                                          if (localMic.failed) {
                                            atomic_store(&bad, YES);
                                            finishAudio1();
                                            return;
                                          }
                                        }
                                        rec_mix_stereo_s16(mixChunk, (size_t)chunk, sysChunk, (size_t)chunk, micChunk,
                                                           gotMic, effAudio);
                                        CMTime pts = CMTimeAdd(sessionStart, CMTimeMake(outPos, REC_AUDIO_RATE));
                                        CMSampleBufferRef outSb = createStereoPcmSampleBuffer(mixChunk, chunk, pts);
                                        if (!outSb || ![ainPcm appendSampleBuffer:outSb]) {
                                          if (outSb) CFRelease(outSb);
                                          atomic_store(&bad, YES);
                                          finishAudio1();
                                          return;
                                        }
                                        CFRelease(outSb);
                                        outPos += chunk;
                                      }
                                    }
                                  }];
  }
  if (ainSys) {
    dispatch_group_enter(g);
    [ainSys requestMediaDataWhenReadyOnQueue:aq2
                                  usingBlock:^{
                                    if (audio2Done) return;
                                    while (ainSys.readyForMoreMediaData) {
                                      CMSampleBufferRef sb =
                                          expLive(gen) && !atomic_load(&bad) ? [aoutSysPass copyNextSampleBuffer] : NULL;
                                      if (!sb) {
                                        finishAudio2();
                                        return;
                                      }
                                      if (trimmed) {
                                        CMTime pt = CMSampleBufferGetPresentationTimeStamp(sb);
                                        CMTime dur = CMSampleBufferGetDuration(sb);
                                        if ((CMTIME_IS_NUMERIC(dur) && CMTimeCompare(CMTimeAdd(pt, dur), startT) <= 0) ||
                                            CMTimeCompare(pt, endT) >= 0) {
                                          CFRelease(sb);
                                          continue;
                                        }
                                      }
                                      if (![ainSys appendSampleBuffer:sb])
                                        atomic_store(&bad, YES);
                                      CFRelease(sb);
                                    }
                                  }];
  }
  while (dispatch_group_wait(g, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC))) {
    if (expLive(gen) && !atomic_load(&bad) && writer.status == AVAssetWriterStatusWriting &&
        reader.status != AVAssetReaderStatusFailed) continue;
    atomic_store(&bad, YES);
    dispatch_sync(vq, finishVideo);
    if (ainPcm) dispatch_sync(aq1, finishAudio1);
    if (ainSys) dispatch_sync(aq2, finishAudio2);
    break;
  }
  if (micFp) fclose(micFp);
  if (xfer) {
    VTPixelTransferSessionInvalidate(xfer);
    CFRelease(xfer);
  }
  if (!expLive(gen)) {
    [reader cancelReading];
    [writer cancelWriting];
    [NSFileManager.defaultManager removeItemAtPath:tmpDst error:nil];
    recPost(@"export-cancelled", totalMs, 0, 0, orig, 0, 0, @"", dst, nil);
    return;
  }
  if (atomic_load(&bad) || reader.status == AVAssetReaderStatusFailed) {
    NSLog(@"PinShot export: %@ %@", reader.error, writer.error);
    [reader cancelReading];
    [writer cancelWriting];
    [NSFileManager.defaultManager removeItemAtPath:tmpDst error:nil];
    recPost(@"export-error", totalMs, 0, 0, orig, 0, 0, @"", dst, @"压缩编码失败");
    return;
  }
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  [writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
  dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
  if (!expLive(gen)) {
    [NSFileManager.defaultManager removeItemAtPath:tmpDst error:nil];
    recPost(@"export-cancelled", totalMs, 0, 0, orig, 0, 0, @"", dst, nil);
    return;
  }
  uint64_t bytes = writer.status == AVAssetWriterStatusCompleted ? fileSize(tmpDst) : 0;
  if (bytes == 0 || ![NSFileManager.defaultManager moveItemAtPath:tmpDst toPath:dst error:nil]) {
    [NSFileManager.defaultManager removeItemAtPath:tmpDst error:nil];
    recPost(@"export-error", totalMs, 0, 0, orig, 0, 0, @"", dst, @"压缩编码失败");
    return;
  }
  recPost(@"exported", totalMs, 0, bytes, orig, 100, outAudioFlag, cname, dst, nil);
}

static void exportGif(int gen, NSString *src, NSString *dst, int ow, int oh, int gfps, int64_t totalMs, uint64_t orig,
                      int64_t startMs, int64_t endMs) {
  AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:src] options:nil];
  NSError *err = nil;
  AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:&err];
  AVAssetTrack *vt = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
  if (!reader || !vt) {
    recPost(@"export-error", totalMs, 0, 0, orig, 0, 0, @"GIF", dst, @"读取源视频失败");
    return;
  }
  BOOL trimmed = startMs > 0 || (endMs > 0 && endMs < totalMs);
  int64_t sMs = trimmed ? MAX(0, startMs) : 0;
  int64_t eMs = trimmed ? MIN(totalMs, endMs > sMs ? endMs : totalMs) : totalMs;
  if (trimmed)
    reader.timeRange = CMTimeRangeMake(CMTimeMake(sMs, 1000), CMTimeMake(eMs - sMs, 1000));
  AVAssetReaderTrackOutput *vout = [AVAssetReaderTrackOutput
      assetReaderTrackOutputWithTrack:vt
                       outputSettings:@{(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA)}];
  vout.alwaysCopiesSampleData = NO;
  [reader addOutput:vout];
  if (![reader startReading]) {
    recPost(@"export-error", totalMs, 0, 0, orig, 0, 0, @"GIF", dst, @"解码源视频失败");
    return;
  }
  [NSFileManager.defaultManager removeItemAtPath:dst error:nil];
  [NSFileManager.defaultManager createDirectoryAtPath:dst.stringByDeletingLastPathComponent
                          withIntermediateDirectories:YES
                                           attributes:nil
                                                error:nil];
  PSGifWriter gif;
  FILE *gifFile = fopen(dst.fileSystemRepresentation, "wb");
  if (!gifOpen(&gif, gifFile, ow, oh)) {
    if (gifFile) [NSFileManager.defaultManager removeItemAtPath:dst error:nil];
    [reader cancelReading];
    recPost(@"export-error", totalMs, 0, 0, orig, 0, 0, @"GIF", dst, @"无法创建 GIF 文件");
    return;
  }
  uint8_t *rgbFrame = (uint8_t *)malloc((size_t)ow * oh * 3);
  if (!rgbFrame) {
    gifFree(&gif);
    [reader cancelReading];
    [NSFileManager.defaultManager removeItemAtPath:dst error:nil];
    recPost(@"export-error", totalMs, 0, 0, orig, 0, 0, @"GIF", dst, @"生成 GIF 失败");
    return;
  }
  double step = 1.0 / gfps;
  int stepCs = MAX(2, (100 + gfps / 2) / gfps);
  double startSec = sMs / 1000.0, endSec = eMs / 1000.0;
  double nextWant = startSec, prevTs = -1.0, span = MAX(0.001, endSec - startSec);
  int lastPct = -1;
  BOOL cancelled = NO;
  CMSampleBufferRef sb;
  while ((sb = [vout copyNextSampleBuffer])) {
    if (!expLive(gen)) {
      CFRelease(sb);
      cancelled = YES;
      break;
    }
    double t = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sb));
    if (trimmed && t > endSec + 1e-6) {
      CFRelease(sb);
      break;
    }
    if (t + 1e-6 < nextWant) {
      CFRelease(sb);
      continue;
    }
    while (nextWant <= t + 1e-6)
      nextWant += step;
    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
    if (pb) {
      CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
      const uint8_t *scan0 = (const uint8_t *)CVPixelBufferGetBaseAddress(pb);
      int sw = (int)CVPixelBufferGetWidth(pb), sh = (int)CVPixelBufferGetHeight(pb);
      size_t pitch = CVPixelBufferGetBytesPerRow(pb);
      if (ow == sw && oh == sh) {
        for (int y = 0; y < oh; y++) {
          const uint8_t *s = scan0 + (size_t)y * pitch;
          uint8_t *d = rgbFrame + (size_t)y * ow * 3;
          for (int x = 0; x < ow; x++) {
            d[x * 3 + 0] = s[x * 4 + 2];
            d[x * 3 + 1] = s[x * 4 + 1];
            d[x * 3 + 2] = s[x * 4 + 0];
          }
        }
      } else {
        for (int y = 0; y < oh; y++) {
          int y0 = y * sh / oh, y1 = MAX(y0 + 1, (y + 1) * sh / oh);
          if (y1 > sh)
            y1 = sh;
          uint8_t *d = rgbFrame + (size_t)y * ow * 3;
          for (int x = 0; x < ow; x++) {
            int x0 = x * sw / ow, x1 = MAX(x0 + 1, (x + 1) * sw / ow);
            if (x1 > sw)
              x1 = sw;
            uint32_t sr = 0, sg = 0, sbv = 0, cnt = 0;
            for (int yy = y0; yy < y1; yy++) {
              const uint8_t *s = scan0 + (size_t)yy * pitch;
              for (int xx = x0; xx < x1; xx++, cnt++) {
                sr += s[xx * 4 + 2];
                sg += s[xx * 4 + 1];
                sbv += s[xx * 4 + 0];
              }
            }
            d[x * 3 + 0] = (uint8_t)(sr / cnt);
            d[x * 3 + 1] = (uint8_t)(sg / cnt);
            d[x * 3 + 2] = (uint8_t)(sbv / cnt);
          }
        }
      }
      CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
      if (prevTs >= 0.0 && t > prevTs) {
        int realCs = (int)lround((t - prevTs) * 100.0);
        if (realCs > stepCs)
          gifExtendPendingDelay(&gif, MIN(realCs - stepCs, 500));
      }
      prevTs = t;
      gifAddFrame(&gif, rgbFrame, stepCs);
    }
    CFRelease(sb);
    if (gif.failed || ferror(gif.fp)) break;
    int pct = (int)MIN(98, MAX(0, (t - startSec) / span * 98.0));
    if (pct - lastPct >= 5) {
      lastPct = pct;
      recPost(@"exporting", totalMs, 0, 0, orig, pct, 0, @"GIF", dst, nil);
    }
  }
  if (!cancelled && !expLive(gen))
    cancelled = YES;
  uint64_t bytes = 0;
  if (cancelled) {
    [reader cancelReading];
    gifFree(&gif);
    [NSFileManager.defaultManager removeItemAtPath:dst error:nil];
  } else {
    if (prevTs >= 0.0 && endSec > prevTs) {
      int tailCs = (int)lround((endSec - prevTs) * 100.0);
      if (tailCs > stepCs)
        gifExtendPendingDelay(&gif, MIN(tailCs - stepCs, 300));
    }
    if (reader.status != AVAssetReaderStatusFailed && !ferror(gif.fp))
      bytes = gifFinish(&gif);
    gifFree(&gif);
  }
  free(rgbFrame);
  if (cancelled) {
    recPost(@"export-cancelled", totalMs, 0, 0, orig, 0, 0, @"GIF", dst, nil);
    return;
  }
  if (!bytes) {
    [NSFileManager.defaultManager removeItemAtPath:dst error:nil];
    recPost(@"export-error", totalMs, 0, 0, orig, 0, 0, @"GIF", dst, @"生成 GIF 失败");
    return;
  }
  recPost(@"exported", totalMs, 0, bytes, orig, 100, 0, @"GIF", dst, nil);
}

int32_t ps_rec_export(const uint8_t *dest_path, int64_t dest_path_len, int32_t fmt, int32_t quality, int32_t max_side,
                      int32_t gif_fps, int32_t start_ms, int32_t end_ms, int32_t audio_mode) {
  if (!expGroup)
    expGroup = dispatch_group_create();
  if (atomic_load(&expRunning)) {
    if (dispatch_group_wait(expGroup, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) != 0 ||
        atomic_load(&expRunning))
      return 0;
  }
  if (!masterPath)
    return 0;
  NSString *dst = ps_nsstr(dest_path, dest_path_len);
  if (!dst.length)
    return 0;
  NSString *src = masterPath, *micP = masterMicPath, *mcodec = masterCodec;
  int64_t totalMs = masterMs;
  uint64_t orig = masterBytes;
  int sw = masterW, sh = masterH, fps = masterFps, audio = masterAudio;
  int effAudio = effAudioMode(audio, audio_mode);
  int masterEff = (audio & 1) != 0 ? REC_AUDIO_MODE_SYS_ONLY : REC_AUDIO_MODE_MUTE;
  int64_t sMs = start_ms > 0 ? start_ms : 0;
  int64_t eMs = (end_ms > 0 && end_ms < totalMs) ? end_ms : totalMs;
  if (sMs >= eMs) {
    sMs = 0;
    eMs = totalMs;
  }
  BOOL trimmed = (sMs > 0 || eMs < totalMs);
  if (fmt == 3)
    fmt = 0;
  int gfps = gif_fps <= 0 ? 15 : gif_fps;
  int ow, oh;
  compute_scaled_dims(sw, sh, max_side, &ow, &oh);
  int gen = atomic_fetch_add(&expGen, 1) + 1;
  atomic_store(&expRunning, 1);
  dispatch_group_enter(expGroup);
  // The export worker enters Pion while the main thread can continue running UI code.
  if (fmt == 2) pion_enter_mt();
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    @autoreleasepool {
      BOOL sameCodec = (fmt == 0) == [mcodec hasPrefix:@"HEVC"];
      if (!trimmed && fmt != 2 && quality == 0 && ow == sw && oh == sh && sameCodec && effAudio == masterEff) {
        NSString *tmpDst = [dst stringByAppendingFormat:@".tmp.%d.mp4", gen];
        [NSFileManager.defaultManager removeItemAtPath:tmpDst error:nil];
        [NSFileManager.defaultManager createDirectoryAtPath:dst.stringByDeletingLastPathComponent
                                withIntermediateDirectories:YES
                                                 attributes:nil
                                                      error:nil];
        if ([NSFileManager.defaultManager copyItemAtPath:src toPath:tmpDst error:nil] && expLive(gen) &&
            [NSFileManager.defaultManager moveItemAtPath:tmpDst toPath:dst error:nil]) {
          recPost(@"exported", totalMs, 0, fileSize(dst), orig, 100, effAudio != REC_AUDIO_MODE_MUTE, mcodec, dst, nil);
        } else {
          [NSFileManager.defaultManager removeItemAtPath:tmpDst error:nil];
          if (!expLive(gen))
            recPost(@"export-cancelled", totalMs, 0, 0, orig, 0, 0, @"", dst, nil);
          else
            recPost(@"export-error", totalMs, 0, 0, orig, 0, 0, @"", dst, @"保存文件失败");
        }
      } else if (fmt == 2)
        exportGif(gen, src, dst, ow, oh, gfps, totalMs, orig, sMs, eMs);
      else
        exportMp4(gen, src, micP, mcodec, dst, fmt, quality, sw, sh, ow, oh, fps, totalMs, orig, sMs, eMs, effAudio);
    }
    atomic_store(&expRunning, 0);
    dispatch_group_leave(expGroup);
  });
  return 1;
}

static dispatch_queue_t trimQueue;
static AVAssetImageGenerator *trimImgGen;
static NSString *trimImgPath;
static _Atomic int trimSession = 0;
static _Atomic int trimFrameSeq = 0;

static NSMutableData *makeBmpData(int w, int h) {
  NSMutableData *out = [NSMutableData dataWithLength:54 + (size_t)w * h * 4];
  uint8_t *hdr = out.mutableBytes;
  rec_bmp_header(hdr, w, h);
  return out;
}

static void drawCGImageIntoBmp(CGImageRef img, uint8_t *dst, int dstW, int dstH, int dx, int dy, int dw, int dh,
                               BOOL cover) {
  if (!img || dw <= 0 || dh <= 0) return;
  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  CGContextRef ctx = CGBitmapContextCreate(dst, (size_t)dstW, (size_t)dstH, 8, (size_t)dstW * 4, cs,
                                           kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
  CGColorSpaceRelease(cs);
  if (!ctx) return;
  CGContextSetInterpolationQuality(ctx, kCGInterpolationMedium);
  CGRect tile = CGRectMake(dx, dstH - dy - dh, dw, dh);
  CGContextSaveGState(ctx);
  CGContextClipToRect(ctx, tile);
  double sw = (double)CGImageGetWidth(img), sh = (double)CGImageGetHeight(img);
  CGRect drawRect = tile;
  if (cover && sw > 0 && sh > 0) {
    double s = MAX((double)dw / sw, (double)dh / sh);
    double rw = sw * s, rh = sh * s;
    drawRect = CGRectMake(CGRectGetMidX(tile) - rw * 0.5, CGRectGetMidY(tile) - rh * 0.5, rw, rh);
  }
  CGContextDrawImage(ctx, drawRect, img);
  CGContextRestoreGState(ctx);
  CGContextRelease(ctx);
}

static void trimPostBytes(NSDictionary *o, NSData *bytes) {
  NSData *j = [NSJSONSerialization dataWithJSONObject:o options:0 error:nil];
  mb_post("ps", j.bytes, j.length, bytes.bytes, bytes.length);
}

void ps_rec_strip(int32_t gen, int32_t count, int32_t thumb_w, int32_t thumb_h) {
  if (!masterPath) return;
  NSString *src = masterPath;
  int64_t totalMs = MAX(1, masterMs);
  int cnt = count < 1 ? 1 : (count > 20 ? 20 : count);
  int tw = thumb_w < 16 ? 16 : (thumb_w > 160 ? 160 : thumb_w);
  int th = thumb_h < 16 ? 16 : (thumb_h > 120 ? 120 : thumb_h);
  int sess = atomic_load(&trimSession);
  if (!trimQueue)
    trimQueue = dispatch_queue_create("pinshot.trim", DISPATCH_QUEUE_SERIAL);
  dispatch_async(trimQueue, ^{
    @autoreleasepool {
      if (atomic_load(&trimSession) != sess) return;
      AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:src] options:nil];
      AVAssetImageGenerator *ig = [AVAssetImageGenerator assetImageGeneratorWithAsset:asset];
      ig.appliesPreferredTrackTransform = YES;
      ig.maximumSize = CGSizeMake(tw * 2, th * 2);
      ig.requestedTimeToleranceBefore = CMTimeMake(120, 1000);
      ig.requestedTimeToleranceAfter = CMTimeMake(120, 1000);
      int totalW = cnt * tw;
      NSMutableData *bmp = makeBmpData(totalW, th);
      uint8_t *px = (uint8_t *)bmp.mutableBytes + 54;
      BOOL any = NO;
      for (int i = 0; i < cnt; i++) {
        if (atomic_load(&trimSession) != sess) return;
        int64_t tms = cnt > 1 ? (int64_t)((double)totalMs * ((double)i + 0.5) / (double)cnt) : 0;
        CGImageRef img = [ig copyCGImageAtTime:CMTimeMake(tms, 1000) actualTime:NULL error:nil];
        if (!img && i == 0)
          img = [ig copyCGImageAtTime:kCMTimeZero actualTime:NULL error:nil];
        if (img) {
          drawCGImageIntoBmp(img, px, totalW, th, i * tw, 0, tw, th, YES);
          CGImageRelease(img);
          any = YES;
        }
      }
      if (any && atomic_load(&trimSession) == sess) {
        trimPostBytes(@{@"do" : @"rec-strip", @"gen" : @(gen), @"w" : @(totalW), @"h" : @(th)}, bmp);
      }
    }
  });
}

void ps_rec_frame(int32_t req_id, int32_t ms, int32_t max_w, int32_t max_h) {
  if (!masterPath) return;
  NSString *src = masterPath;
  int mw = max_w < 32 ? 32 : (max_w > 1920 ? 1920 : max_w);
  int mh = max_h < 32 ? 32 : (max_h > 1080 ? 1080 : max_h);
  int sess = atomic_load(&trimSession);
  if (!trimQueue)
    trimQueue = dispatch_queue_create("pinshot.trim", DISPATCH_QUEUE_SERIAL);
  int rms = MAX(0, ms);
  int seq = atomic_fetch_add(&trimFrameSeq, 1) + 1;
  dispatch_async(trimQueue, ^{
    if (atomic_load(&trimFrameSeq) != seq || atomic_load(&trimSession) != sess) return;
    @autoreleasepool {
      if (!trimImgGen || ![trimImgPath isEqual:src]) {
        if (trimImgGen) [trimImgGen cancelAllCGImageGeneration];
        AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:src] options:nil];
        trimImgGen = [AVAssetImageGenerator assetImageGeneratorWithAsset:asset];
        trimImgGen.appliesPreferredTrackTransform = YES;
        trimImgGen.requestedTimeToleranceBefore = CMTimeMake(16, 1000);
        trimImgGen.requestedTimeToleranceAfter = CMTimeMake(16, 1000);
        trimImgPath = src;
      }
      trimImgGen.maximumSize = CGSizeMake(mw, mh);
      CMTime actual = kCMTimeZero;
      CGImageRef img = [trimImgGen copyCGImageAtTime:CMTimeMake(rms, 1000) actualTime:&actual error:nil];
      if (!img && rms > 0)
        img = [trimImgGen copyCGImageAtTime:CMTimeMake(MAX(0, rms - 100), 1000) actualTime:&actual error:nil];
      if (img && atomic_load(&trimSession) == sess) {
        int sw = (int)CGImageGetWidth(img), sh = (int)CGImageGetHeight(img);
        double s = MIN(1.0, MIN((double)mw / MAX(1, sw), (double)mh / MAX(1, sh)));
        int ow = MAX(2, (int)(sw * s + 0.5));
        int oh = MAX(2, (int)(sh * s + 0.5));
        NSMutableData *bmp = makeBmpData(ow, oh);
        drawCGImageIntoBmp(img, (uint8_t *)bmp.mutableBytes + 54, ow, oh, 0, 0, ow, oh, NO);
        int ams = CMTIME_IS_NUMERIC(actual) ? (int)lround(CMTimeGetSeconds(actual) * 1000.0) : rms;
        trimPostBytes(@{@"do" : @"rec-frame", @"id" : @(req_id), @"ms" : @(ams), @"w" : @(ow), @"h" : @(oh)}, bmp);
      }
      if (img) CGImageRelease(img);
    }
  });
}

static int masterRdFd = -1;
static NSString *masterRdPath;

static void recMasterRdClose(void) {
  @synchronized(@"pinshot.master.rd") {
    if (masterRdFd >= 0) {
      close(masterRdFd);
      masterRdFd = -1;
    }
    masterRdPath = nil;
  }
}

double ps_rec_master_size(void) {
  NSString *p = masterPath;
  if (!p.length) return 0.0;
  return (double)fileSize(p);
}

uint8_t *ps_rec_master_read(double offset, int32_t length) {
  if (length <= 0 || offset < 0.0) return ps_buf_empty();
  NSString *p = masterPath;
  if (!p.length) return ps_buf_empty();
  uint8_t *out = ps_buf_alloc((size_t)length);
  if (!out) return ps_buf_empty();
  ssize_t got = 0;
  @synchronized(@"pinshot.master.rd") {
    if (masterRdFd < 0 || ![masterRdPath isEqualToString:p]) {
      if (masterRdFd >= 0) close(masterRdFd);
      masterRdFd = open(p.fileSystemRepresentation, O_RDONLY);
      masterRdPath = masterRdFd >= 0 ? p : nil;
    }
    if (masterRdFd >= 0) {
      got = pread(masterRdFd, out, (size_t)length, (off_t)offset);
      if (got < 0) got = 0;
    }
  }
  if (got <= 0) {
    ps_buf_free(out);
    return ps_buf_empty();
  }
  if ((int32_t)got == length) return out;
  uint8_t *trimmed = ps_buf_from_bytes(out, (size_t)got);
  ps_buf_free(out);
  return trimmed ? trimmed : ps_buf_empty();
}

static void ps_rec_trim_close(void) {
  recMasterRdClose();
  atomic_fetch_add(&trimSession, 1);
  if (trimQueue) {
    dispatch_async(trimQueue, ^{
      if (trimImgGen) [trimImgGen cancelAllCGImageGeneration];
      trimImgGen = nil;
      trimImgPath = nil;
    });
  }
}

void ps_rec_export_cancel(void) { atomic_fetch_add(&expGen, 1); }

int32_t ps_rec_reuse(const uint8_t *src_path, int64_t src_path_len, const uint8_t *dst_path, int64_t dst_path_len) {
  NSString *src = ps_nsstr(src_path, src_path_len), *dst = ps_nsstr(dst_path, dst_path_len);
  if (!src.length || fileSize(src) == 0)
    return 0;
  if (!dst.length || [src isEqual:dst]) {
    return 1;
  }
  [NSFileManager.defaultManager createDirectoryAtPath:dst.stringByDeletingLastPathComponent
                          withIntermediateDirectories:YES
                                           attributes:nil
                                                error:nil];
  [NSFileManager.defaultManager removeItemAtPath:dst error:nil];
  if (![NSFileManager.defaultManager copyItemAtPath:src toPath:dst error:nil])
    return -1;
  return 1;
}

int32_t ps_rec_has_av1(void) { return 0; }

uint8_t *ps_rec_preview(void) { return ps_data(masterPreview); }

void ps_rec_end(void) {
  ps_rec_trim_close();
  frameHide();
  drawRecording = NO;
  R.prepared = NO;
  R.aspectW = 0, R.aspectH = 0;
  drawSync();
  R.session++;
  atomic_fetch_add(&expGen, 1);
  if (recorder)
    [recorder finish:YES];
  ps_mic_watch(0);
  NSString *p = masterPath;
  NSString *mp = masterMicPath;
  masterPath = nil;
  masterMicPath = nil;
  masterCodec = nil;
  masterBytes = 0;
  masterAudio = 0;
  masterMicHadSound = 1;
  masterMicLostMs = -1;
  masterPreview = nil;
  recScreen = nil;
  [excluded removeAllObjects];
  [recUiWids removeAllObjects];
  if (p || mp) {
    if (expGroup && atomic_load(&expRunning)) {
      dispatch_group_notify(expGroup, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        if (p) [NSFileManager.defaultManager removeItemAtPath:p error:nil];
        if (mp) [NSFileManager.defaultManager removeItemAtPath:mp error:nil];
      });
    } else {
      if (p) [NSFileManager.defaultManager removeItemAtPath:p error:nil];
      if (mp) [NSFileManager.defaultManager removeItemAtPath:mp error:nil];
    }
  }
}

void ps_rec_exclude(int32_t wid) {
  NSWindow *w = mb_app_window_of(wid);
  if (!w)
    return;
  mb_app_window_clear(wid);
  ps_rec_bar_level(w);
  if (!excluded)
    excluded = [NSMutableSet set];
  [excluded addObject:@(w.windowNumber)];
  if (!recUiWids)
    recUiWids = [NSMutableSet set];
  [recUiWids addObject:@(wid)];
  if (!getenv("PINSHOT_REC_SHOW"))
    w.sharingType = NSWindowSharingNone;
}

void ps_next_win_clear(void) {}

void ps_next_win_clear_active(void) {}
