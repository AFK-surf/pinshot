#define NOMINMAX
#define _USE_MATH_DEFINES
#include <windows.h>
#include <wincodec.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl.h>
#include <cmath>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include <algorithm>
#include "ps_buf.h"

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")

using Microsoft::WRL::ComPtr;

extern "C" void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen);

struct TrJob {
  int id;
  int zh;
  std::vector<uint8_t> pic;
  std::string spec;
};

struct Block {
  double x, y, w, h, lh, angle;
  int draw;
  std::wstring text;
};

static std::wstring wide(const std::string &s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), NULL, 0);
  std::wstring w(n > 0 ? n : 0, L'\0');
  if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
  return w;
}

static std::string narrow(const wchar_t *s, int n) {
  int m = WideCharToMultiByte(CP_UTF8, 0, s, n, NULL, 0, NULL, NULL);
  std::string o(m > 0 ? m : 0, '\0');
  if (m > 0) WideCharToMultiByte(CP_UTF8, 0, s, n, &o[0], m, NULL, NULL);
  return o;
}

static std::vector<Block> parse_spec(const std::string &spec) {
  std::vector<Block> out;
  size_t at = 0;
  while (at < spec.size()) {
    size_t end = spec.find('\n', at);
    if (end == std::string::npos) end = spec.size();
    std::string row = spec.substr(at, end - at);
    at = end + 1;
    Block b = {};
    double v[6] = {0};
    int draw = 0;
    size_t p = 0;
    bool ok = true;
    for (int i = 0; i < 7 && ok; i++) {
      size_t t = row.find('\t', p);
      if (t == std::string::npos) {
        ok = false;
        break;
      }
      std::string f = row.substr(p, t - p);
      if (i < 6) v[i] = atof(f.c_str());
      else draw = atoi(f.c_str());
      p = t + 1;
    }
    if (!ok) continue;
    b.x = v[0], b.y = v[1], b.w = v[2], b.h = v[3], b.lh = v[4], b.angle = v[5], b.draw = draw;
    b.text = wide(row.substr(p));
    out.push_back(b);
  }
  return out;
}

static bool unspaced(wchar_t c) {
  return (c >= 0x2E80 && c <= 0x9FFF) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFE30 && c <= 0xFE4F) ||
         (c >= 0xFF00 && c <= 0xFFEF) || (c >= 0x3000 && c <= 0x303F) || (c >= 0xAC00 && c <= 0xD7AF);
}

static bool blank(wchar_t c) { return c == L' ' || c == L'\t' || c == L'\n' || c == L'\r' || c == 0x3000 || c == 0xA0; }

static int channel_median(std::vector<int> &v) {
  if (v.empty()) return 255;
  size_t m = v.size() / 2;
  std::nth_element(v.begin(), v.begin() + m, v.end());
  return v[m];
}

static double clamp01(double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); }

static void tell_failed(int id, const char *why) {
  char json[128];
  int n = snprintf(json, sizeof json, "{\"do\":\"tr-pic\",\"id\":%d,\"ok\":0,\"why\":\"%s\"}", id, why);
  mb_post("ps", json, ps_print_len(n, sizeof json), NULL, 0);
}

