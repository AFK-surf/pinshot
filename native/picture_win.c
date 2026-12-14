#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include "wic_util_win.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "ps_buf.h"
#include "rec_math.h"

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

HRESULT ps_wic_factory(IWICImagingFactory **factory) {
  return CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory,
                          (void **)factory);
}

HRESULT ps_wic_decode(const BYTE *data, DWORD size, IWICImagingFactory **factory, IWICStream **stream,
                      IWICBitmapDecoder **decoder, IWICBitmapFrameDecode **frame) {
  HRESULT hr = ps_wic_factory(factory);
  if (SUCCEEDED(hr)) hr = IWICImagingFactory_CreateStream(*factory, stream);
  if (SUCCEEDED(hr)) hr = IWICStream_InitializeFromMemory(*stream, (BYTE *)data, size);
  if (SUCCEEDED(hr))
    hr = IWICImagingFactory_CreateDecoderFromStream(*factory, (IStream *)*stream, NULL, WICDecodeMetadataCacheOnDemand, decoder);
  if (SUCCEEDED(hr)) hr = IWICBitmapDecoder_GetFrame(*decoder, 0, frame);
  return hr;
}

HRESULT ps_wic_encoder(IWICImagingFactory *factory, const GUID *container, IStream **stream,
                       IWICBitmapEncoder **encoder, IWICBitmapFrameEncode **frame, IPropertyBag2 **options) {
  HRESULT hr = CreateStreamOnHGlobal(NULL, TRUE, stream);
  if (SUCCEEDED(hr)) hr = IWICImagingFactory_CreateEncoder(factory, container, NULL, encoder);
  if (SUCCEEDED(hr)) hr = IWICBitmapEncoder_Initialize(*encoder, *stream, WICBitmapEncoderNoCache);
  if (SUCCEEDED(hr)) hr = IWICBitmapEncoder_CreateNewFrame(*encoder, frame, options);
  return hr;
}

HRESULT ps_wic_frame(IWICBitmapFrameEncode *frame, IPropertyBag2 *options, UINT w, UINT h) {
  HRESULT hr = IWICBitmapFrameEncode_Initialize(frame, options);
  return SUCCEEDED(hr) ? IWICBitmapFrameEncode_SetSize(frame, w, h) : hr;
}

HRESULT ps_wic_commit(IWICBitmapEncoder *encoder, IWICBitmapFrameEncode *frame) {
  HRESULT hr = IWICBitmapFrameEncode_Commit(frame);
  return SUCCEEDED(hr) ? IWICBitmapEncoder_Commit(encoder) : hr;
}

static uint8_t *pic_none(void) { return ps_buf_empty(); }

static uint8_t *pic_bytes(const void *p, size_t n) { return ps_buf_from_bytes(p, n); }

static int is_png_or_jpeg(const uint8_t *b, size_t n) {
  if (n >= 8 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G') return 1;
  if (n >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) return 1;
  return 0;
}

typedef struct {
  HRESULT co;
  IWICImagingFactory *f;
  IWICStream *in;
  IWICBitmapDecoder *dec;
  IWICBitmapFrameDecode *frame;
} Decoded;

static void decoded_let_go(Decoded *d) {
  if (d->frame) IWICBitmapFrameDecode_Release(d->frame);
  if (d->dec) IWICBitmapDecoder_Release(d->dec);
  if (d->in) IWICStream_Release(d->in);
  if (d->f) IWICImagingFactory_Release(d->f);
  if (SUCCEEDED(d->co)) CoUninitialize();
  memset(d, 0, sizeof *d);
}

static int decoded(const uint8_t *b, size_t n, Decoded *d) {
  memset(d, 0, sizeof *d);
  d->co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  if (!is_png_or_jpeg(b, n) || n > 0x7FFFFFFF) return 0;
  return SUCCEEDED(ps_wic_decode(b, (DWORD)n, &d->f, &d->in, &d->dec, &d->frame));
}

static uint8_t *encoded(IWICImagingFactory *f, IWICBitmapSource *src, const GUID *container, int q) {
  uint8_t *out = NULL;
  IStream *st = NULL;
  IWICBitmapEncoder *enc = NULL;
  IWICBitmapFrameEncode *fr = NULL;
  IPropertyBag2 *opts = NULL;
  UINT w = 0, h = 0;
  WICPixelFormatGUID fmt;
  IWICBitmapSource_GetPixelFormat(src, &fmt);
  IWICBitmapSource_GetSize(src, &w, &h);
  int ok = SUCCEEDED(ps_wic_encoder(f, container, &st, &enc, &fr, &opts));
  if (ok && q > 0 && opts) {
    PROPBAG2 p[2];
    VARIANT v[2];
    memset(p, 0, sizeof p);
    VariantInit(&v[0]);
    VariantInit(&v[1]);
    p[0].pstrName = L"ImageQuality";
    v[0].vt = VT_R4;
    v[0].fltVal = (float)q / 100.0f;
    p[1].pstrName = L"JpegYCrCbSubsampling";
    v[1].vt = VT_UI1;
    v[1].bVal = (BYTE)WICJpegYCrCbSubsampling444;
    IPropertyBag2_Write(opts, 2, p, v);
  }
  ok = ok && SUCCEEDED(ps_wic_frame(fr, opts, w, h)) &&
       SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(fr, &fmt)) &&
       SUCCEEDED(IWICBitmapFrameEncode_WriteSource(fr, src, NULL)) && SUCCEEDED(ps_wic_commit(enc, fr));
  if (ok) {
    HGLOBAL g = NULL;
    STATSTG ss;
    if (SUCCEEDED(GetHGlobalFromStream(st, &g)) && SUCCEEDED(IStream_Stat(st, &ss, STATFLAG_NONAME))) {
      void *p = GlobalLock(g);
      if (p) {
        out = pic_bytes(p, (size_t)ss.cbSize.QuadPart);
        GlobalUnlock(g);
      }
    }
  }
  if (opts) IPropertyBag2_Release(opts);
  if (fr) IWICBitmapFrameEncode_Release(fr);
  if (enc) IWICBitmapEncoder_Release(enc);
  if (st) IStream_Release(st);
  return out ? out : pic_none();
}

