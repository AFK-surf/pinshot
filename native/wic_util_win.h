#pragma once
#include <wincodec.h>

#ifdef __cplusplus
extern "C" {
#endif

HRESULT ps_wic_factory(IWICImagingFactory **factory);
HRESULT ps_wic_decode(const BYTE *data, DWORD size, IWICImagingFactory **factory, IWICStream **stream,
                      IWICBitmapDecoder **decoder, IWICBitmapFrameDecode **frame);
HRESULT ps_wic_encoder(IWICImagingFactory *factory, const GUID *container, IStream **stream,
                       IWICBitmapEncoder **encoder, IWICBitmapFrameEncode **frame, IPropertyBag2 **options);
HRESULT ps_wic_frame(IWICBitmapFrameEncode *frame, IPropertyBag2 *options, UINT w, UINT h);
HRESULT ps_wic_commit(IWICBitmapEncoder *encoder, IWICBitmapFrameEncode *frame);

#ifdef __cplusplus
}
#else
static inline IWICBitmapSource *ps_wic_convert(IWICImagingFactory *f, IWICBitmapSource *src, REFWICPixelFormatGUID fmt) {
  IWICFormatConverter *c = NULL;
  if (FAILED(IWICImagingFactory_CreateFormatConverter(f, &c))) return NULL;
  if (FAILED(IWICFormatConverter_Initialize(c, src, fmt, WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom))) {
    IWICFormatConverter_Release(c);
    return NULL;
  }
  return (IWICBitmapSource *)c;
}
#endif