static void tr_run(TrJob *job) {
  ComPtr<IWICImagingFactory> wic;
  ComPtr<IWICStream> in;
  ComPtr<IWICBitmapDecoder> dec;
  ComPtr<IWICBitmapFrameDecode> frame;
  ComPtr<IWICBitmapSource> conv;
  ComPtr<IWICBitmap> bmp;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
      FAILED(wic->CreateStream(&in)) ||
      FAILED(in->InitializeFromMemory(job->pic.data(), (DWORD)job->pic.size())) ||
      FAILED(wic->CreateDecoderFromStream(in.Get(), NULL, WICDecodeMetadataCacheOnDemand, &dec)) ||
      FAILED(dec->GetFrame(0, &frame)) ||
      FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppPBGRA, frame.Get(), &conv)) ||
      FAILED(wic->CreateBitmapFromSource(conv.Get(), WICBitmapCacheOnLoad, &bmp))) {
    tell_failed(job->id, "decode");
    return;
  }
  UINT W = 0, H = 0;
  bmp->GetSize(&W, &H);
  if (W == 0 || H == 0) {
    tell_failed(job->id, "decode");
    return;
  }
  std::vector<Block> blocks = parse_spec(job->spec);

  std::vector<uint32_t> bgs(blocks.size(), 0xFFFFFFFFu);
  bool solid = true;
  {
    WICRect all = {0, 0, (INT)W, (INT)H};
    ComPtr<IWICBitmapLock> lock;
    if (SUCCEEDED(bmp->Lock(&all, WICBitmapLockRead, &lock))) {
      UINT stride = 0, size = 0;
      BYTE *px = NULL;
      lock->GetStride(&stride);
      lock->GetDataPointer(&size, &px);
      for (UINT y = 0; y < H && solid; y++)
        for (UINT x = 0; x < W; x++)
          if (px[y * stride + x * 4 + 3] != 255) {
            solid = false;
            break;
          }
      for (size_t i = 0; i < blocks.size(); i++) {
        const Block &b = blocks[i];
        double pad = std::max(2.0, b.lh * H * 0.25);
        std::vector<int> r, g, bl;
        auto take = [&](int x, int y) {
          if (x < 0 || y < 0 || x >= (int)W || y >= (int)H) return;
          const BYTE *p = px + (size_t)y * stride + (size_t)x * 4;
          if (p[3] < 128) return;
          bl.push_back(std::min(255, p[0] * 255 / p[3]));
          g.push_back(std::min(255, p[1] * 255 / p[3]));
          r.push_back(std::min(255, p[2] * 255 / p[3]));
        };
        if (fabs(b.angle) <= 0.25) {
          int x0 = std::max(0, (int)(b.x * W - pad)), y0 = std::max(0, (int)(b.y * H - pad));
          int x1 = std::min((int)W - 1, (int)((b.x + b.w) * W + pad)),
              y1 = std::min((int)H - 1, (int)((b.y + b.h) * H + pad));
          for (int x = x0; x <= x1; x += 2) take(x, y0), take(x, y1);
          for (int y = y0; y <= y1; y += 2) take(x0, y), take(x1, y);
        } else {
          double cx = (b.x + b.w * 0.5) * W, cy = (b.y + b.h * 0.5) * H;
          double hw = b.w * W * 0.5 + pad, hh = b.h * H * 0.5 + pad;
          double rad = b.angle * M_PI / 180.0;
          double ca = cos(rad), sa = sin(rad);
          auto take_rot = [&](double lx, double ly) {
            int rx = (int)llround(cx + lx * ca - ly * sa);
            int ry = (int)llround(cy + lx * sa + ly * ca);
            take(rx, ry);
          };
          for (double lx = -hw; lx <= hw; lx += 2.0) take_rot(lx, -hh), take_rot(lx, hh);
          for (double ly = -hh; ly <= hh; ly += 2.0) take_rot(-hw, ly), take_rot(hw, ly);
        }
        if (!r.empty())
          bgs[i] = ((uint32_t)channel_median(r) << 16) | ((uint32_t)channel_median(g) << 8) | (uint32_t)channel_median(bl);
        else
          bgs[i] = 0xFFFFFFu;
      }
    }
  }

  ComPtr<ID2D1Factory> d2;
  ComPtr<IDWriteFactory> dw;
  ComPtr<ID2D1RenderTarget> rt;
  D2D1_RENDER_TARGET_PROPERTIES props = {D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                         {DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96.0f, 96.0f,
                                         D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT};
  if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), NULL, (void **)d2.GetAddressOf())) ||
      FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown **)dw.GetAddressOf())) ||
      FAILED(d2->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) {
    tell_failed(job->id, "draw");
    return;
  }
  rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  const wchar_t *family = job->zh ? L"Microsoft YaHei UI" : L"Segoe UI";
  const wchar_t *locale = job->zh ? L"zh-cn" : L"en-us";
  auto layout_at = [&](const std::wstring &t, float size, float w, float h, ComPtr<IDWriteTextLayout> &out) -> bool {
    ComPtr<IDWriteTextFormat> f;
    if (FAILED(dw->CreateTextFormat(family, NULL, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL,
                                    DWRITE_FONT_STRETCH_NORMAL, size, locale, &f)))
      return false;
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    f->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, size * 1.3f, size * 1.02f);
    out.Reset();
    return SUCCEEDED(dw->CreateTextLayout(t.data(), (UINT32)t.size(), f.Get(), w, h, &out));
  };

  std::string words;
  int line_n = 0;
  rt->BeginDraw();
  for (size_t bi = 0; bi < blocks.size(); bi++) {
    const Block &b = blocks[bi];
    if (b.text.empty()) continue;
    bool rotated = fabs(b.angle) > 0.25;
    double rad = rotated ? b.angle * M_PI / 180.0 : 0.0;
    double ca = rotated ? cos(rad) : 1.0;
    double sa = rotated ? sin(rad) : 0.0;
    float piv_x = (float)((b.x + b.w * 0.5) * W);
    float piv_y = (float)((b.y + b.h * 0.5) * H);
    float pad = (float)std::min(std::max(b.lh * H * 0.12, 1.0), 6.0);
    float x = rotated ? (float)(b.x * W - pad) : (float)std::max(0.0, b.x * W - pad);
    float y = rotated ? (float)(b.y * H - pad) : (float)std::max(0.0, b.y * H - pad);
    float w = rotated ? (float)(b.w * W + pad * 2.0) : (float)std::min((double)W - x, b.w * W + pad * 2.0);
    float h = (float)(b.h * H + pad * 2.0);
    auto pad_of = [&](const Block &o) { return (float)std::min(std::max(o.lh * H * 0.12, 1.0), 6.0); };
    auto local_other = [&](const Block &o, float &ox0, float &oy0, float &ox1, float &oy1) {
      float op = pad_of(o);
      if (!rotated) {
        ox0 = (float)(o.x * W) - op;
        oy0 = (float)(o.y * H) - op;
        ox1 = (float)((o.x + o.w) * W) + op;
        oy1 = (float)((o.y + o.h) * H) + op;
      } else {
        double ocx = (o.x + o.w * 0.5) * W - piv_x;
        double ocy = (o.y + o.h * 0.5) * H - piv_y;
        double lcx = piv_x + ocx * ca + ocy * sa;
        double lcy = piv_y - ocx * sa + ocy * ca;
        double ohw = o.w * W * 0.5 + op;
        double ohh = o.h * H * 0.5 + op;
        ox0 = (float)(lcx - ohw);
        oy0 = (float)(lcy - ohh);
        ox1 = (float)(lcx + ohw);
        oy1 = (float)(lcy + ohh);
      }
    };
    float most_w = rotated ? std::max(w, (float)(w * 1.4)) : (float)W - x - 1.0f;
    for (size_t j = 0; j < blocks.size(); j++) {
      if (j == bi) continue;
      const Block &o = blocks[j];
      if (rotated && fabs(o.angle - b.angle) > 8.0) continue;
      float ox0, oy0, ox1, oy1;
      local_other(o, ox0, oy0, ox1, oy1);
      if (oy1 > y && oy0 < y + h && ox0 >= x + w * 0.5f) most_w = std::min(most_w, ox0 - x - 2.0f);
    }
    most_w = std::max(most_w, w);
    auto room_for = [&](float width) {
      float room = rotated ? std::max(h, (float)(h * 1.6)) : (float)H - y;
      for (size_t j = 0; j < blocks.size(); j++) {
        if (j == bi) continue;
        const Block &o = blocks[j];
        if (rotated && fabs(o.angle - b.angle) > 8.0) continue;
        float ox0, oy0, ox1, oy1;
        local_other(o, ox0, oy0, ox1, oy1);
        if (oy0 > y + 1.0f && ox1 > x && ox0 < x + width) room = std::min(room, oy0 - y - 1.0f);
      }
      return std::max(room, h);
    };
    float s0 = (float)std::min(std::max(b.lh * H, 7.0), 160.0);
    float size = s0;
    ComPtr<IDWriteTextLayout> lay;
    DWRITE_TEXT_METRICS m = {};
    bool fit = false;
    if (!b.draw) {
      fit = layout_at(b.text, size, w + size, 100000.0f, lay);
      if (fit) lay->GetMetrics(&m);
    } else {
      for (float s = s0; s >= std::max(7.0f, s0 * 0.8f); s -= std::max(0.5f, s0 * 0.04f)) {
        if (!layout_at(b.text, s, w, 100000.0f, lay)) break;
        lay->GetMetrics(&m);
        size = s;
        if (m.height <= h + 1.0f) {
          fit = true;
          break;
        }
      }
      if (!fit && lay) {
        float least = std::max(7.0f, s0 * 0.8f);
        float room = room_for(most_w);
        for (float s = least; s >= std::max(7.0f, s0 * 0.6f); s -= std::max(0.5f, s0 * 0.04f)) {
          if (!layout_at(b.text, s, most_w, 100000.0f, lay)) break;
          lay->GetMetrics(&m);
          size = s;
          if (m.height <= room + 1.0f) break;
        }
        w = std::max(w, std::min(most_w, m.widthIncludingTrailingWhitespace + 4.0f));
        if (!layout_at(b.text, size, w, 100000.0f, lay) || !lay) continue;
        lay->GetMetrics(&m);
        h = std::min(std::max(h, m.height + 2.0f), room_for(w));
      }
    }
    if (!lay) continue;
    float ty = y + std::max(0.0f, (h - m.height) / 2.0f);
    if (b.draw) {
      uint32_t c = bgs[bi];
      float r = ((c >> 16) & 255) / 255.0f, g = ((c >> 8) & 255) / 255.0f, bl = (c & 255) / 255.0f;
      float lum = 0.299f * r + 0.587f * g + 0.114f * bl;
      ComPtr<ID2D1SolidColorBrush> ground, ink;
      rt->CreateSolidColorBrush(D2D1::ColorF(r, g, bl, 1.0f), &ground);
      rt->CreateSolidColorBrush(lum > 0.55f ? D2D1::ColorF(0.08f, 0.08f, 0.08f, 1.0f) : D2D1::ColorF(0.96f, 0.96f, 0.96f, 1.0f), &ink);
      if (!ground || !ink) continue;
      if (rotated) rt->SetTransform(D2D1::Matrix3x2F::Rotation((float)b.angle, D2D1::Point2F(piv_x, piv_y)));
      D2D1_RECT_F box = {x, y, x + w, y + h};
      float rad_r = std::min(4.0f, size * 0.25f);
      rt->FillRoundedRectangle(D2D1::RoundedRect(box, rad_r, rad_r), ground.Get());
      rt->PushAxisAlignedClip(box, D2D1_ANTIALIAS_MODE_ALIASED);
      rt->DrawTextLayout(D2D1::Point2F(x + 1.0f, ty), lay.Get(), ink.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
      rt->PopAxisAlignedClip();
      if (rotated) rt->SetTransform(D2D1::Matrix3x2F::Identity());
    }
    const std::wstring &t = b.text;
    size_t i = 0;
    float last_top = -1.0f;
    bool sp = false;
    while (i < t.size()) {
      if (blank(t[i])) {
        sp = true;
        i++;
        continue;
      }
      size_t j = i + (IS_HIGH_SURROGATE(t[i]) && i + 1 < t.size() ? 2 : 1);
      if (!unspaced(t[i]))
        while (j < t.size() && !blank(t[j]) && !unspaced(t[j])) j++;
      DWRITE_HIT_TEST_METRICS hm[16];
      UINT32 got = 0;
      HRESULT hr_hit = lay->HitTestTextRange((UINT32)i, (UINT32)(j - i), x + 1.0f, ty, hm, 16, &got);
      if (hr_hit == E_NOT_SUFFICIENT_BUFFER) got = 16, hr_hit = S_OK;
      if (got > 16) got = 16;
      if (SUCCEEDED(hr_hit) && got > 0) {
        if (last_top >= 0.0f && hm[0].top > last_top + 0.5f) line_n++;
        last_top = hm[0].top;
        float ww = 0.0f;
        for (UINT32 k = 0; k < got; k++)
          if (hm[k].top == hm[0].top) ww += hm[k].width;
        if (hm[0].top + hm[0].height <= y + h + 1.0f) {
          double nx, ny, nw, nh;
          if (!rotated) {
            nx = clamp01(hm[0].left / (double)W);
            ny = clamp01(hm[0].top / (double)H);
            nw = clamp01(ww / (double)W);
            nh = clamp01(hm[0].height / (double)H);
          } else {
            double lx = hm[0].left + ww * 0.5 - piv_x;
            double ly = hm[0].top + hm[0].height * 0.5 - piv_y;
            double wx = piv_x + lx * ca - ly * sa;
            double wy = piv_y + lx * sa + ly * ca;
            nx = clamp01((wx - ww * 0.5) / (double)W);
            ny = clamp01((wy - hm[0].height * 0.5) / (double)H);
            nw = clamp01(ww / (double)W);
            nh = clamp01(hm[0].height / (double)H);
          }
          if (nx + nw > 1.0) nw = 1.0 - nx;
          if (ny + nh > 1.0) nh = 1.0 - ny;
          char row[192];
          int n = snprintf(row, sizeof row, "%d\t%d\t%d\t%.5f\t%.5f\t%.5f\t%.5f\t%.2f\t", line_n, (int)bi, sp ? 1 : 0,
                           nx, ny, nw, nh, rotated ? b.angle : 0.0);
          if (n > 0) words.append(row, ps_print_len(n, sizeof row));
          words += narrow(t.data() + i, (int)(j - i));
          words.push_back('\n');
        }
      }
      sp = false;
      i = j;
    }
    line_n++;
  }
  HRESULT hr = rt->EndDraw();
  rt.Reset();
  if (FAILED(hr)) {
    tell_failed(job->id, "draw");
    return;
  }

  std::vector<uint8_t> out;
  {
    ComPtr<IStream> mem;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fe;
    if (SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &mem)) &&
        SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc)) &&
        SUCCEEDED(enc->Initialize(mem.Get(), WICBitmapEncoderNoCache)) &&
        SUCCEEDED(enc->CreateNewFrame(&fe, NULL)) && SUCCEEDED(fe->Initialize(NULL)) &&
        SUCCEEDED(fe->SetSize(W, H))) {
      WICPixelFormatGUID want = solid ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA;
      WICPixelFormatGUID pf = want;
      fe->SetPixelFormat(&pf);
      ComPtr<IWICBitmapSource> conv_out;
      if (SUCCEEDED(WICConvertBitmapSource(pf, bmp.Get(), &conv_out)) &&
          SUCCEEDED(fe->WriteSource(conv_out.Get(), NULL)) && SUCCEEDED(fe->Commit()) && SUCCEEDED(enc->Commit())) {
        HGLOBAL hg = NULL;
        if (SUCCEEDED(GetHGlobalFromStream(mem.Get(), &hg))) {
          STATSTG st = {};
          mem->Stat(&st, STATFLAG_NONAME);
          void *pp = GlobalLock(hg);
          if (pp) {
            out.assign((uint8_t *)pp, (uint8_t *)pp + (size_t)st.cbSize.QuadPart);
            GlobalUnlock(hg);
          }
        }
      }
    }
  }
  if (out.empty()) {
    tell_failed(job->id, "encode");
    return;
  }
  char json[128];
  int n = snprintf(json, sizeof json, "{\"do\":\"tr-words\",\"id\":%d,\"fmt\":\"v2\"}", job->id);
  mb_post("ps", json, ps_print_len(n, sizeof json), (const uint8_t *)words.data(), words.size());
  n = snprintf(json, sizeof json, "{\"do\":\"tr-pic\",\"id\":%d,\"ok\":1,\"w\":%u,\"h\":%u}", job->id, W, H);
  mb_post("ps", json, ps_print_len(n, sizeof json), out.data(), out.size());
}

static DWORD WINAPI tr_thread(LPVOID arg) {
  TrJob *job = (TrJob *)arg;
  HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  tr_run(job);
  if (SUCCEEDED(co)) CoUninitialize();
  delete job;
  return 0;
}

extern "C" int32_t ps_tr_render(int32_t id, const uint8_t *pic, int64_t pic_len, const uint8_t *spec, int64_t spec_len,
                                int32_t zh) {
  if (!pic || pic_len <= 0 || pic_len > 0x7FFFFFFF) return 0;
  TrJob *job = new TrJob();
  job->id = id;
  job->zh = zh;
  job->pic.assign(pic, pic + (size_t)pic_len);
  if (spec && spec_len > 0) job->spec.assign((const char *)spec, (size_t)spec_len);
  HANDLE t = CreateThread(NULL, 0, tr_thread, job, 0, NULL);
  if (!t) {
    delete job;
    return 0;
  }
  CloseHandle(t);
  return 1;
}