uint8_t *ps_picture_jpeg(const uint8_t *pic, int64_t pic_len, int32_t quality) {
  Decoded d = {.co = E_FAIL};
  uint8_t *out = NULL;
  if (pic && pic_len > 0 && decoded(pic, (size_t)pic_len, &d)) {
    IWICBitmapSource *bgr = ps_wic_convert(d.f, (IWICBitmapSource *)d.frame, &GUID_WICPixelFormat24bppBGR);
    if (bgr) {
      out = encoded(d.f, bgr, &GUID_ContainerFormatJpeg, quality < 1 ? 1 : (quality > 100 ? 100 : quality));
      IWICBitmapSource_Release(bgr);
    }
  }
  decoded_let_go(&d);
  return out ? out : pic_none();
}

uint8_t *ps_picture_oriented(const uint8_t *pic, int64_t pic_len, int32_t turns, int32_t flipped, int32_t shown) {
  Decoded d = {.co = E_FAIL};
  uint8_t *out = NULL;
  IWICBitmapFlipRotator *rot = NULL;
  IWICBitmapSource *bgra = NULL;
  uint8_t *px = NULL;
  if (!pic || pic_len <= 0 || !decoded(pic, (size_t)pic_len, &d)) goto done;
  turns = ((turns % 4) + 4) % 4;
  int wic_turns = turns;
  static const WICBitmapTransformOptions rots[4] = {WICBitmapTransformRotate0, WICBitmapTransformRotate90,
                                                    WICBitmapTransformRotate180, WICBitmapTransformRotate270};
  WICBitmapTransformOptions how = (WICBitmapTransformOptions)(rots[wic_turns] | (flipped ? WICBitmapTransformFlipHorizontal : 0));
  bgra = ps_wic_convert(d.f, (IWICBitmapSource *)d.frame, &GUID_WICPixelFormat32bppBGRA);
  if (!bgra || FAILED(IWICImagingFactory_CreateBitmapFlipRotator(d.f, &rot)) ||
      FAILED(IWICBitmapFlipRotator_Initialize(rot, bgra, how)))
    goto done;
  UINT w = 0, h = 0;
  IWICBitmapFlipRotator_GetSize(rot, &w, &h);
  if (!w || !h || (uint64_t)w * h > 0x10000000ULL) goto done;
  size_t n = (size_t)w * h;
  px = (uint8_t *)malloc(54 + n * 4);
  if (!px) goto done;
  uint8_t *bits = px + 54;
  if (FAILED(IWICBitmapFlipRotator_CopyPixels(rot, NULL, w * 4, (UINT)(n * 4), bits))) goto done;
  int opaque = 1;
  for (size_t i = 0; i < n && opaque; i++) opaque = bits[i * 4 + 3] == 0xFF;
  if (shown && opaque) {
    ps_bmp_header(px, (int32_t)w, (int32_t)h);
    out = pic_bytes(px, 54 + n * 4);
  } else {
    IWICBitmap *bm = NULL;
    if (SUCCEEDED(IWICImagingFactory_CreateBitmapFromMemory(d.f, w, h, &GUID_WICPixelFormat32bppBGRA, w * 4,
                                                            (UINT)(n * 4), bits, &bm))) {
      out = encoded(d.f, (IWICBitmapSource *)bm, &GUID_ContainerFormatPng, 0);
      IWICBitmap_Release(bm);
    }
  }
done:
  free(px);
  if (rot) IWICBitmapFlipRotator_Release(rot);
  if (bgra) IWICBitmapSource_Release(bgra);
  decoded_let_go(&d);
  return out ? out : pic_none();
}
