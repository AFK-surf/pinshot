#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "gif_writer.h"
#include "rec_audio_mix.h"
#include "mp4_mux_track.h"
#include <pion_rt.h>
#include "rec_math.h"
#include "rec_click_fx.h"
#include "av1_obu.h"
#include "test_mode.h"
#include <windows.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <shlobj.h>
#include <dwmapi.h>
#include "hdr_win.h"
#include <d3d11_1.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <icodecapi.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <propsys.h>
#include <mmreg.h>
#include <mmsystem.h>
#include <roapi.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>
#include <windows.foundation.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <algorithm>
#include <string>
#include <vector>
#include <memory>

#include "ps_buf.h"
#include "nvenc_win.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "runtimeobject.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "advapi32.lib")

static const PROPERTYKEY PS_PKEY_Device_FriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x11
#endif

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HStringReference;
namespace WGC = ABI::Windows::Graphics::Capture;
namespace WD3D = ABI::Windows::Graphics::DirectX::Direct3D11;
using ABI::Windows::Foundation::ITypedEventHandler;

// Windows 11 24H2+ IGraphicsCaptureSession5 (SDK 10.0.26100+): default MinUpdateInterval is 16ms (~60Hz),
// which silently throttles WGC monitor capture to 60fps on 120/240Hz displays unless explicitly lowered.
MIDL_INTERFACE("67c0ea62-1f85-5061-925a-239be0ac09cb")
IPsGraphicsCaptureSession5 : public IInspectable {
public:
  virtual HRESULT STDMETHODCALLTYPE get_MinUpdateInterval(ABI::Windows::Foundation::TimeSpan *value) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_MinUpdateInterval(ABI::Windows::Foundation::TimeSpan value) = 0;
};

extern "C" void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen);
extern "C" void *mb_app_hwnd_of(int wid);
extern "C" int ps_wgc_mon_hdr(HMONITOR mon, float *white);
extern "C" int ps_wgc_borderless_ok(void);
extern "C" void ps_log(const uint8_t *line, int64_t line_len);

static void rec_log(const char *msg) {
  if (msg && msg[0]) ps_log((const uint8_t *)msg, (int64_t)strlen(msg));
}

void rec_draw_open(int x, int y, int w, int h);
void rec_draw_set_recording(int on, int cursor);
void rec_draw_close(void);
int rec_draw_sample_clicks(int64_t now_qpc, int64_t qpc_freq, RecClickEvent out[REC_CLICK_MAX]);

static uint8_t *rec_bytes_of(const void *p, size_t n) {
  return ps_buf_from_bytes(p, n);
}

static std::wstring utf8_to_wide(const char *s, int len) {
  if (!s || len <= 0) return L"";
  int n = MultiByteToWideChar(CP_UTF8, 0, s, len, NULL, 0);
  if (n <= 0) return L"";
  std::wstring out((size_t)n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s, len, &out[0], n);
  while (!out.empty() && out.back() == L'\0') out.pop_back();
  return out;
}

static std::string wide_to_utf8(const std::wstring &w) {
  if (w.empty()) return "";
  int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), NULL, 0, NULL, NULL);
  if (n <= 0) return "";
  std::string out((size_t)n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &out[0], n, NULL, NULL);
  return out;
}

static std::string json_escape(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 16);
  for (unsigned char c : s) {
    if (c == '\\') out += "\\\\";
    else if (c == '"') out += "\\\"";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else if (c >= 0x20) out.push_back((char)c);
  }
  return out;
}

static void rec_make_dirs(const std::wstring &path) {
  size_t pos = path.find_last_of(L"\\/");
  if (pos == std::wstring::npos || pos == 0) return;
  std::wstring dir = path.substr(0, pos);
  SHCreateDirectoryExW(NULL, dir.c_str(), NULL);
}

static uint64_t file_size_of(const std::wstring &path) {
  WIN32_FILE_ATTRIBUTE_DATA fad = {};
  if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
    return ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
  }
  return 0;
}

static void rec_post_ex(const char *state, int64_t ms, int frames, uint64_t bytes, uint64_t orig_bytes, int pct,
                        int has_audio, const char *codec, const std::wstring &path, const char *err,
                        int mic_had_sound, int64_t mic_lost_ms) {
  std::string p_esc = json_escape(wide_to_utf8(path));
  std::string e_esc = err ? json_escape(err) : "";
  std::string c_esc = codec ? json_escape(codec) : "";
  char buf[1800];
  int n = snprintf(buf, sizeof buf,
                   "{\"do\":\"rec\",\"state\":\"%s\",\"ms\":%lld,\"frames\":%d,\"bytes\":%llu,"
                   "\"orig\":%llu,\"pct\":%d,\"audio\":%d,\"codec\":\"%s\",\"path\":\"%s\",\"err\":\"%s\","
                   "\"mic_had_sound\":%d,\"mic_lost_ms\":%lld}",
                   state, (long long)ms, frames, (unsigned long long)bytes, (unsigned long long)orig_bytes,
                   pct, has_audio, c_esc.c_str(), p_esc.c_str(), e_esc.c_str(),
                   mic_had_sound, (long long)mic_lost_ms);
  if (n > 0) {
    size_t len = (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1;
    mb_post("ps", buf, len, NULL, 0);
  }
}

static void rec_post(const char *state, int64_t ms, int frames, uint64_t bytes, uint64_t orig_bytes, int pct,
                     int has_audio, const char *codec, const std::wstring &path, const char *err) {
  rec_post_ex(state, ms, frames, bytes, orig_bytes, pct, has_audio, codec, path, err, 1, -1);
}

static void rec_post_mic_level(double level, int status) {
  char buf[128];
  int n = snprintf(buf, sizeof buf, "{\"do\":\"rec-mic\",\"level\":%.4f,\"status\":%d}", level, status);
  if (n > 0) {
    size_t len = (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1;
    mb_post("ps", buf, len, NULL, 0);
  }
}

extern "C" void ps_update_region_frame(HWND hwnd, int rx, int ry, int rw, int rh, COLORREF color, int dashed, int handles);
extern "C" int ps_hwnd_hit_solid(HWND h, int sx, int sy);

static struct {
  int prepared;
  int x, y, w, h;
  HMONITOR mon;
  int mx, my, mw, mh;
  HWND frame;
  std::vector<HWND> ui_hwnds;
  COLORREF frame_color;
  int frame_dashed;
  int frame_interactive;
  int drag_mode;
  int drag_hx, drag_hy;
  int drag_sx, drag_sy;
  int drag_rx, drag_ry, drag_rw, drag_rh;
  int aspect_w, aspect_h;

  HANDLE rec_thread;
  HANDLE exp_thread;
  HANDLE wake_ev;          // made once, never closed: a worker of a session ended may still wait on it
  SRWLOCK lock;
  LONG session;
  volatile LONG stop_req;
  volatile LONG pause_req;
  volatile LONG running;
  volatile LONG exporting;
  volatile LONG exp_gen;

  int fps;
  int cursor;
  int want_audio;
  int want_mic;
  std::wstring mic_id;

  std::wstring master_path;
  std::wstring master_mic_path;
  uint64_t master_bytes;
  int64_t master_ms;
  int master_w, master_h, master_fps, master_audio;
  std::string master_codec;
  std::vector<uint8_t> preview_bmp;

} R;

static const GUID PS_MFVideoFormat_AV1 = {
    0x31305641, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

static void build_preview_bmp(const uint8_t *px, int w, int h, int pitch, bool is_bgra, std::vector<uint8_t> &out) {
  out.clear();
  if (!px || w <= 0 || h <= 0 || pitch < w * 4) return;
  const int pw = 352, ph = 368;
  double src_asp = (double)w / (double)h;
  double dst_asp = (double)pw / (double)ph;
  int cx0 = 0, cy0 = 0, cw = w, ch = h;
  if (src_asp > dst_asp) {
    cw = std::max(1, std::min(w, (int)(h * dst_asp + 0.5)));
    cx0 = (w - cw) / 2;
  } else {
    ch = std::max(1, std::min(h, (int)(w / dst_asp + 0.5)));
    cy0 = (h - ch) / 2;
  }
  size_t pix_bytes = (size_t)pw * (size_t)ph * 4;
  out.resize(54 + pix_bytes, 0);
  uint8_t *hdr = out.data();
  rec_bmp_header(hdr, pw, ph);
  uint8_t *dst = hdr + 54;
  int bo = is_bgra ? 0 : 2, go = 1, ro = is_bgra ? 2 : 0;
  for (int y = 0; y < ph; y++) {
    double t = (double)y / (double)(ph - 1);
    double scrim = 0.0;
    if (t < 0.22) {
      scrim = 0.06 * (1.0 - t / 0.22);
    } else if (t > 0.42) {
      double u = (t - 0.42) / 0.58;
      scrim = 0.88 * u * u * (1.45 - 0.45 * u);
    }
    double keep = 1.0 - scrim;
    double add_b = 17.0 * scrim, add_g = 13.0 * scrim, add_r = 12.0 * scrim;
    int y0 = cy0 + y * ch / ph;
    int y1 = cy0 + (y + 1) * ch / ph;
    if (y1 <= y0) y1 = y0 + 1;
    if (y1 > h) y1 = h;
    uint8_t *d = dst + (size_t)y * (size_t)pw * 4;
    for (int x = 0; x < pw; x++) {
      int x0 = cx0 + x * cw / pw;
      int x1 = cx0 + (x + 1) * cw / pw;
      if (x1 <= x0) x1 = x0 + 1;
      if (x1 > w) x1 = w;
      uint32_t sb = 0, sg = 0, sr = 0, cnt = 0;
      for (int yy = y0; yy < y1; yy++) {
        const uint8_t *s = px + (size_t)yy * (size_t)pitch;
        for (int xx = x0; xx < x1; xx++) {
          sb += s[xx * 4 + bo];
          sg += s[xx * 4 + go];
          sr += s[xx * 4 + ro];
          cnt++;
        }
      }
      double b = (double)sb / (double)cnt;
      double g = (double)sg / (double)cnt;
      double r = (double)sr / (double)cnt;
      d[x * 4 + 0] = (uint8_t)(b * keep + add_b + 0.5);
      d[x * 4 + 1] = (uint8_t)(g * keep + add_g + 0.5);
      d[x * 4 + 2] = (uint8_t)(r * keep + add_r + 0.5);
      d[x * 4 + 3] = 255;
    }
  }
}

static void rec_exclude_hwnd(HWND h) {
  if (!getenv("PINSHOT_REC_SHOW")) SetWindowDisplayAffinity(h, WDA_EXCLUDEFROMCAPTURE);
}

static int rec_frame_hit(HWND h, int sx, int sy, int *out_hx, int *out_hy) {
  UINT dpi = GetDpiForWindow(h);
  if (dpi < 96) dpi = 96;
  int reach = (int)roundf(11.0f * (float)dpi / 96.0f);
  int corner = (int)roundf(20.0f * (float)dpi / 96.0f);
  if (reach < 9) reach = 9;
  if (corner < 18) corner = 18;
  int x0 = R.x, y0 = R.y, x1 = R.x + R.w, y1 = R.y + R.h;
  if (sx < x0 - reach || sx > x1 + reach || sy < y0 - reach || sy > y1 + reach) return 0;
  if (sx > x0 + reach && sx < x1 - reach && sy > y0 + reach && sy < y1 - reach) {
    *out_hx = 0;
    *out_hy = 0;
    return 2;
  }
  int hx = 0, hy = 0;
  if (abs(sx - x0) <= reach) hx = -1;
  else if (abs(sx - x1) <= reach) hx = 1;
  if (abs(sy - y0) <= reach) hy = -1;
  else if (abs(sy - y1) <= reach) hy = 1;
  if (hx != 0 && hy == 0) {
    if (sy <= y0 + corner) hy = -1;
    else if (sy >= y1 - corner) hy = 1;
  } else if (hy != 0 && hx == 0) {
    if (sx <= x0 + corner) hx = -1;
    else if (sx >= x1 - corner) hx = 1;
  }
  if (hx == 0 && hy == 0) return 0;
  *out_hx = hx;
  *out_hy = hy;
  return 1;
}

static LPCTSTR rec_frame_cursor_for(int mode, int hx, int hy) {
  if (mode == 2) return IDC_SIZEALL;
  if (hx == 0 && hy != 0) return IDC_SIZENS;
  if (hy == 0 && hx != 0) return IDC_SIZEWE;
  if ((hx < 0 && hy < 0) || (hx > 0 && hy > 0)) return IDC_SIZENWSE;
  return IDC_SIZENESW;
}

static void rec_post_rect(void) {
  char buf[96];
  int n = snprintf(buf, sizeof buf, "{\"do\":\"rec-rect\",\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d}", R.x, R.y, R.w, R.h);
  if (n > 0) mb_post("ps", buf, ps_print_len(n, sizeof buf), NULL, 0);
}

static bool rec_is_ui_hwnd(HWND h) {
  for (HWND u : R.ui_hwnds) {
    if (u == h) return true;
  }
  return false;
}

static HWND rec_lowest_ui_hwnd(bool *frame_above) {
  if (frame_above) *frame_above = false;
  if (R.ui_hwnds.empty()) return NULL;
  R.ui_hwnds.erase(
      std::remove_if(R.ui_hwnds.begin(), R.ui_hwnds.end(), [](HWND u) { return !u || !IsWindow(u); }),
      R.ui_hwnds.end());
  if (R.ui_hwnds.empty()) return NULL;
  HWND lowest = NULL;
  bool seen_frame = false;
  for (HWND w = GetTopWindow(NULL); w; w = GetWindow(w, GW_HWNDNEXT)) {
    LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
    if (!(ex & WS_EX_TOPMOST)) break;
    if (w == R.frame) {
      seen_frame = true;
      continue;
    }
    if (rec_is_ui_hwnd(w) && IsWindowVisible(w)) {
      lowest = w;
      if (seen_frame && frame_above) *frame_above = true;
    }
  }
  return lowest;
}

static void rec_frame_keep_below(void) {
  if (!R.frame || !IsWindow(R.frame)) return;
  bool above = false;
  HWND below = rec_lowest_ui_hwnd(&above);
  if (below && above) {
    SetWindowPos(R.frame, below, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
}

static bool rec_point_over_ui(int sx, int sy) {
  bool hit = false;
  for (size_t i = 0; i < R.ui_hwnds.size(); ) {
    HWND u = R.ui_hwnds[i];
    if (!u || !IsWindow(u)) {
      R.ui_hwnds.erase(R.ui_hwnds.begin() + (ptrdiff_t)i);
      continue;
    }
    if (ps_hwnd_hit_solid(u, sx, sy)) {
      hit = true;
    }
    i++;
  }
  return hit;
}

static LRESULT CALLBACK rec_frame_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_MOUSEACTIVATE) {
    return MA_NOACTIVATE;
  }
  if (msg == WM_WINDOWPOSCHANGING) {
    WINDOWPOS *pos = (WINDOWPOS *)lp;
    if (pos && !(pos->flags & (SWP_NOZORDER | SWP_HIDEWINDOW))) {
      HWND below = rec_lowest_ui_hwnd(NULL);
      if (below && pos->hwndInsertAfter != HWND_BOTTOM && pos->hwndInsertAfter != HWND_NOTOPMOST) {
        pos->hwndInsertAfter = below;
      }
    }
    return 0;
  }
  if (msg == WM_NCHITTEST) {
    if (!R.frame_interactive) return HTTRANSPARENT;
    int sx = (int)(short)LOWORD(lp), sy = (int)(short)HIWORD(lp);
    if (rec_point_over_ui(sx, sy)) return HTTRANSPARENT;
    int hx = 0, hy = 0;
    return rec_frame_hit(h, sx, sy, &hx, &hy) ? HTCLIENT : HTTRANSPARENT;
  }
  if (msg == WM_SETCURSOR && R.frame_interactive && LOWORD(lp) == HTCLIENT) {
    int mode = R.drag_mode, hx = R.drag_hx, hy = R.drag_hy;
    if (mode == 0) {
      POINT pt;
      if (GetCursorPos(&pt)) {
        if (rec_point_over_ui(pt.x, pt.y)) return FALSE;
        mode = rec_frame_hit(h, pt.x, pt.y, &hx, &hy);
      }
    }
    if (mode != 0) {
      SetCursor(LoadCursor(NULL, rec_frame_cursor_for(mode, hx, hy)));
      return TRUE;
    }
  }
  if (msg == WM_LBUTTONDOWN && R.frame_interactive) {
    POINT pt;
    if (GetCursorPos(&pt)) {
      if (rec_point_over_ui(pt.x, pt.y)) return 0;
      int hx = 0, hy = 0;
      int mode = rec_frame_hit(h, pt.x, pt.y, &hx, &hy);
      if (mode != 0) {
        rec_frame_keep_below();
        R.drag_mode = mode;
        R.drag_hx = hx;
        R.drag_hy = hy;
        R.drag_sx = pt.x;
        R.drag_sy = pt.y;
        R.drag_rx = R.x;
        R.drag_ry = R.y;
        R.drag_rw = R.w;
        R.drag_rh = R.h;
        SetCapture(h);
        SetCursor(LoadCursor(NULL, rec_frame_cursor_for(mode, hx, hy)));
        return 0;
      }
    }
  }
  if (msg == WM_MOUSEMOVE && R.drag_mode != 0) {
    POINT pt;
    if (GetCursorPos(&pt)) {
      int dx = pt.x - R.drag_sx;
      int dy = pt.y - R.drag_sy;
      int min_sz = 64;
      int ml = R.mx, mt = R.my, mr = R.mx + R.mw, mb = R.my + R.mh;
      if (R.drag_mode == 2) {
        int nx = std::max(ml, std::min(mr - R.drag_rw, R.drag_rx + dx));
        int ny = std::max(mt, std::min(mb - R.drag_rh, R.drag_ry + dy));
        if (nx != R.x || ny != R.y) {
          R.x = nx;
          R.y = ny;
          ps_update_region_frame(h, R.x, R.y, R.w, R.h, R.frame_color, 0, 1);
          rec_post_rect();
        }
        return 0;
      }
      int arw = R.aspect_w, arh = R.aspect_h;
      if ((arw <= 0 || arh <= 0) && (GetKeyState(VK_SHIFT) & 0x8000) != 0 && R.drag_rw > 0 && R.drag_rh > 0) {
        arw = R.drag_rw;
        arh = R.drag_rh;
      }
      int nx = R.x, ny = R.y, nw = R.w, nh = R.h;
      bool ok = false;
      if (arw > 0 && arh > 0) {
        ok = rec_resize_aspect(R.drag_hx, R.drag_hy, R.drag_rx, R.drag_ry, R.drag_rw, R.drag_rh, dx, dy, arw, arh,
                               ml, mt, mr, mb, min_sz, &nx, &ny, &nw, &nh);
      } else {
        int x0 = R.drag_rx, y0 = R.drag_ry;
        int x1 = R.drag_rx + R.drag_rw, y1 = R.drag_ry + R.drag_rh;
        if (R.drag_hx < 0) {
          x0 = std::max(ml, std::min(x1 - min_sz, x0 + dx));
        } else if (R.drag_hx > 0) {
          x1 = std::min(mr, std::max(x0 + min_sz, x1 + dx));
        }
        if (R.drag_hy < 0) {
          y0 = std::max(mt, std::min(y1 - min_sz, y0 + dy));
        } else if (R.drag_hy > 0) {
          y1 = std::min(mb, std::max(y0 + min_sz, y1 + dy));
        }
        nw = (x1 - x0) & ~1;
        nh = (y1 - y0) & ~1;
        if (nw < min_sz) nw = min_sz;
        if (nh < min_sz) nh = min_sz;
        nx = R.drag_hx < 0 ? (x1 - nw) : x0;
        ny = R.drag_hy < 0 ? (y1 - nh) : y0;
        if (nx < ml) nx = ml;
        if (ny < mt) ny = mt;
        if (nx + nw > mr) nw = (mr - nx) & ~1;
        if (ny + nh > mb) nh = (mb - ny) & ~1;
        ok = nw >= min_sz && nh >= min_sz;
      }
      if (ok && (nx != R.x || ny != R.y || nw != R.w || nh != R.h)) {
        R.x = nx;
        R.y = ny;
        R.w = nw;
        R.h = nh;
        ps_update_region_frame(h, R.x, R.y, R.w, R.h, R.frame_color, 0, 1);
        rec_post_rect();
      }
    }
    return 0;
  }
  if ((msg == WM_LBUTTONUP || msg == WM_CAPTURECHANGED) && R.drag_mode != 0) {
    R.drag_mode = 0;
    R.drag_hx = 0;
    R.drag_hy = 0;
    if (msg == WM_LBUTTONUP && GetCapture() == h) ReleaseCapture();
    rec_draw_open(R.x, R.y, R.w, R.h);
    rec_post_rect();
    return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

static void rec_frame_show(COLORREF color, int dashed, int interactive) {
  const char *cl = getenv("PINSHOT_TEST_CLOAKED");
  if (cl && cl[0]) return;
  static int registered = 0;
  if (!registered) {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = rec_frame_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"PinShot.RecFrame";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassExW(&wc);
    registered = 1;
  }
  R.frame_color = color;
  R.frame_dashed = dashed;
  R.frame_interactive = interactive ? 1 : 0;
  if (!interactive) {
    R.drag_mode = 0;
    R.drag_hx = 0;
    R.drag_hy = 0;
  }
  DWORD ex = WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | (interactive ? 0 : WS_EX_TRANSPARENT);
  if (!R.frame) {
    R.frame = CreateWindowExW(ex, L"PinShot.RecFrame", L"", WS_POPUP, R.x, R.y, 16, 16, NULL, NULL, GetModuleHandleW(NULL), NULL);
    if (!R.frame) return;
    BOOL no_trans = TRUE;
    DwmSetWindowAttribute(R.frame, DWMWA_TRANSITIONS_FORCEDISABLED, &no_trans, sizeof no_trans);
    rec_exclude_hwnd(R.frame);
  } else {
    DWORD cur = (DWORD)GetWindowLongW(R.frame, GWL_EXSTYLE);
    if (((cur & WS_EX_TRANSPARENT) != 0) != (!interactive)) {
      SetWindowLongW(R.frame, GWL_EXSTYLE, (LONG)ex);
      SetWindowPos(R.frame, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
  }
  ps_update_region_frame(R.frame, R.x, R.y, R.w, R.h, color, dashed, interactive);
  ShowWindow(R.frame, SW_SHOWNOACTIVATE);
  rec_frame_keep_below();
}

static void rec_frame_hide(void) {
  if (R.frame) {
    BOOL on = TRUE;
    DwmSetWindowAttribute(R.frame, DWMWA_CLOAK, &on, sizeof on);
    ShowWindow(R.frame, SW_HIDE);
    DestroyWindow(R.frame);
    R.frame = NULL;
  }
}

static uint32_t read_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t read_be64(const uint8_t *p) {
  return ((uint64_t)read_be32(p) << 32) | (uint64_t)read_be32(p + 4);
}

static uint32_t fourcc(char a, char b, char c, char d) {
  return ((uint32_t)(uint8_t)a << 24) | ((uint32_t)(uint8_t)b << 16) | ((uint32_t)(uint8_t)c << 8) | (uint32_t)(uint8_t)d;
}

struct Mp4Box {
  uint64_t start;
  uint64_t payload;
  uint64_t end;
  uint32_t type;
};

static bool read_mp4_box(HANDLE hf, uint64_t off, uint64_t limit, Mp4Box &out) {
  if (off + 8 > limit) return false;
  LARGE_INTEGER li;
  li.QuadPart = (LONGLONG)off;
  uint8_t hdr[16] = {};
  DWORD got = 0;
  if (!SetFilePointerEx(hf, li, NULL, FILE_BEGIN) ||
      !ReadFile(hf, hdr, (DWORD)std::min<uint64_t>(16, limit - off), &got, NULL) || got < 8)
    return false;
  uint64_t sz = read_be32(hdr);
  uint32_t ty = read_be32(hdr + 4);
  uint64_t head = 8;
  if (sz == 1) {
    if (got < 16) return false;
    sz = read_be64(hdr + 8);
    head = 16;
  } else if (sz == 0) {
    sz = limit - off;
  }
  if (sz < head || off + sz > limit) return false;
  out.start = off;
  out.payload = off + head;
  out.end = off + sz;
  out.type = ty;
  return true;
}

static bool find_mp4_child(HANDLE hf, uint64_t from, uint64_t limit, uint32_t type, Mp4Box &out) {
  Mp4Box b;
  for (uint64_t off = from; read_mp4_box(hf, off, limit, b); off = b.end) {
    if (b.type == type) {
      out = b;
      return true;
    }
  }
  return false;
}

// Each HEVC track's sample entry 'hev1' renamed 'hvc1' in place (what QuickTime and browsers play): the boxes walked
// by their headers alone and the four bytes written where they are, never the movie box read or written whole.
static void patch_mp4_hev1_to_hvc1(const std::wstring &path) {
  HANDLE hf = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL, NULL);
  if (hf == INVALID_HANDLE_VALUE) return;
  LARGE_INTEGER fsz = {};
  Mp4Box moov;
  if (GetFileSizeEx(hf, &fsz) && fsz.QuadPart >= 16 &&
      find_mp4_child(hf, 0, (uint64_t)fsz.QuadPart, fourcc('m', 'o', 'o', 'v'), moov)) {
    Mp4Box trak;
    for (uint64_t off = moov.payload; read_mp4_box(hf, off, moov.end, trak); off = trak.end) {
      if (trak.type != fourcc('t', 'r', 'a', 'k')) continue;
      Mp4Box mdia, minf, stbl, stsd, entry;
      if (!find_mp4_child(hf, trak.payload, trak.end, fourcc('m', 'd', 'i', 'a'), mdia)) continue;
      if (!find_mp4_child(hf, mdia.payload, mdia.end, fourcc('m', 'i', 'n', 'f'), minf)) continue;
      if (!find_mp4_child(hf, minf.payload, minf.end, fourcc('s', 't', 'b', 'l'), stbl)) continue;
      if (!find_mp4_child(hf, stbl.payload, stbl.end, fourcc('s', 't', 's', 'd'), stsd)) continue;
      if (stsd.payload + 8 >= stsd.end) continue;
      if (!read_mp4_box(hf, stsd.payload + 8, stsd.end, entry)) continue;
      if (entry.type == fourcc('h', 'e', 'v', '1')) {
        LARGE_INTEGER at;
        at.QuadPart = (LONGLONG)(entry.start + 4);
        DWORD put = 0;
        if (SetFilePointerEx(hf, at, NULL, FILE_BEGIN)) WriteFile(hf, "hvc1", 4, &put, NULL);
      }
    }
  }
  CloseHandle(hf);
}

// NVIDIA's AV1 hardware MFT declares max_frame_width/height = 1920x1088 in its Sequence Header OBUs regardless of the
// actual frame size (coding each frame at its own size), and MF SinkWriter copies 1920x1088 into the MP4 'av01' sample
// entry while writing the real size into 'tkhd'. Players then compute a bogus non-square SAR (squishing/stretching the
// clip) or fail to decode/thumbnail it. Patch the 'av01' sample entry width/height and every Sequence Header OBU (in
// 'av1C' and each keyframe in 'mdat') in place to the real frame size without changing any bit lengths.
static bool mp4_read_at(HANDLE hf, uint64_t at, void *dst, DWORD n) {
  LARGE_INTEGER li;
  li.QuadPart = (LONGLONG)at;
  DWORD got = 0;
  return SetFilePointerEx(hf, li, NULL, FILE_BEGIN) && ReadFile(hf, dst, n, &got, NULL) && got == n;
}

static void mp4_write_at(HANDLE hf, uint64_t at, const void *src, DWORD n) {
  LARGE_INTEGER li;
  li.QuadPart = (LONGLONG)at;
  DWORD put = 0;
  if (SetFilePointerEx(hf, li, NULL, FILE_BEGIN)) WriteFile(hf, src, n, &put, NULL);
}

static bool patch_av1_seq_hdr_obu(uint8_t *b, size_t n, int w, int h) {
  size_t at = 0;
  auto f = [&](int bits) -> uint32_t {
    uint32_t v = 0;
    for (int i = 0; i < bits; i++, at++) {
      v = (v << 1) | (at < n * 8 ? ((b[at >> 3] >> (7 - (at & 7))) & 1u) : 0u);
    }
    return v;
  };
  f(3);
  f(1);
  if (f(1)) {
    f(5);
  } else {
    bool model = false;
    int delay_bits = 0;
    if (f(1)) {
      f(32);
      f(32);
      if (f(1)) {
        int zeros = 0;
        while (!f(1) && zeros < 32) zeros++;
        f(zeros);
      }
      model = f(1) != 0;
      if (model) {
        delay_bits = (int)f(5) + 1;
        f(32);
        f(5);
        f(5);
      }
    }
    bool display = f(1) != 0;
    int points = (int)f(5) + 1;
    for (int i = 0; i < points; i++) {
      f(12);
      if (f(5) > 7) f(1);
      if (model && f(1)) {
        f(delay_bits);
        f(delay_bits);
        f(1);
      }
      if (display && f(1)) f(4);
    }
  }
  int wb = (int)f(4) + 1;
  int hb = (int)f(4) + 1;
  if (at + (size_t)wb + (size_t)hb > n * 8) return false;
  uint32_t want_w = (uint32_t)(w - 1);
  uint32_t want_h = (uint32_t)(h - 1);
  if (want_w >= (1u << wb) || want_h >= (1u << hb)) return false;
  size_t pos_wh = at;
  uint32_t cur_w = f(wb);
  uint32_t cur_h = f(hb);
  if (cur_w == want_w && cur_h == want_h) return false;
  at = pos_wh;
  auto put = [&](int bits, uint32_t v) {
    for (int i = bits - 1; i >= 0; i--, at++) {
      uint8_t m = (uint8_t)(1u << (7 - (at & 7)));
      if ((v >> i) & 1u) b[at >> 3] |= m;
      else b[at >> 3] &= (uint8_t)~m;
    }
  };
  put(wb, want_w);
  put(hb, want_h);
  return true;
}

static void patch_av1_obus_in_place(HANDLE hf, uint64_t at, uint64_t n, int w, int h) {
  if (n == 0 || n > (64u << 20)) return;
  std::vector<uint8_t> buf((size_t)n);
  if (!mp4_read_at(hf, at, buf.data(), (DWORD)n)) return;
  bool changed = false;
  for (size_t p = 0; p < buf.size();) {
    int obu_type;
    size_t q, len;
    if (!av1_obu(buf.data(), buf.size(), p, obu_type, q, len)) break;
    if (obu_type == 1) changed |= patch_av1_seq_hdr_obu(buf.data() + q, len, w, h);
    p = q + len;
  }
  if (changed) mp4_write_at(hf, at, buf.data(), (DWORD)n);
}

static void patch_mp4_av1_size(const std::wstring &path, int w, int h) {
  if (w <= 0 || h <= 0 || w > 65535 || h > 65535) return;
  HANDLE hf = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL, NULL);
  if (hf == INVALID_HANDLE_VALUE) return;
  LARGE_INTEGER fsz = {};
  Mp4Box moov;
  if (GetFileSizeEx(hf, &fsz) && fsz.QuadPart >= 16 &&
      find_mp4_child(hf, 0, (uint64_t)fsz.QuadPart, fourcc('m', 'o', 'o', 'v'), moov)) {
    Mp4Box trak;
    for (uint64_t off = moov.payload; read_mp4_box(hf, off, moov.end, trak); off = trak.end) {
      if (trak.type != fourcc('t', 'r', 'a', 'k')) continue;
      Mp4Box mdia, minf, stbl, stsd, entry;
      if (!find_mp4_child(hf, trak.payload, trak.end, fourcc('m', 'd', 'i', 'a'), mdia)) continue;
      if (!find_mp4_child(hf, mdia.payload, mdia.end, fourcc('m', 'i', 'n', 'f'), minf)) continue;
      if (!find_mp4_child(hf, minf.payload, minf.end, fourcc('s', 't', 'b', 'l'), stbl)) continue;
      if (!find_mp4_child(hf, stbl.payload, stbl.end, fourcc('s', 't', 's', 'd'), stsd)) continue;
      if (stsd.payload + 8 >= stsd.end) continue;
      if (!read_mp4_box(hf, stsd.payload + 8, stsd.end, entry)) continue;
      if (entry.type != fourcc('a', 'v', '0', '1')) continue;
      if (entry.payload + 28 > entry.end) continue;

      uint8_t wh[4] = {(uint8_t)(w >> 8), (uint8_t)w, (uint8_t)(h >> 8), (uint8_t)h};
      mp4_write_at(hf, entry.payload + 24, wh, 4);

      if (entry.payload + 78 < entry.end) {
        Mp4Box av1c;
        if (find_mp4_child(hf, entry.payload + 78, entry.end, fourcc('a', 'v', '1', 'C'), av1c) &&
            av1c.payload + 4 < av1c.end) {
          patch_av1_obus_in_place(hf, av1c.payload + 4, av1c.end - (av1c.payload + 4), w, h);
        }
      }

      Mp4Box stsz, stsc, stss, chunk_box;
      bool has_stco = find_mp4_child(hf, stbl.payload, stbl.end, fourcc('s', 't', 'c', 'o'), chunk_box);
      bool has_co64 = !has_stco && find_mp4_child(hf, stbl.payload, stbl.end, fourcc('c', 'o', '6', '4'), chunk_box);
      if (!find_mp4_child(hf, stbl.payload, stbl.end, fourcc('s', 't', 's', 'z'), stsz) ||
          !find_mp4_child(hf, stbl.payload, stbl.end, fourcc('s', 't', 's', 'c'), stsc) ||
          !(has_stco || has_co64))
        continue;
      bool has_stss = find_mp4_child(hf, stbl.payload, stbl.end, fourcc('s', 't', 's', 's'), stss);
      if (stsz.end - stsz.payload < 12 || stsc.end - stsc.payload < 8 || chunk_box.end - chunk_box.payload < 8)
        continue;
      if (stsz.end - stsz.payload > (32u << 20) || stsc.end - stsc.payload > (32u << 20) ||
          chunk_box.end - chunk_box.payload > (32u << 20))
        continue;
      std::vector<uint8_t> z((size_t)(stsz.end - stsz.payload));
      std::vector<uint8_t> r((size_t)(stsc.end - stsc.payload));
      std::vector<uint8_t> c((size_t)(chunk_box.end - chunk_box.payload));
      if (!mp4_read_at(hf, stsz.payload, z.data(), (DWORD)z.size()) ||
          !mp4_read_at(hf, stsc.payload, r.data(), (DWORD)r.size()) ||
          !mp4_read_at(hf, chunk_box.payload, c.data(), (DWORD)c.size()))
        continue;

      uint32_t fixed = read_be32(&z[4]);
      uint32_t count = read_be32(&z[8]);
      uint32_t chunks = read_be32(&c[4]);
      uint32_t runs = read_be32(&r[4]);
      if (count == 0 || count > (16u << 20)) continue;
      std::vector<uint32_t> szs(count, fixed);
      if (!fixed) {
        for (uint32_t i = 0; i < count && 12 + 4 * (size_t)i + 4 <= z.size(); i++)
          szs[i] = read_be32(&z[12 + 4 * i]);
      }
      std::vector<uint64_t> offs(count, 0);
      uint32_t n = 0;
      for (uint32_t i = 0; i < runs && 8 + 12 * (size_t)i + 12 <= r.size(); i++) {
        uint32_t first_1 = read_be32(&r[8 + 12 * i]);
        uint32_t per = read_be32(&r[12 + 12 * i]);
        if (first_1 == 0) continue;
        uint32_t first = first_1 - 1;
        uint32_t last = chunks;
        if (i + 1 < runs && 8 + 12 * (size_t)(i + 1) + 4 <= r.size()) {
          uint32_t next_1 = read_be32(&r[8 + 12 * (i + 1)]);
          if (next_1 > 0 && next_1 - 1 < last) last = next_1 - 1;
        }
        for (uint32_t ch = first; ch < last && ch < chunks; ch++) {
          uint64_t place = 0;
          if (has_stco) {
            if (8 + 4 * (size_t)ch + 4 > c.size()) break;
            place = read_be32(&c[8 + 4 * ch]);
          } else {
            if (8 + 8 * (size_t)ch + 8 > c.size()) break;
            place = read_be64(&c[8 + 8 * ch]);
          }
          for (uint32_t j = 0; j < per && n < count; j++, n++) {
            offs[n] = place;
            place += szs[n];
          }
        }
      }
      if (has_stss && stss.end - stss.payload >= 8 && stss.end - stss.payload <= (32u << 20)) {
        std::vector<uint8_t> k((size_t)(stss.end - stss.payload));
        if (mp4_read_at(hf, stss.payload, k.data(), (DWORD)k.size())) {
          uint32_t keys = read_be32(&k[4]);
          for (uint32_t i = 0; i < keys && 8 + 4 * (size_t)i + 4 <= k.size(); i++) {
            uint32_t s1 = read_be32(&k[8 + 4 * i]);
            if (s1 > 0 && s1 - 1 < n) patch_av1_obus_in_place(hf, offs[s1 - 1], szs[s1 - 1], w, h);
          }
        }
      } else if (n > 0) {
        patch_av1_obus_in_place(hf, offs[0], szs[0], w, h);
      }
    }
  }
  CloseHandle(hf);
}

static void rgb_to_nv12(const uint8_t *src, int pitch, bool is_bgra, int w, int h, uint8_t *dst_y, uint8_t *dst_uv) {
  int ro = is_bgra ? 2 : 0;
  int go = 1;
  int bo = is_bgra ? 0 : 2;
  for (int y = 0; y < h; y++) {
    const uint8_t *row = src + (size_t)y * pitch;
    uint8_t *dy = dst_y + (size_t)y * w;
    for (int x = 0; x < w; x++) {
      int r = row[x * 4 + ro], g = row[x * 4 + go], b = row[x * 4 + bo];
      int Y = ((47 * r + 157 * g + 16 * b + 128) >> 8) + 16;
      dy[x] = (uint8_t)(Y < 16 ? 16 : (Y > 235 ? 235 : Y));
    }
  }
  for (int y = 0; y < h; y += 2) {
    const uint8_t *r0 = src + (size_t)y * pitch;
    const uint8_t *r1 = src + (size_t)(y + 1) * pitch;
    uint8_t *duv = dst_uv + (size_t)(y / 2) * w;
    for (int x = 0; x < w; x += 2) {
      int r = (r0[x * 4 + ro] + r0[(x + 1) * 4 + ro] + r1[x * 4 + ro] + r1[(x + 1) * 4 + ro] + 2) >> 2;
      int g = (r0[x * 4 + go] + r0[(x + 1) * 4 + go] + r1[x * 4 + go] + r1[(x + 1) * 4 + go] + 2) >> 2;
      int b = (r0[x * 4 + bo] + r0[(x + 1) * 4 + bo] + r1[x * 4 + bo] + r1[(x + 1) * 4 + bo] + 2) >> 2;
      int U = ((-26 * r - 86 * g + 112 * b + 128) >> 8) + 128;
      int V = ((112 * r - 102 * g - 10 * b + 128) >> 8) + 128;
      duv[x + 0] = (uint8_t)(U < 16 ? 16 : (U > 240 ? 240 : U));
      duv[x + 1] = (uint8_t)(V < 16 ? 16 : (V > 240 ? 240 : V));
    }
  }
}

static thread_local bool t_mf_on = false;

static bool mf_begin() {
  if (!t_mf_on) t_mf_on = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
  return t_mf_on;
}

static void mf_end() {
  if (t_mf_on) MFShutdown();
  t_mf_on = false;
}

struct Mp4Encoder {
  bool gpu_path = false;
  bool is_hevc = false;
  bool is_av1 = false;
  bool has_audio = false;
  std::string codec_name;
  int out_w = 0, out_h = 0, fps = 30;
  UINT32 custom_bps_hevc = 0, custom_bps_h264 = 0, custom_bps_av1 = 0;
  int custom_quality = 0;
  std::wstring out_path;

  ComPtr<IMFDXGIDeviceManager> dev_mgr;
  ComPtr<IMFSinkWriter> writer;
  DWORD video_stream = 0;
  DWORD audio_stream = 0;

  ComPtr<ID3D11VideoDevice> vdev;
  ComPtr<ID3D11VideoContext> vctx;
  ComPtr<ID3D11VideoProcessorEnumerator> vpenum;
  ComPtr<ID3D11VideoProcessor> vp;
  int vp_in_w = 0, vp_in_h = 0;
  bool vp_in_yuv = false;
  int gop_secs = 2;
  bool export_mode = false;

  ComPtr<ID3D11VideoProcessorInputView> in_view_kept;
  ComPtr<ID3D11Texture2D> in_view_tex;
  UINT in_view_sub = 0;

  ComPtr<ID3D11Texture2D> last_vp_nv12;
  uint64_t last_vp_seq = 0;

  static const int POOL_MAX = 24;
  ComPtr<ID3D11Texture2D> nv12_pool[POOL_MAX];
  ComPtr<ID3D11VideoProcessorOutputView> ov_pool[POOL_MAX];
  int pool_n = 8;
  int pool_cursor = 0;

  CRITICAL_SECTION write_lock = {};
  bool lock_init = false;

  static void set_sdr_color(IMFMediaType *mt) {
    mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_sRGB);
    mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
  }

  static double eff_fps(int f) {
    return (f > 30) ? (30.0 + (double)(f - 30) * 0.35) : (double)f;
  }

  UINT32 pick_bitrate(int codec_mode) const {
    if (codec_mode == 3 && custom_bps_av1 > 0) return custom_bps_av1;
    if (codec_mode == 0 && custom_bps_hevc > 0) return custom_bps_hevc;
    if (codec_mode == 1 && custom_bps_h264 > 0) return custom_bps_h264;
    double bpp = codec_mode == 3 ? 0.060 : (codec_mode == 0 ? 0.110 : 0.150);
    double raw = (double)out_w * (double)out_h * eff_fps(fps) * bpp;
    double lo = codec_mode == 3 ? 700000.0 : (codec_mode == 0 ? 1200000.0 : 1600000.0);
    double hi = codec_mode == 3 ? 16000000.0 : (codec_mode == 0 ? 28000000.0 : 36000000.0);
    if (fps > 60) hi *= 1.5;
    if (raw < lo) raw = lo;
    if (raw > hi) raw = hi;
    return (UINT32)raw;
  }

  bool add_aac_stream() {
    ComPtr<IMFMediaType> a_out;
    if (FAILED(MFCreateMediaType(&a_out))) return false;
    a_out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    a_out->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    a_out->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    a_out->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
    a_out->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    a_out->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 16000);
    a_out->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
    if (FAILED(writer->AddStream(a_out.Get(), &audio_stream))) return false;

    ComPtr<IMFMediaType> a_in;
    if (FAILED(MFCreateMediaType(&a_in))) return false;
    a_in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    a_in->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    a_in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    a_in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
    a_in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    a_in->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    a_in->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000 * 4);
    if (FAILED(writer->SetInputMediaType(audio_stream, a_in.Get(), NULL))) return false;
    has_audio = true;
    return true;
  }

  bool try_open_tier(ID3D11Device *dev, IMFDXGIDeviceManager *shared_mgr, int codec_mode, bool try_hw,
                     bool want_audio) {
    writer.Reset();
    dev_mgr.Reset();
    vdev.Reset();
    vctx.Reset();
    vpenum.Reset();
    vp.Reset();
    has_audio = false;

    ComPtr<IMFAttributes> attr;
    if (FAILED(MFCreateAttributes(&attr, 4))) return false;
    attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, try_hw ? TRUE : FALSE);
    attr->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    if (try_hw) {
      if (shared_mgr) {
        dev_mgr = shared_mgr;
      } else {
        if (!dev) return false;
        UINT reset_token = 0;
        if (FAILED(MFCreateDXGIDeviceManager(&reset_token, &dev_mgr))) return false;
        if (FAILED(dev_mgr->ResetDevice(dev, reset_token))) return false;
      }
      if (FAILED(attr->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, dev_mgr.Get()))) return false;
    }

    if (FAILED(MFCreateSinkWriterFromURL(out_path.c_str(), NULL, attr.Get(), &writer))) {
      writer.Reset();
      return false;
    }

    // MF PeakConstrainedVBR starves short clips during scrolls (min PSNR dips to ~24-28 dB across AV1/HEVC/H.264);
    // Quality mode keeps frame quality flat while shrinking static desktop frames naturally.
    bool export_cq = (export_mode && custom_quality > 0);
    ComPtr<IMFMediaType> out_mt;
    if (FAILED(MFCreateMediaType(&out_mt))) return false;
    out_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out_mt->SetGUID(MF_MT_SUBTYPE,
                    codec_mode == 3 ? PS_MFVideoFormat_AV1 : (codec_mode == 0 ? MFVideoFormat_HEVC : MFVideoFormat_H264));
    if (!export_cq) out_mt->SetUINT32(MF_MT_AVG_BITRATE, pick_bitrate(codec_mode));
    out_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(out_mt.Get(), MF_MT_FRAME_SIZE, (UINT32)out_w, (UINT32)out_h);
    MFSetAttributeRatio(out_mt.Get(), MF_MT_FRAME_RATE, (UINT32)fps, 1);
    MFSetAttributeRatio(out_mt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (codec_mode == 0) {
      out_mt->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_8);
    } else if (codec_mode == 1) {
      out_mt->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    }
    set_sdr_color(out_mt.Get());

    if (FAILED(writer->AddStream(out_mt.Get(), &video_stream))) {
      writer.Reset();
      return false;
    }

    ComPtr<IMFMediaType> in_mt;
    if (FAILED(MFCreateMediaType(&in_mt))) return false;
    in_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in_mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    in_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(in_mt.Get(), MF_MT_FRAME_SIZE, (UINT32)out_w, (UINT32)out_h);
    MFSetAttributeRatio(in_mt.Get(), MF_MT_FRAME_RATE, (UINT32)fps, 1);
    MFSetAttributeRatio(in_mt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    set_sdr_color(in_mt.Get());

    UINT32 bps = pick_bitrate(codec_mode);
    UINT32 max_bps = (UINT32)std::min<uint64_t>((uint64_t)bps * (export_mode ? 125ULL : 160ULL) / 100ULL, 50000000ULL);
    UINT32 gop = (UINT32)(fps * (gop_secs > 0 ? gop_secs : 2));
    UINT32 qvs = export_mode ? 75 : 40;
    ComPtr<IMFAttributes> enc_params;
    if (SUCCEEDED(MFCreateAttributes(&enc_params, 8))) {
      enc_params->SetUINT32(CODECAPI_AVEncMPVGOPSize, gop);
      enc_params->SetUINT32(CODECAPI_AVEncMPVDefaultBPictureCount, 0);
      enc_params->SetUINT32(CODECAPI_AVEncCommonQualityVsSpeed, qvs);
      if (export_cq) {
        enc_params->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_Quality);
        enc_params->SetUINT32(CODECAPI_AVEncCommonQuality, (UINT32)custom_quality);
      } else {
        enc_params->SetUINT32(CODECAPI_AVEncCommonMeanBitRate, bps);
        enc_params->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_PeakConstrainedVBR);
        enc_params->SetUINT32(CODECAPI_AVEncCommonMaxBitRate, max_bps);
        enc_params->SetUINT32(CODECAPI_AVEncCommonBufferSize, max_bps);
        // NVIDIA AV1 MFT pads static frames up to target bitrate unless a MinQP floor is set (ScreenReplay RTX 5080
        // calibration: MinQP=14 shrinks 30s still desktop from ~15 MB to ~2.2 MB at 51 dB with dynamic scenes unchanged).
        if (codec_mode == 3) enc_params->SetUINT32(CODECAPI_AVEncVideoMinQP, 14);
      }
    }
    if (FAILED(writer->SetInputMediaType(video_stream, in_mt.Get(), enc_params.Get()))) {
      export_cq = false;
      ComPtr<IMFAttributes> basic_params;
      if (SUCCEEDED(MFCreateAttributes(&basic_params, 2))) {
        basic_params->SetUINT32(CODECAPI_AVEncMPVGOPSize, gop);
        basic_params->SetUINT32(CODECAPI_AVEncMPVDefaultBPictureCount, 0);
      }
      if (FAILED(writer->SetInputMediaType(video_stream, in_mt.Get(), basic_params.Get())) &&
          FAILED(writer->SetInputMediaType(video_stream, in_mt.Get(), NULL))) {
        writer.Reset();
        return false;
      }
    }

    ComPtr<ICodecAPI> codec_api;
    if (SUCCEEDED(writer->GetServiceForStream(video_stream, GUID_NULL, IID_PPV_ARGS(&codec_api)))) {
      auto set_u32 = [&](const GUID &key, UINT32 val) -> HRESULT {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_UI4;
        v.ulVal = val;
        return codec_api->SetValue(&key, &v);
      };
      set_u32(CODECAPI_AVEncMPVGOPSize, gop);
      set_u32(CODECAPI_AVEncCommonQualityVsSpeed, qvs);
      bool cq_ok = false;
      if (export_cq) {
        cq_ok = SUCCEEDED(set_u32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_Quality)) &&
                SUCCEEDED(set_u32(CODECAPI_AVEncCommonQuality, (UINT32)custom_quality));
      }
      if (!cq_ok) {
        set_u32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_PeakConstrainedVBR);
        set_u32(CODECAPI_AVEncCommonMeanBitRate, bps);
        set_u32(CODECAPI_AVEncCommonMaxBitRate, max_bps);
        set_u32(CODECAPI_AVEncCommonBufferSize, max_bps);
        if (codec_mode == 3) set_u32(CODECAPI_AVEncVideoMinQP, 14);
      }
    }

    if (want_audio) add_aac_stream();

    if (FAILED(writer->BeginWriting())) {
      writer.Reset();
      has_audio = false;
      return false;
    }

    gpu_path = try_hw;
    is_hevc = (codec_mode == 0);
    is_av1 = (codec_mode == 3);
    if (codec_mode == 3) codec_name = "AV1 (HW)";
    else if (codec_mode == 0 && try_hw) codec_name = "HEVC (HW)";
    else if (try_hw) codec_name = "H.264 (HW)";
    else codec_name = "H.264 (SW)";
    return true;
  }

  bool ensure_vp(ID3D11Device *dev, ID3D11DeviceContext *ctx, int in_w, int in_h, bool in_yuv) {
    if (vp && vp_in_w == in_w && vp_in_h == in_h && vp_in_yuv == in_yuv) return true;
    last_vp_nv12.Reset();
    last_vp_seq = 0;
    for (int i = 0; i < POOL_MAX; i++) {
      ov_pool[i].Reset();
      nv12_pool[i].Reset();
    }
    in_view_kept.Reset();
    in_view_tex.Reset();
    vp.Reset();
    vpenum.Reset();
    if (!vdev && FAILED(dev->QueryInterface(IID_PPV_ARGS(&vdev)))) return false;
    if (!vctx && FAILED(ctx->QueryInterface(IID_PPV_ARGS(&vctx)))) return false;

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc = {};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputFrameRate = {(UINT)fps, 1};
    desc.InputWidth = (UINT)in_w;
    desc.InputHeight = (UINT)in_h;
    desc.OutputFrameRate = {(UINT)fps, 1};
    desc.OutputWidth = (UINT)out_w;
    desc.OutputHeight = (UINT)out_h;
    desc.Usage = (export_mode && (in_w != out_w || in_h != out_h)) ? D3D11_VIDEO_USAGE_OPTIMAL_QUALITY
                                                                   : D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    if (FAILED(vdev->CreateVideoProcessorEnumerator(&desc, &vpenum))) return false;
    if (FAILED(vdev->CreateVideoProcessor(vpenum.Get(), 0, &vp))) return false;

    ComPtr<ID3D11VideoContext1> vctx1;
    if (SUCCEEDED(vctx.As(&vctx1))) {
      vctx1->VideoProcessorSetStreamColorSpace1(
          vp.Get(), 0, in_yuv ? DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
      vctx1->VideoProcessorSetOutputColorSpace1(vp.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
    }
    vp_in_w = in_w;
    vp_in_h = in_h;
    vp_in_yuv = in_yuv;
    return true;
  }

  bool open(ID3D11Device *dev, IMFDXGIDeviceManager *shared_mgr, const std::wstring &path, int w, int h,
            int target_fps, bool want_audio, int want_codec = 0) {
    if (!mf_begin()) return false;
    if (!lock_init) {
      InitializeCriticalSection(&write_lock);
      lock_init = true;
    }
    out_path = path;
    out_w = w;
    out_h = h;
    fps = target_fps;

    const char *force = getenv("PINSHOT_REC_CODEC");
    bool allow_hw = !force || !force[0] || strcmp(force, "sw") != 0;

    if (want_codec == 3) {
      if ((dev || shared_mgr) && allow_hw && try_open_tier(dev, shared_mgr, 3, true, want_audio))
        return true;
      DeleteFileW(out_path.c_str());
      if (lock_init) {
        DeleteCriticalSection(&write_lock);
        lock_init = false;
      }
      return false;
    }

    bool allow_hevc = (want_codec == 0) && (!force || !force[0] || strcmp(force, "hevc") == 0);

    if ((dev || shared_mgr) && allow_hw && allow_hevc &&
        try_open_tier(dev, shared_mgr, 0, true, want_audio))
      return true;
    DeleteFileW(out_path.c_str());
    if ((dev || shared_mgr) && allow_hw &&
        try_open_tier(dev, shared_mgr, 1, true, want_audio))
      return true;
    DeleteFileW(out_path.c_str());
    if (fps > 60 && (dev || shared_mgr) && allow_hw) {
      fps = 60;
      if (allow_hevc && try_open_tier(dev, shared_mgr, 0, true, want_audio)) return true;
      DeleteFileW(out_path.c_str());
      if (try_open_tier(dev, shared_mgr, 1, true, want_audio)) return true;
      DeleteFileW(out_path.c_str());
    }
    if (fps > 60) fps = 60;
    if (try_open_tier(NULL, NULL, 1, false, want_audio)) return true;
    DeleteFileW(out_path.c_str());
    if (lock_init) {
      DeleteCriticalSection(&write_lock);
      lock_init = false;
    }
    return false;
  }

  bool acquire_nv12(ID3D11Device *dev, bool need_ov, ComPtr<ID3D11Texture2D> &out_tex,
                    ComPtr<ID3D11VideoProcessorOutputView> &out_ov) {
    D3D11_TEXTURE2D_DESC nd = {};
    nd.Width = (UINT)out_w;
    nd.Height = (UINT)out_h;
    nd.MipLevels = 1;
    nd.ArraySize = 1;
    nd.Format = DXGI_FORMAT_NV12;
    nd.SampleDesc.Count = 1;
    nd.Usage = D3D11_USAGE_DEFAULT;
    nd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    DWORD waited = 0, yields = 0, grow_after = export_mode ? 4 : 2;
    DWORD most = export_mode ? 10000 : (DWORD)std::max(1, 1000 / std::max(1, fps));
    for (;;) {
      for (int k = 0; k < pool_n; k++) {
        int idx = (pool_cursor + k) % pool_n;
        if (!nv12_pool[idx]) {
          if (FAILED(dev->CreateTexture2D(&nd, NULL, &nv12_pool[idx]))) return false;
        }
        ID3D11Texture2D *raw = nv12_pool[idx].Get();
        raw->AddRef();
        ULONG rc = raw->Release();
        if (rc == 1) {
          pool_cursor = (idx + 1) % pool_n;
          out_tex = nv12_pool[idx];
          if (need_ov) {
            if (!ov_pool[idx]) {
              D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd = {};
              ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
              if (FAILED(vdev->CreateVideoProcessorOutputView(raw, vpenum.Get(), &ovd, &ov_pool[idx]))) return false;
            }
            out_ov = ov_pool[idx];
          }
          return true;
        }
      }
      if (waited >= grow_after && pool_n < POOL_MAX) {
        pool_cursor = pool_n++;
        waited = 0;
        yields = 0;
        continue;
      }
      if (waited >= most) return false;
      if (yields < 4) {
        SwitchToThread();
        yields++;
      } else {
        Sleep(1);
        waited++;
        yields = 0;
      }
    }
  }

  bool submit_nv12_sample(ID3D11Texture2D *nv12, LONGLONG pts, LONGLONG dur) {
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12, 0, FALSE, &buf))) return false;
    ComPtr<IMF2DBuffer> buf2d;
    DWORD len = (DWORD)((size_t)out_w * out_h * 3 / 2);
    if (SUCCEEDED(buf.As(&buf2d))) buf2d->GetContiguousLength(&len);
    buf->SetCurrentLength(len);

    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample))) return false;
    sample->AddBuffer(buf.Get());
    sample->SetSampleTime(pts);
    sample->SetSampleDuration(dur);
    EnterCriticalSection(&write_lock);
    HRESULT whr = writer->WriteSample(video_stream, sample.Get());
    LeaveCriticalSection(&write_lock);
    return SUCCEEDED(whr);
  }

  bool write_gpu_nv12_direct(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *src_nv12, UINT src_sub,
                             LONGLONG pts, LONGLONG dur) {
    ComPtr<ID3D11Texture2D> nv12;
    ComPtr<ID3D11VideoProcessorOutputView> unused_ov;
    if (!acquire_nv12(dev, false, nv12, unused_ov)) return false;
    D3D11_BOX cbox = {0, 0, 0, (UINT)out_w, (UINT)out_h, 1};
    ctx->CopySubresourceRegion(nv12.Get(), 0, 0, 0, 0, src_nv12, src_sub, &cbox);
    return submit_nv12_sample(nv12.Get(), pts, dur);
  }

  bool write_gpu_frame(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *src_tex, UINT src_sub,
                       bool src_is_yuv, int sx, int sy, int sw, int sh, LONGLONG pts, LONGLONG dur,
                       bool keep_view = false, uint64_t cache_seq = 0) {
    if (cache_seq != 0 && cache_seq == last_vp_seq && last_vp_nv12) {
      return write_gpu_nv12_direct(dev, ctx, last_vp_nv12.Get(), 0, pts, dur);
    }
    D3D11_TEXTURE2D_DESC sd = {};
    src_tex->GetDesc(&sd);
    if (!ensure_vp(dev, ctx, (int)sd.Width, (int)sd.Height, src_is_yuv)) return false;

    ComPtr<ID3D11Texture2D> nv12;
    ComPtr<ID3D11VideoProcessorOutputView> out_view;
    if (!acquire_nv12(dev, true, nv12, out_view)) return false;

    ComPtr<ID3D11VideoProcessorInputView> in_view;
    if (keep_view && in_view_kept && in_view_tex.Get() == src_tex && in_view_sub == src_sub) {
      in_view = in_view_kept;
    } else {
      D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd = {};
      ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
      ivd.Texture2D.ArraySlice = src_sub;
      if (FAILED(vdev->CreateVideoProcessorInputView(src_tex, vpenum.Get(), &ivd, &in_view))) return false;
      in_view_kept.Reset();
      in_view_tex.Reset();
      if (keep_view) {
        in_view_kept = in_view;
        in_view_tex = src_tex;
        in_view_sub = src_sub;
      }
    }

    RECT srect = {sx, sy, sx + sw, sy + sh};
    RECT drect = {0, 0, out_w, out_h};
    vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &srect);
    vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &drect);
    vctx->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &drect);

    D3D11_VIDEO_PROCESSOR_STREAM stream = {};
    stream.Enable = TRUE;
    stream.pInputSurface = in_view.Get();
    HRESULT hr = vctx->VideoProcessorBlt(vp.Get(), out_view.Get(), 0, 1, &stream);
    in_view.Reset();
    out_view.Reset();
    if (FAILED(hr)) return false;
    if (cache_seq != 0) {
      last_vp_nv12 = nv12;
      last_vp_seq = cache_seq;
    }
    return submit_nv12_sample(nv12.Get(), pts, dur);
  }

  bool write_cpu_frame(const uint8_t *rgb, int pitch, bool is_bgra, LONGLONG pts, LONGLONG dur) {
    DWORD nv12_len = (DWORD)((size_t)out_w * out_h * 3 / 2);
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(MFCreateMemoryBuffer(nv12_len, &buf))) return false;
    BYTE *dst = NULL;
    if (FAILED(buf->Lock(&dst, NULL, NULL))) return false;
    rgb_to_nv12(rgb, pitch, is_bgra, out_w, out_h, dst, dst + (size_t)out_w * out_h);
    buf->Unlock();
    buf->SetCurrentLength(nv12_len);

    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample))) return false;
    sample->AddBuffer(buf.Get());
    sample->SetSampleTime(pts);
    sample->SetSampleDuration(dur);
    EnterCriticalSection(&write_lock);
    HRESULT whr = writer->WriteSample(video_stream, sample.Get());
    LeaveCriticalSection(&write_lock);
    return SUCCEEDED(whr);
  }

  bool write_cpu_nv12(const uint8_t *nv12, LONGLONG pts, LONGLONG dur) {
    DWORD nv12_len = (DWORD)((size_t)out_w * out_h * 3 / 2);
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(MFCreateMemoryBuffer(nv12_len, &buf))) return false;
    BYTE *dst = NULL;
    if (FAILED(buf->Lock(&dst, NULL, NULL))) return false;
    memcpy(dst, nv12, nv12_len);
    buf->Unlock();
    buf->SetCurrentLength(nv12_len);

    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample))) return false;
    sample->AddBuffer(buf.Get());
    sample->SetSampleTime(pts);
    sample->SetSampleDuration(dur);
    EnterCriticalSection(&write_lock);
    HRESULT whr = writer->WriteSample(video_stream, sample.Get());
    LeaveCriticalSection(&write_lock);
    return SUCCEEDED(whr);
  }

  bool write_pcm_audio(const int16_t *pcm, int frames_48k, LONGLONG pts, LONGLONG dur) {
    if (!has_audio || frames_48k <= 0) return true;
    DWORD bytes = (DWORD)(frames_48k * 4);
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(MFCreateMemoryBuffer(bytes, &buf))) return false;
    BYTE *dst = NULL;
    if (FAILED(buf->Lock(&dst, NULL, NULL))) return false;
    memcpy(dst, pcm, bytes);
    buf->Unlock();
    buf->SetCurrentLength(bytes);

    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample))) return false;
    sample->AddBuffer(buf.Get());
    sample->SetSampleTime(pts);
    sample->SetSampleDuration(dur);
    EnterCriticalSection(&write_lock);
    HRESULT whr = writer->WriteSample(audio_stream, sample.Get());
    LeaveCriticalSection(&write_lock);
    return SUCCEEDED(whr);
  }

  bool write_audio_sample(IMFSample *sample) {
    if (!has_audio || !sample) return true;
    EnterCriticalSection(&write_lock);
    HRESULT whr = writer->WriteSample(audio_stream, sample);
    LeaveCriticalSection(&write_lock);
    return SUCCEEDED(whr);
  }

  uint64_t finish(bool cancel) {
    HRESULT hr = E_FAIL;
    if (writer) {
      if (!cancel) hr = writer->Finalize();
      writer.Reset();
    }
    last_vp_nv12.Reset();
    last_vp_seq = 0;
    for (int i = 0; i < POOL_MAX; i++) {
      ov_pool[i].Reset();
      nv12_pool[i].Reset();
    }
    in_view_kept.Reset();
    in_view_tex.Reset();
    vp.Reset();
    vpenum.Reset();
    vctx.Reset();
    vdev.Reset();
    dev_mgr.Reset();
    if (lock_init) {
      DeleteCriticalSection(&write_lock);
      lock_init = false;
    }
    if (cancel || FAILED(hr)) {
      DeleteFileW(out_path.c_str());
      return 0;
    }
    if (is_hevc) patch_mp4_hev1_to_hvc1(out_path);
    else if (is_av1) patch_mp4_av1_size(out_path, out_w, out_h);
    return file_size_of(out_path);
  }
};

struct MmcssGuard {
  typedef HANDLE(WINAPI *SetFn)(LPCWSTR, LPDWORD);
  typedef BOOL(WINAPI *RevertFn)(HANDLE);
  HMODULE mod = NULL;
  HANDLE task = NULL;
  RevertFn revert_fn = NULL;

  explicit MmcssGuard(const wchar_t *name) {
    mod = LoadLibraryW(L"avrt.dll");
    if (!mod) return;
    SetFn set_fn = (SetFn)GetProcAddress(mod, "AvSetMmThreadCharacteristicsW");
    revert_fn = (RevertFn)GetProcAddress(mod, "AvRevertMmThreadCharacteristics");
    if (set_fn && revert_fn) {
      DWORD idx = 0;
      task = set_fn(name, &idx);
    }
  }
  ~MmcssGuard() {
    if (task && revert_fn) revert_fn(task);
    if (mod) FreeLibrary(mod);
  }
};

struct RecPauseClock {
  SRWLOCK lock = SRWLOCK_INIT;
  bool paused = false;
  bool frozen = false;
  LONGLONG pause_began = 0;
  LONGLONG paused_ticks = 0;
  LONGLONG last_resume_ticks = 0;

  void set_paused(bool on, LONGLONG now_ticks) {
    AcquireSRWLockExclusive(&lock);
    if (!frozen) {
      if (on && !paused) {
        paused = true;
        pause_began = now_ticks;
      } else if (!on && paused) {
        if (now_ticks > pause_began) paused_ticks += (now_ticks - pause_began);
        paused = false;
        last_resume_ticks = now_ticks;
      }
    }
    ReleaseSRWLockExclusive(&lock);
  }

  void freeze(LONGLONG now_ticks) {
    AcquireSRWLockExclusive(&lock);
    if (!frozen) {
      if (paused && now_ticks > pause_began) paused_ticks += (now_ticks - pause_began);
      frozen = true;
    }
    ReleaseSRWLockExclusive(&lock);
  }

  void snapshot(LONGLONG now_ticks, bool &out_paused, bool &out_frozen, LONGLONG &out_paused_ticks,
                LONGLONG &out_last_resume_ticks) {
    AcquireSRWLockShared(&lock);
    out_paused = paused;
    out_frozen = frozen;
    out_paused_ticks = paused_ticks;
    out_last_resume_ticks = last_resume_ticks;
    if (paused && !frozen && now_ticks > pause_began) out_paused_ticks += (now_ticks - pause_began);
    ReleaseSRWLockShared(&lock);
  }
};

struct SysAudioPump {
  Mp4Encoder *enc = NULL;
  HANDLE thread = NULL;
  HANDLE stop_ev = NULL;
  RecPauseClock *pause_clock = NULL;
  LONGLONG qpf = 1;
  bool active = false;

  static int16_t clamp_s16(float v) {
    if (v > 1.0f) v = 1.0f;
    if (v < -1.0f) v = -1.0f;
    return (int16_t)(v * 32767.0f);
  }

  static DWORD WINAPI audio_proc(LPVOID arg) {
    SysAudioPump *self = (SysAudioPump *)arg;
    MmcssGuard mmcss(L"Audio");
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);

    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> dev;
    ComPtr<IAudioClient> cap_client;
    ComPtr<IAudioCaptureClient> cap;
    ComPtr<IAudioClient> sil_client;
    ComPtr<IAudioRenderClient> sil_render;
    WAVEFORMATEX *mix = NULL;

    auto cleanup = [&]() {
      if (cap_client) {
        cap_client->Stop();
        cap_client->Reset();
      }
      if (sil_client) {
        sil_client->Stop();
        sil_client->Reset();
      }
      if (mix) CoTaskMemFree(mix);
      cap.Reset();
      cap_client.Reset();
      sil_render.Reset();
      sil_client.Reset();
      dev.Reset();
      enumerator.Reset();
      if (SUCCEEDED(co)) CoUninitialize();
    };

    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) ||
        FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) ||
        FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&cap_client)) ||
        FAILED(cap_client->GetMixFormat(&mix)) || !mix) {
      cleanup();
      return 0;
    }

    // Silent render client keeps WASAPI loopback pumping continuous packets even during desktop silence.
    UINT32 sil_buf_frames = 0;
    if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&sil_client)) &&
        SUCCEEDED(sil_client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, mix, NULL)) &&
        SUCCEEDED(sil_client->GetBufferSize(&sil_buf_frames)) &&
        SUCCEEDED(sil_client->GetService(IID_PPV_ARGS(&sil_render)))) {
      BYTE *sil_data = NULL;
      if (SUCCEEDED(sil_render->GetBuffer(sil_buf_frames, &sil_data))) {
        sil_render->ReleaseBuffer(sil_buf_frames, AUDCLNT_BUFFERFLAGS_SILENT);
      }
      sil_client->Start();
    }

    if (FAILED(cap_client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 1000000, 0, mix, NULL)) ||
        FAILED(cap_client->GetService(IID_PPV_ARGS(&cap))) || FAILED(cap_client->Start())) {
      cleanup();
      return 0;
    }

    bool is_float = (mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
    if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->cbSize >= 22) {
      const WAVEFORMATEXTENSIBLE *ex = (const WAVEFORMATEXTENSIBLE *)mix;
      is_float = (ex->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
    }
    int src_rate = (int)mix->nSamplesPerSec;
    int src_ch = (int)mix->nChannels;
    int src_bits = (int)mix->wBitsPerSample;

    int64_t total_out_frames = 0;
    double resamp_pos = 0.0;
    std::vector<float> stereo_in;
    std::vector<int16_t> pcm_out;
    float prev_l = 0.0f, prev_r = 0.0f;

    while (WaitForSingleObject(self->stop_ev, 10) == WAIT_TIMEOUT) {
      if (sil_client && sil_render && sil_buf_frames > 0) {
        UINT32 pad = 0;
        if (SUCCEEDED(sil_client->GetCurrentPadding(&pad)) && pad < sil_buf_frames) {
          UINT32 avail = sil_buf_frames - pad;
          BYTE *sd = NULL;
          if (avail > 0 && SUCCEEDED(sil_render->GetBuffer(avail, &sd))) {
            sil_render->ReleaseBuffer(avail, AUDCLNT_BUFFERFLAGS_SILENT);
          }
        }
      }

      UINT32 pkt_len = 0;
      while (SUCCEEDED(cap->GetNextPacketSize(&pkt_len)) && pkt_len > 0) {
        BYTE *data = NULL;
        UINT32 num_frames = 0;
        DWORD flags = 0;
        UINT64 qpc_pos = 0;
        if (FAILED(cap->GetBuffer(&data, &num_frames, &flags, NULL, &qpc_pos))) break;

        bool paused = false, frozen = false;
        LONGLONG pt = 0, resume_t = 0;
        LARGE_INTEGER now = {};
        if (self->pause_clock) {
          QueryPerformanceCounter(&now);
          self->pause_clock->snapshot(now.QuadPart, paused, frozen, pt, resume_t);
        }
        bool drop_pkt = paused || frozen || num_frames == 0;
        UINT32 skip_frames = 0;
        UINT32 keep_frames = num_frames;
        if (!drop_pkt && resume_t > 0 && self->qpf > 0) {
          int64_t resume_hns = rec_ticks_to_hns(resume_t, self->qpf);
          if ((flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) == 0 && qpc_pos > 0) {
            int64_t skip_f = 0, keep_f = 0;
            if (!rec_trim_pause_packet_hns((int64_t)num_frames, (int64_t)src_rate, (int64_t)qpc_pos, resume_hns,
                                           &skip_f, &keep_f, NULL)) {
              drop_pkt = true;
            } else {
              skip_frames = (UINT32)skip_f;
              keep_frames = (UINT32)keep_f;
            }
          } else {
            int64_t now_hns = rec_ticks_to_hns(now.QuadPart, self->qpf);
            int64_t pkt_dur_hns = src_rate > 0 ? (((int64_t)num_frames * 10000000LL) / src_rate) : 0;
            if (rec_drop_untimed_after_resume_hns(now_hns, resume_hns, pkt_dur_hns)) {
              drop_pkt = true;
            }
          }
        }
        if (!drop_pkt && keep_frames > 0) {
          stereo_in.resize((size_t)keep_frames * 2);
          if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
            std::fill(stereo_in.begin(), stereo_in.end(), 0.0f);
          } else if (is_float && src_bits == 32) {
            const float *fp = (const float *)data + (size_t)skip_frames * src_ch;
            for (UINT32 i = 0; i < keep_frames; i++) {
              float l = fp[i * src_ch + 0];
              float r = (src_ch >= 2) ? fp[i * src_ch + 1] : l;
              if (src_ch >= 6) {
                float c = fp[i * src_ch + 2] * 0.707f;
                l += c;
                r += c;
              }
              stereo_in[i * 2 + 0] = l;
              stereo_in[i * 2 + 1] = r;
            }
          } else if (src_bits == 16) {
            const int16_t *sp = (const int16_t *)data + (size_t)skip_frames * src_ch;
            for (UINT32 i = 0; i < keep_frames; i++) {
              float l = sp[i * src_ch + 0] / 32768.0f;
              float r = (src_ch >= 2) ? (sp[i * src_ch + 1] / 32768.0f) : l;
              stereo_in[i * 2 + 0] = l;
              stereo_in[i * 2 + 1] = r;
            }
          } else {
            std::fill(stereo_in.begin(), stereo_in.end(), 0.0f);
          }

          pcm_out.clear();
          if (src_rate == 48000) {
            pcm_out.resize((size_t)keep_frames * 2);
            for (UINT32 i = 0; i < keep_frames; i++) {
              pcm_out[i * 2 + 0] = clamp_s16(stereo_in[i * 2 + 0]);
              pcm_out[i * 2 + 1] = clamp_s16(stereo_in[i * 2 + 1]);
            }
          } else {
            double step = (double)src_rate / 48000.0;
            while (resamp_pos < (double)keep_frames) {
              int idx = (int)floor(resamp_pos);
              float frac = (float)(resamp_pos - (double)idx);
              float l0 = (idx < 0) ? prev_l : stereo_in[(size_t)idx * 2 + 0];
              float r0 = (idx < 0) ? prev_r : stereo_in[(size_t)idx * 2 + 1];
              int idx1 = (idx + 1 < (int)keep_frames) ? (idx + 1) : ((int)keep_frames - 1);
              float l1 = stereo_in[(size_t)idx1 * 2 + 0];
              float r1 = stereo_in[(size_t)idx1 * 2 + 1];
              pcm_out.push_back(clamp_s16(l0 + (l1 - l0) * frac));
              pcm_out.push_back(clamp_s16(r0 + (r1 - r0) * frac));
              resamp_pos += step;
            }
            resamp_pos -= (double)keep_frames;
            prev_l = stereo_in[(size_t)(keep_frames - 1) * 2 + 0];
            prev_r = stereo_in[(size_t)(keep_frames - 1) * 2 + 1];
          }

          int out_n = (int)(pcm_out.size() / 2);
          if (out_n > 0) {
            LONGLONG pts = (total_out_frames * 10000000LL) / 48000LL;
            LONGLONG dur = ((int64_t)out_n * 10000000LL) / 48000LL;
            self->enc->write_pcm_audio(pcm_out.data(), out_n, pts, dur);
            total_out_frames += out_n;
          }
        }
        cap->ReleaseBuffer(num_frames);
      }
    }

    cleanup();
    return 0;
  }

  void start(Mp4Encoder *encoder, RecPauseClock *pclock, LONGLONG qpf_v) {
    enc = encoder;
    pause_clock = pclock;
    qpf = qpf_v > 0 ? qpf_v : 1;
    stop_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    thread = CreateThread(NULL, 0, audio_proc, this, 0, NULL);
    active = (thread != NULL);
    if (!active) stop();
  }

  void stop() {
    if (stop_ev) SetEvent(stop_ev);
    if (thread) {
      WaitForSingleObject(thread, INFINITE);
      CloseHandle(thread);
      thread = NULL;
    }
    if (stop_ev) {
      CloseHandle(stop_ev);
      stop_ev = NULL;
    }
    active = false;
  }
};

struct MicAudioPump {
  std::wstring mic_path;
  std::wstring mic_id;
  std::wstring locked_mic_id;
  HANDLE thread = NULL;
  HANDLE stop_ev = NULL;
  RecPauseClock *pause_clock = NULL;
  LONGLONG qpf = 1;
  LONGLONG t_start = 0;
  volatile LONGLONG stop_pad_ms = -1;
  bool active = false;
  bool had_data = false;
  int had_sound = 1;
  int64_t lost_at_ms = -1;

  int64_t current_rec_ms(bool *out_paused = NULL, bool *out_frozen = NULL, LONGLONG *out_paused_ticks = NULL,
                         LONGLONG *out_last_resume_ticks = NULL, LONGLONG *out_now_ticks = NULL) const {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    bool paused = false;
    bool frozen = false;
    LONGLONG pt = 0;
    LONGLONG rt = 0;
    if (pause_clock) pause_clock->snapshot(now.QuadPart, paused, frozen, pt, rt);
    if (out_paused) *out_paused = paused;
    if (out_frozen) *out_frozen = frozen;
    if (out_paused_ticks) *out_paused_ticks = pt;
    if (out_last_resume_ticks) *out_last_resume_ticks = rt;
    if (out_now_ticks) *out_now_ticks = now.QuadPart;
    LONGLONG elapsed = now.QuadPart - t_start - pt;
    if (elapsed < 0) elapsed = 0;
    return rec_ticks_to_hns(elapsed, qpf > 0 ? qpf : 1) / 10000LL;
  }

  static DWORD WINAPI mic_proc(LPVOID arg) {
    MicAudioPump *self = (MicAudioPump *)arg;
    MmcssGuard mmcss(L"Audio");
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);

    RecMicMonitor mon;
    rec_mic_monitor_init(&mon);

    FILE *fp = _wfopen(self->mic_path.c_str(), L"wb");
    if (!fp) {
      int64_t rms = self->current_rec_ms();
      rec_mic_monitor_mark_lost(&mon, rms);
      rec_post_mic_level(0.0, REC_MIC_STATUS_LOST);
      self->had_data = false;
      self->had_sound = 0;
      self->lost_at_ms = mon.lost_at_ms >= 0 ? mon.lost_at_ms : 0;
      if (SUCCEEDED(co)) CoUninitialize();
      return 0;
    }

    RecMicTimeline tl;
    rec_mic_timeline_init(&tl, fp);

    WAVEFORMATEX wf = {};
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = 1;
    wf.nSamplesPerSec = REC_AUDIO_RATE;
    wf.wBitsPerSample = 16;
    wf.nBlockAlign = 2;
    wf.nAvgBytesPerSec = REC_AUDIO_RATE * 2;

    std::vector<int16_t> zeros;
    ULONGLONG last_post_tick = 0;
    int last_posted_status = -1;
    bool posted_pause_zero = false;

    auto maybe_post = [&](bool force, bool paused) {
      if (tl.failed) {
        if (last_posted_status != REC_MIC_STATUS_LOST) {
          last_post_tick = GetTickCount64();
          last_posted_status = REC_MIC_STATUS_LOST;
          rec_post_mic_level(0.0, REC_MIC_STATUS_LOST);
        }
        return;
      }
      if (paused) {
        if (!posted_pause_zero || mon.status != last_posted_status) {
          posted_pause_zero = true;
          last_post_tick = GetTickCount64();
          last_posted_status = mon.status;
          rec_post_mic_level(0.0, mon.status);
        }
        return;
      }
      posted_pause_zero = false;
      ULONGLONG now = GetTickCount64();
      if (force || mon.status != last_posted_status || now - last_post_tick >= 83) {
        last_post_tick = now;
        last_posted_status = mon.status;
        rec_post_mic_level(mon.level, mon.status);
      }
    };

    while (WaitForSingleObject(self->stop_ev, 0) == WAIT_TIMEOUT && !tl.failed) {
      ComPtr<IMMDeviceEnumerator> enumerator;
      ComPtr<IMMDevice> dev;
      ComPtr<IAudioClient> cap_client;
      ComPtr<IAudioCaptureClient> cap;
      bool opened = false;

      if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
        HRESULT hr = E_FAIL;
        const std::wstring &target_id = !self->locked_mic_id.empty() ? self->locked_mic_id : self->mic_id;
        if (!target_id.empty()) {
          hr = enumerator->GetDevice(target_id.c_str(), &dev);
        } else {
          hr = enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &dev);
        }
        if (SUCCEEDED(hr) && dev) {
          if (self->locked_mic_id.empty()) {
            LPWSTR wid = NULL;
            if (SUCCEEDED(dev->GetId(&wid)) && wid) {
              self->locked_mic_id = wid;
              CoTaskMemFree(wid);
            }
          }
          if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&cap_client)) &&
              SUCCEEDED(cap_client->Initialize(
                  AUDCLNT_SHAREMODE_SHARED,
                  AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                  1000000, 0, &wf, NULL)) &&
              SUCCEEDED(cap_client->GetService(IID_PPV_ARGS(&cap))) &&
              SUCCEEDED(cap_client->Start())) {
            opened = true;
          }
        }
      }

      if (!opened) {
        if (cap_client) { cap_client->Stop(); cap_client->Reset(); }
        cap.Reset();
        cap_client.Reset();
        dev.Reset();
        enumerator.Reset();
        bool paused = false;
        int64_t rms = self->current_rec_ms(&paused);
        rec_mic_monitor_mark_lost(&mon, rms);
        maybe_post(true, paused);
        if (WaitForSingleObject(self->stop_ev, 1000) != WAIT_TIMEOUT) break;
        continue;
      }

      ULONGLONG open_tick = GetTickCount64();
      ULONGLONG last_pkt_tick = open_tick;
      bool got_pkt_this_open = false;
      bool dev_lost = false;
      while (WaitForSingleObject(self->stop_ev, 10) == WAIT_TIMEOUT && !tl.failed) {
        bool paused = false;
        bool frozen = false;
        LONGLONG pt = 0;
        LONGLONG resume_t = 0;
        LONGLONG now_t = 0;
        int64_t rec_ms = self->current_rec_ms(&paused, &frozen, &pt, &resume_t, &now_t);
        UINT32 pkt_len = 0;
        HRESULT hr = cap->GetNextPacketSize(&pkt_len);
        if (FAILED(hr)) {
          dev_lost = true;
          break;
        }
        while (pkt_len > 0) {
          BYTE *data = NULL;
          UINT32 num_frames = 0;
          DWORD flags = 0;
          UINT64 qpc_pos = 0;
          hr = cap->GetBuffer(&data, &num_frames, &flags, NULL, &qpc_pos);
          if (FAILED(hr)) {
            dev_lost = true;
            break;
          }
          got_pkt_this_open = true;
          last_pkt_tick = GetTickCount64();
          rec_ms = self->current_rec_ms(&paused, &frozen, &pt, &resume_t, &now_t);
          if (!paused && !frozen && num_frames > 0) {
            const int16_t *samples = NULL;
            if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
              if (zeros.size() < num_frames) zeros.assign(num_frames, 0);
              samples = zeros.data();
            } else {
              samples = (const int16_t *)data;
            }
            UINT32 keep_frames = num_frames;
            bool drop_pkt = false;
            int64_t fallback_us = rec_ms * 1000LL;
            int64_t pts_us = fallback_us;
            if ((flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) == 0 && qpc_pos > 0 && self->qpf > 0) {
              int64_t qpc_hns = (int64_t)qpc_pos;
              if (resume_t > 0) {
                int64_t resume_hns = rec_ticks_to_hns(resume_t, self->qpf);
                int64_t skip_f = 0, keep_f = 0, adj_hns = qpc_hns;
                if (!rec_trim_pause_packet_hns((int64_t)num_frames, REC_AUDIO_RATE, qpc_hns, resume_hns,
                                               &skip_f, &keep_f, &adj_hns)) {
                  drop_pkt = true;
                } else {
                  samples += skip_f;
                  keep_frames = (UINT32)keep_f;
                  qpc_hns = adj_hns;
                }
              }
              if (!drop_pkt) {
                int64_t start_hns = rec_ticks_to_hns(self->t_start, self->qpf);
                int64_t paused_hns = rec_ticks_to_hns(pt, self->qpf);
                int64_t raw_pts_us = (qpc_hns - start_hns - paused_hns) / 10LL;
                pts_us = rec_clamp_mic_pts_us(raw_pts_us, fallback_us);
              }
            } else if (resume_t > 0 && self->qpf > 0) {
              int64_t now_hns = rec_ticks_to_hns(now_t, self->qpf);
              int64_t resume_hns = rec_ticks_to_hns(resume_t, self->qpf);
              int64_t pkt_dur_hns = ((int64_t)num_frames * 10000000LL) / REC_AUDIO_RATE;
              if (rec_drop_untimed_after_resume_hns(now_hns, resume_hns, pkt_dur_hns)) {
                drop_pkt = true;
              }
            }
            if (!drop_pkt && keep_frames > 0) {
              if (rec_mic_timeline_write(&tl, pts_us, samples, (size_t)keep_frames) < 0) {
                tl.failed = 1;
                rec_mic_monitor_mark_lost(&mon, rec_ms);
                last_posted_status = REC_MIC_STATUS_LOST;
                rec_post_mic_level(0.0, REC_MIC_STATUS_LOST);
              } else {
                rec_mic_monitor_on_packet(&mon, rec_ms, samples, (size_t)keep_frames, 0);
                maybe_post(false, false);
              }
            }
          }
          cap->ReleaseBuffer(num_frames);
          if (tl.failed) break;
          if (FAILED(cap->GetNextPacketSize(&pkt_len))) {
            dev_lost = true;
            break;
          }
        }
        if (dev_lost || tl.failed) break;
        ULONGLONG now_tick = GetTickCount64();
        int64_t tick_ms = self->current_rec_ms(&paused, &frozen);
        if (paused || frozen) {
          open_tick = now_tick;
          last_pkt_tick = now_tick;
        }
        rec_mic_monitor_tick(&mon, tick_ms, (paused || frozen) ? 1 : 0);
        maybe_post(false, paused || frozen);
        if (!paused && !frozen &&
            (got_pkt_this_open ? (now_tick - last_pkt_tick) : (now_tick - open_tick)) >= (ULONGLONG)REC_MIC_LOST_MS) {
          /* No packets for REC_MIC_LOST_MS even without explicit WASAPI error: keep retrying locked_mic_id. */
          dev_lost = true;
          break;
        }
      }

      if (cap_client) { cap_client->Stop(); cap_client->Reset(); }
      cap.Reset();
      cap_client.Reset();
      dev.Reset();
      enumerator.Reset();
      if (tl.failed) break;
      if (dev_lost && WaitForSingleObject(self->stop_ev, 0) == WAIT_TIMEOUT) {
        bool paused = false;
        rec_mic_monitor_mark_lost(&mon, self->current_rec_ms(&paused));
        maybe_post(true, paused);
        if (WaitForSingleObject(self->stop_ev, 1000) != WAIT_TIMEOUT) break;
      }
    }

    int64_t pad_ms = (int64_t)InterlockedCompareExchange64(&self->stop_pad_ms, 0, 0);
    if (pad_ms < 0) pad_ms = self->current_rec_ms();
    if (!tl.failed && !rec_mic_timeline_pad_to_ms(&tl, pad_ms)) tl.failed = 1;
    if (fclose(fp) != 0) tl.failed = 1;
    self->had_data = (tl.written_frames > 0 && !tl.failed);
    self->had_sound = tl.failed ? 0 : mon.had_sound;
    self->lost_at_ms = (tl.failed && mon.lost_at_ms < 0) ? 0 : mon.lost_at_ms;
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
  }

  void start(const std::wstring &path, const std::wstring &dev_id, LONGLONG qpf_v, LONGLONG t_start_v,
             RecPauseClock *pclock) {
    mic_path = path;
    mic_id = dev_id;
    locked_mic_id.clear();
    qpf = qpf_v;
    t_start = t_start_v;
    pause_clock = pclock;
    InterlockedExchange64(&stop_pad_ms, -1);
    had_data = false;
    had_sound = 1;
    lost_at_ms = -1;
    stop_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    thread = CreateThread(NULL, 0, mic_proc, this, 0, NULL);
    active = (thread != NULL);
    if (!active) stop(-1);
  }

  void stop(int64_t final_recorded_ms) {
    InterlockedExchange64(&stop_pad_ms, final_recorded_ms);
    if (stop_ev) SetEvent(stop_ev);
    if (thread) {
      WaitForSingleObject(thread, INFINITE);
      CloseHandle(thread);
      thread = NULL;
    }
    if (stop_ev) {
      CloseHandle(stop_ev);
      stop_ev = NULL;
    }
    active = false;
  }
};

// Ref-counted owner of a WGC capture frame: calls IClosable::Close() only when BOTH FrameArrived and rec_worker
// have finished with the surface, preventing premature surface reclamation mid-encode on high-Hz monitors.
struct WgcFrameHold {
  ComPtr<WGC::IDirect3D11CaptureFrame> frame;
  explicit WgcFrameHold(const ComPtr<WGC::IDirect3D11CaptureFrame> &f) : frame(f) {}
  ~WgcFrameHold() {
    ComPtr<ABI::Windows::Foundation::IClosable> c;
    if (frame && SUCCEEDED(frame.As(&c))) c->Close();
  }
};

struct RecWorkerState {
  SRWLOCK lock = SRWLOCK_INIT;
  std::shared_ptr<WgcFrameHold> last_frame;
  HANDLE first_frame_ev = NULL;
  HANDLE new_frame_ev = NULL;
  uint64_t frame_seq = 0;
  bool got_frame = false;
  bool stopped = false;
  RecWorkerState() {
    first_frame_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    new_frame_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
  }
  ~RecWorkerState() {
    if (first_frame_ev) CloseHandle(first_frame_ev);
    if (new_frame_ev) CloseHandle(new_frame_ev);
  }
  void stop() {
    std::shared_ptr<WgcFrameHold> old;
    AcquireSRWLockExclusive(&lock);
    stopped = true;
    old.swap(last_frame);
    ReleaseSRWLockExclusive(&lock);
  }
};

static void rec_trace_vram(const char *tag, ID3D11Device *dev) {
  if (!getenv("PINSHOT_REC_MEM")) return;
  ComPtr<IDXGIFactory4> fac;
  ComPtr<IDXGIAdapter3> adp;
  if (dev) {
    ComPtr<IDXGIDevice> xd;
    ComPtr<IDXGIAdapter> a;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&xd))) && SUCCEEDED(xd->GetAdapter(&a))) a.As(&adp);
  }
  if (!adp && SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) {
    ComPtr<IDXGIAdapter1> a1;
    if (SUCCEEDED(fac->EnumAdapters1(0, &a1))) a1.As(&adp);
  }
  if (adp) {
    DXGI_QUERY_VIDEO_MEMORY_INFO loc = {}, non = {};
    adp->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &loc);
    adp->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &non);
    fprintf(stderr, "REC_VRAM %-20s local=%.1f MB  nonlocal=%.1f MB\n", tag,
            (double)loc.CurrentUsage / (1024.0 * 1024.0), (double)non.CurrentUsage / (1024.0 * 1024.0));
    fflush(stderr);
  }
}

static std::wstring make_temp_master_path() {
  wchar_t tmp[MAX_PATH] = {};
  GetTempPathW(MAX_PATH, tmp);
  wchar_t out[MAX_PATH] = {};
  swprintf_s(out, L"%lsPinShot_rec_%lu_%llu.mp4", tmp, (unsigned long)GetCurrentProcessId(),
             (unsigned long long)GetTickCount64());
  return out;
}

static DWORD WINAPI rec_worker(LPVOID arg) {
  LONG my_session = (LONG)(intptr_t)arg;
  MmcssGuard mmcss(L"Capture");
  HRESULT ro_hr = RoInitialize(RO_INIT_MULTITHREADED);
  timeBeginPeriod(1);

  int rx = R.x - R.mx;
  int ry = R.y - R.my;
  int rw = R.w;
  int rh = R.h;
  int mw = R.mw;
  int mh = R.mh;
  HMONITOR mon = R.mon;
  int fps = R.fps;
  int cursor = R.cursor;
  bool want_audio = (R.want_audio != 0);
  bool want_mic = (R.want_mic != 0);
  std::wstring mic_id = R.mic_id;
  std::wstring master_path = make_temp_master_path();
  std::wstring mic_path = master_path;
  if (mic_path.size() >= 4) {
    mic_path.replace(mic_path.size() - 4, 4, L".pcm");
  } else {
    mic_path += L".pcm";
  }

  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  ComPtr<WD3D::IDirect3DDevice> rt_dev;
  ComPtr<ID3D11ComputeShader> to_srgb;
  ComPtr<ID3D11Buffer> to_srgb_k;
  bool srgb_is_bgra = true;

  D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
  HRESULT dhr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
                                  D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels, 3,
                                  D3D11_SDK_VERSION, &dev, NULL, &ctx);
  if (FAILED(dhr)) {
    dhr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 3,
                            D3D11_SDK_VERSION, &dev, NULL, &ctx);
  }

  float sdr_white = 1.0f;
  bool is_hdr = false;
  ComPtr<WGC::IDirect3D11CaptureFramePool> pool;
  ComPtr<WGC::IGraphicsCaptureSession> session;
  EventRegistrationToken token = {};
  bool wgc_ok = false;

  std::shared_ptr<RecWorkerState> ws = std::make_shared<RecWorkerState>();

  if (dev && ctx) {
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);

    UINT bgra_supp = 0;
    dev->CheckFormatSupport(DXGI_FORMAT_B8G8R8A8_UNORM, &bgra_supp);
    srgb_is_bgra = (bgra_supp & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) != 0;

    static const char hlsl[] =
        "Texture2D<float4> src : register(t0);"
        "RWTexture2D<unorm float4> dst : register(u0);"
        "cbuffer K : register(b0) { float inv_white; uint ox; uint oy; uint pad; };"
        "float enc(float v) { v = saturate(v); return v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1.0 / 2.4) - 0.055; }"
        "[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {"
        "  uint dw, dh; dst.GetDimensions(dw, dh); if (id.x >= dw || id.y >= dh) return;"
        "  float3 c = src[uint2(id.x + ox, id.y + oy)].rgb * inv_white;"
        "  dst[id.xy] = float4(enc(c.r), enc(c.g), enc(c.b), 1.0); }";
    bool want_hdr = ps_wgc_mon_hdr(mon, &sdr_white) != 0;
    if (want_hdr) {
      ComPtr<ID3DBlob> code, errs;
      if (SUCCEEDED(D3DCompile(hlsl, sizeof hlsl - 1, "rec_srgb", NULL, NULL, "main", "cs_5_0",
                               D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errs))) {
        dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), NULL, &to_srgb);
      }
      D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
      dev->CreateBuffer(&bd, NULL, &to_srgb_k);
    }
    is_hdr = to_srgb && to_srgb_k;
    if (want_hdr && !is_hdr) {
      rec_log("rec: HDR monitor detected but sRGB compute shader failed; falling back to 8-bit capture");
    }
    if (!is_hdr) sdr_white = 1.0f;

    ComPtr<IDXGIDevice> xdev;
    ComPtr<IInspectable> insp;
    ComPtr<IGraphicsCaptureItemInterop> item_interop;
    ComPtr<WGC::IDirect3D11CaptureFramePoolStatics2> pool_statics;
    ComPtr<WGC::IGraphicsCaptureItem> item;

    if (ps_wgc_borderless_ok() && SUCCEEDED(dev.As(&xdev)) &&
        SUCCEEDED(CreateDirect3D11DeviceFromDXGIDevice(xdev.Get(), &insp)) && SUCCEEDED(insp.As(&rt_dev)) &&
        SUCCEEDED(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem).Get(),
                                         IID_PPV_ARGS(&item_interop))) &&
        SUCCEEDED(RoGetActivationFactory(
            HStringReference(RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool).Get(),
            IID_PPV_ARGS(&pool_statics))) &&
        SUCCEEDED(item_interop->CreateForMonitor(mon, IID_PPV_ARGS(&item)))) {
      xdev->SetGPUThreadPriority(7);
      ABI::Windows::Graphics::SizeInt32 sz = {mw, mh};
      auto pix_fmt = is_hdr ? ABI::Windows::Graphics::DirectX::DirectXPixelFormat_R16G16B16A16Float
                            : ABI::Windows::Graphics::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized;
      if (SUCCEEDED(pool_statics->CreateFreeThreaded(rt_dev.Get(), pix_fmt, 4, sz, &pool))) {
        auto arrived = Callback<Microsoft::WRL::Implements<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                                           ITypedEventHandler<WGC::Direct3D11CaptureFramePool *, IInspectable *>,
                                                           Microsoft::WRL::FtmBase>>(
            [ws](WGC::IDirect3D11CaptureFramePool *sender, IInspectable *) -> HRESULT {
              ComPtr<WGC::IDirect3D11CaptureFrame> latest;
              for (;;) {
                ComPtr<WGC::IDirect3D11CaptureFrame> next;
                if (FAILED(sender->TryGetNextFrame(&next)) || !next) break;
                if (latest) {
                  ComPtr<ABI::Windows::Foundation::IClosable> c;
                  if (SUCCEEDED(latest.As(&c))) c->Close();
                }
                latest = next;
              }
              if (latest) {
                auto hold = std::make_shared<WgcFrameHold>(latest);
                std::shared_ptr<WgcFrameHold> old;
                AcquireSRWLockExclusive(&ws->lock);
                if (!ws->stopped) {
                  old.swap(ws->last_frame);
                  ws->last_frame = hold;
                  ws->frame_seq++;
                  ws->got_frame = true;
                }
                ReleaseSRWLockExclusive(&ws->lock);
                SetEvent(ws->first_frame_ev);
                SetEvent(ws->new_frame_ev);
              }
              return S_OK;
            });
        if (SUCCEEDED(pool->add_FrameArrived(arrived.Get(), &token)) &&
            SUCCEEDED(pool->CreateCaptureSession(item.Get(), &session))) {
          ComPtr<WGC::IGraphicsCaptureSession2> s2;
          if (SUCCEEDED(session.As(&s2))) s2->put_IsCursorCaptureEnabled(cursor ? TRUE : FALSE);
          ComPtr<IPsGraphicsCaptureSession5> s5;
          if (fps > 30 && SUCCEEDED(session.As(&s5))) {
            // Unlock Win11 24H2+'s 16ms (60Hz) default WGC throttle: 1ms for >60fps (90/120fps), 7ms for 60fps.
            ABI::Windows::Foundation::TimeSpan min_iv = {fps > 60 ? 10000LL : 70000LL};
            s5->put_MinUpdateInterval(min_iv);
          }
          ComPtr<WGC::IGraphicsCaptureSession3> s3;
          if (SUCCEEDED(session.As(&s3)) && SUCCEEDED(s3->put_IsBorderRequired(FALSE)) &&
              SUCCEEDED(session->StartCapture())) {
            wgc_ok = true;
          }
        }
      }
    }
  }

  if (wgc_ok) WaitForSingleObject(ws->first_frame_ev, 500);

  ComPtr<ID3D11Texture2D> hdr_srgb_tex;
  ComPtr<ID3D11UnorderedAccessView> hdr_srgb_uav;
  ComPtr<ID3D11Texture2D> hdr_half_copy;
  ComPtr<ID3D11Texture2D> staging_tex;

  auto prepare_hdr_srgb = [&](ID3D11Texture2D *src_fp16) -> ID3D11Texture2D * {
    if (!hdr_srgb_tex) {
      D3D11_TEXTURE2D_DESC od = {};
      od.Width = (UINT)rw;
      od.Height = (UINT)rh;
      od.MipLevels = 1;
      od.ArraySize = 1;
      od.Format = srgb_is_bgra ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
      od.SampleDesc.Count = 1;
      od.Usage = D3D11_USAGE_DEFAULT;
      od.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
      if (FAILED(dev->CreateTexture2D(&od, NULL, &hdr_srgb_tex)) ||
          FAILED(dev->CreateUnorderedAccessView(hdr_srgb_tex.Get(), NULL, &hdr_srgb_uav))) {
        hdr_srgb_tex.Reset();
        hdr_srgb_uav.Reset();
        return NULL;
      }
    }
    ComPtr<ID3D11ShaderResourceView> srv;
    uint32_t ox = (uint32_t)rx, oy = (uint32_t)ry;
    if (FAILED(dev->CreateShaderResourceView(src_fp16, NULL, &srv))) {
      if (!hdr_half_copy) {
        D3D11_TEXTURE2D_DESC sd = {};
        src_fp16->GetDesc(&sd);
        D3D11_TEXTURE2D_DESC hd = {};
        hd.Width = (UINT)rw;
        hd.Height = (UINT)rh;
        hd.MipLevels = 1;
        hd.ArraySize = 1;
        hd.Format = sd.Format;
        hd.SampleDesc.Count = 1;
        hd.Usage = D3D11_USAGE_DEFAULT;
        hd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&hd, NULL, &hdr_half_copy))) return NULL;
      }
      D3D11_BOX box = {(UINT)rx, (UINT)ry, 0, (UINT)(rx + rw), (UINT)(ry + rh), 1};
      ctx->CopySubresourceRegion(hdr_half_copy.Get(), 0, 0, 0, 0, src_fp16, 0, &box);
      ox = oy = 0;
      if (FAILED(dev->CreateShaderResourceView(hdr_half_copy.Get(), NULL, &srv))) return NULL;
    }
    if (!hdr_convert_gpu(ctx.Get(), to_srgb.Get(), to_srgb_k.Get(), srv.Get(), hdr_srgb_uav.Get(),
                         sdr_white, ox, oy, rw, rh, 1)) return NULL;
    return hdr_srgb_tex.Get();
  };

  auto read_cpu_srgb = [&](ID3D11Texture2D *tex, int sx, int sy, std::vector<uint8_t> &out_buf, int &out_pitch,
                           bool &out_bgra) -> bool {
    D3D11_TEXTURE2D_DESC sd = {};
    tex->GetDesc(&sd);
    if (!staging_tex) {
      D3D11_TEXTURE2D_DESC td = {};
      td.Width = (UINT)rw;
      td.Height = (UINT)rh;
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = sd.Format;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_STAGING;
      td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      if (FAILED(dev->CreateTexture2D(&td, NULL, &staging_tex))) return false;
    }
    if (sx == 0 && sy == 0 && (int)sd.Width == rw && (int)sd.Height == rh) {
      ctx->CopyResource(staging_tex.Get(), tex);
    } else {
      D3D11_BOX box = {(UINT)sx, (UINT)sy, 0, (UINT)(sx + rw), (UINT)(sy + rh), 1};
      ctx->CopySubresourceRegion(staging_tex.Get(), 0, 0, 0, 0, tex, 0, &box);
    }
    D3D11_MAPPED_SUBRESOURCE mp = {};
    if (FAILED(ctx->Map(staging_tex.Get(), 0, D3D11_MAP_READ, 0, &mp))) return false;
    out_pitch = rw * 4;
    out_buf.resize((size_t)out_pitch * rh);
    for (int y = 0; y < rh; y++) {
      memcpy(out_buf.data() + (size_t)y * out_pitch, (const uint8_t *)mp.pData + (size_t)y * mp.RowPitch, (size_t)out_pitch);
    }
    ctx->Unmap(staging_tex.Get(), 0);
    out_bgra = (sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM);
    return true;
  };

  HDC gdi_mem = NULL;
  HBITMAP gdi_bmp = NULL;
  HGDIOBJ gdi_old = NULL;
  void *gdi_bits = NULL;
  auto capture_gdi = [&](const uint8_t *&out_px, int &out_pitch, bool &out_bgra) -> bool {
    HDC screen = GetDC(NULL);
    if (!screen) return false;
    if (!gdi_mem) {
      gdi_mem = CreateCompatibleDC(screen);
      BITMAPINFO bi = {};
      bi.bmiHeader.biSize = sizeof bi.bmiHeader;
      bi.bmiHeader.biWidth = rw;
      bi.bmiHeader.biHeight = -rh;
      bi.bmiHeader.biPlanes = 1;
      bi.bmiHeader.biBitCount = 32;
      bi.bmiHeader.biCompression = BI_RGB;
      gdi_bmp = gdi_mem ? CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &gdi_bits, NULL, 0) : NULL;
      if (gdi_bmp && gdi_bits) gdi_old = SelectObject(gdi_mem, gdi_bmp);
    }
    bool ok = false;
    if (gdi_old && BitBlt(gdi_mem, 0, 0, rw, rh, screen, R.x, R.y, SRCCOPY)) {
      if (cursor) {
        CURSORINFO ci = {};
        ci.cbSize = sizeof ci;
        if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING)) {
          ICONINFO ii = {};
          if (GetIconInfo(ci.hCursor, &ii)) {
            DrawIconEx(gdi_mem, ci.ptScreenPos.x - R.x - (int)ii.xHotspot, ci.ptScreenPos.y - R.y - (int)ii.yHotspot,
                       ci.hCursor, 0, 0, 0, NULL, DI_NORMAL);
            if (ii.hbmMask) DeleteObject(ii.hbmMask);
            if (ii.hbmColor) DeleteObject(ii.hbmColor);
          }
        }
      }
      GdiFlush();
      out_px = (const uint8_t *)gdi_bits;
      out_pitch = rw * 4;
      out_bgra = true;
      ok = true;
    }
    ReleaseDC(NULL, screen);
    return ok;
  };
  auto free_gdi = [&]() {
    if (gdi_mem && gdi_old) SelectObject(gdi_mem, gdi_old);
    if (gdi_bmp) DeleteObject(gdi_bmp);
    if (gdi_mem) DeleteDC(gdi_mem);
    gdi_mem = NULL;
    gdi_bmp = NULL;
    gdi_old = NULL;
    gdi_bits = NULL;
  };

  float dpi_scale = 1.0f;
  {
    UINT dx = 96, dy = 96;
    if (SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx >= 48 && dx <= 480) {
      dpi_scale = (float)dx / 96.0f;
    }
  }

  struct ClickGlassCb {
    uint32_t rw, rh, ox, oy;
    uint32_t src_w, src_h, dx0, dy0;
    uint32_t dx1, dy1, count;
    float scale;
    float clicks[REC_CLICK_MAX][4];
  };
  ComPtr<ID3D11ComputeShader> click_cs;
  ComPtr<ID3D11Buffer> click_cb;
  ComPtr<ID3D11SamplerState> click_lin;
  ComPtr<ID3D11Texture2D> click_out_tex;
  ComPtr<ID3D11UnorderedAccessView> click_out_uav;
  ComPtr<ID3D11Texture2D> click_src_copy;
  bool click_gpu_tried = false;
  std::vector<uint8_t> cpu_fx_buf;

  auto apply_click_glass_gpu = [&](ID3D11Texture2D *rgb_tex, int sx, int sy,
                                   const RecClickEvent *clicks, int n_clicks) -> ID3D11Texture2D * {
    int dx0 = 0, dy0 = 0, dx1 = 0, dy1 = 0;
    if (!dev || !ctx || !rgb_tex || !rec_click_dirty_rect(clicks, n_clicks, dpi_scale, rw, rh, &dx0, &dy0, &dx1, &dy1))
      return NULL;
    if (!click_gpu_tried) {
      click_gpu_tried = true;
      static const char kClickGlassHlsl[] =
          "Texture2D<float4> src : register(t0);"
          "SamplerState lin : register(s0);"
          "RWTexture2D<unorm float4> dst : register(u0);"
          "cbuffer K : register(b0) {"
          "  uint rw; uint rh; uint ox; uint oy;"
          "  uint src_w; uint src_h; uint dx0; uint dy0;"
          "  uint dx1; uint dy1; uint count; float scale;"
          "  float4 clicks[8];"
          "};"
          "[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {"
          "  uint gx = dx0 + id.x; uint gy = dy0 + id.y;"
          "  if (gx >= dx1 || gy >= dy1) return;"
          "  float2 p = float2((float)gx + 0.5, (float)gy + 0.5);"
          "  float2 disp = float2(0.0, 0.0);"
          "  float spec = 0.0; float trough = 0.0; float warm = 0.0; float cool = 0.0;"
          "  for (uint i = 0; i < count; i++) {"
          "    float4 c = clicks[i];"
          "    float t = c.z / 0.54;"
          "    if (t < 0.0 || t >= 1.0) continue;"
          "    float omt = 1.0 - t;"
          "    float ease = 1.0 - omt * omt * omt;"
          "    float env = omt * omt * smoothstep(0.0, 0.05, t);"
          "    float2 dv = p - c.xy;"
          "    float d = length(dv);"
          "    float2 dir = dv / max(d, 0.001);"
          "    float R = (5.0 + 50.0 * ease) * scale;"
          "    float W = (9.5 + 6.5 * ease) * scale;"
          "    float sd = (d - R) / W;"
          "    float crest = exp(-sd * sd * 2.6);"
          "    float w1 = -sd * crest * env;"
          "    float R2 = R * 0.58;"
          "    float sd2 = (d - R2) / (W * 0.72);"
          "    float crest2 = exp(-sd2 * sd2 * 3.0);"
          "    float is_r = step(1.5, c.w);"
          "    float is_m = step(0.5, c.w) * (1.0 - is_r);"
          "    float w2 = -sd2 * crest2 * env * lerp(0.28, 0.62, is_r);"
          "    disp += dir * (w1 + w2) * 15.0 * scale;"
          "    float lit = dot(dir, normalize(float2(-0.62, -0.78)));"
          "    spec += (crest + crest2 * 0.55) * env * (0.20 + 0.34 * max(0.0, lit));"
          "    trough += (crest + crest2 * 0.40) * env * (0.12 + 0.16 * max(0.0, -lit));"
          "    warm += (crest + crest2) * env * is_r;"
          "    cool += (crest + crest2) * env * is_m;"
          "  }"
          "  float2 inv_src = 1.0 / float2((float)src_w, (float)src_h);"
          "  float2 off = float2((float)ox, (float)oy);"
          "  float2 lo = float2(0.5, 0.5);"
          "  float2 hi = float2((float)rw - 0.5, (float)rh - 0.5);"
          "  float2 qr = clamp(p + disp * 1.28, lo, hi);"
          "  float2 qg = clamp(p + disp, lo, hi);"
          "  float2 qb = clamp(p + disp * 0.72, lo, hi);"
          "  float3 col;"
          "  col.r = src.SampleLevel(lin, (qr + off) * inv_src, 0).r;"
          "  col.g = src.SampleLevel(lin, (qg + off) * inv_src, 0).g;"
          "  col.b = src.SampleLevel(lin, (qb + off) * inv_src, 0).b;"
          "  float bg_l = dot(col, float3(0.299, 0.587, 0.114));"
          "  float wm = saturate(warm * 1.4);"
          "  float cm = saturate(cool * 1.4);"
          "  float3 tint = lerp(float3(0.92, 0.97, 1.0), float3(1.0, 0.80, 0.42), wm);"
          "  tint = lerp(tint, float3(0.76, 1.0, 0.88), cm * (1.0 - wm));"
          "  col += tint * spec * lerp(0.75, 0.32, bg_l);"
          "  col -= float3(0.18, 0.22, 0.30) * trough * lerp(0.25, 0.85, bg_l);"
          "  dst[uint2(gx, gy)] = float4(saturate(col), 1.0);"
          "}";
      ComPtr<ID3DBlob> code, errs;
      if (SUCCEEDED(D3DCompile(kClickGlassHlsl, sizeof kClickGlassHlsl - 1, "rec_click_glass", NULL, NULL, "main",
                               "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errs))) {
        dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), NULL, &click_cs);
      }
      D3D11_BUFFER_DESC bd = {sizeof(ClickGlassCb), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER,
                              D3D11_CPU_ACCESS_WRITE, 0, 0};
      dev->CreateBuffer(&bd, NULL, &click_cb);
      D3D11_SAMPLER_DESC sd = {};
      sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
      sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
      dev->CreateSamplerState(&sd, &click_lin);
      D3D11_TEXTURE2D_DESC od = {};
      od.Width = (UINT)rw;
      od.Height = (UINT)rh;
      od.MipLevels = 1;
      od.ArraySize = 1;
      od.Format = srgb_is_bgra ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
      od.SampleDesc.Count = 1;
      od.Usage = D3D11_USAGE_DEFAULT;
      od.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
      if (SUCCEEDED(dev->CreateTexture2D(&od, NULL, &click_out_tex))) {
        dev->CreateUnorderedAccessView(click_out_tex.Get(), NULL, &click_out_uav);
      }
    }
    if (!click_cs || !click_cb || !click_lin || !click_out_tex || !click_out_uav) return NULL;

    D3D11_TEXTURE2D_DESC rd = {};
    rgb_tex->GetDesc(&rd);
    DXGI_FORMAT out_fmt = srgb_is_bgra ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    bool full_dispatch = (rd.Format != out_fmt);
    if (!full_dispatch) {
      D3D11_BOX box = {(UINT)sx, (UINT)sy, 0, (UINT)(sx + rw), (UINT)(sy + rh), 1};
      ctx->CopySubresourceRegion(click_out_tex.Get(), 0, 0, 0, 0, rgb_tex, 0, &box);
    } else {
      dx0 = 0;
      dy0 = 0;
      dx1 = rw;
      dy1 = rh;
    }

    ComPtr<ID3D11ShaderResourceView> srv;
    uint32_t ox = (uint32_t)sx, oy = (uint32_t)sy;
    uint32_t src_w = rd.Width, src_h = rd.Height;
    if (FAILED(dev->CreateShaderResourceView(rgb_tex, NULL, &srv))) {
      if (!click_src_copy) {
        D3D11_TEXTURE2D_DESC cd = {};
        cd.Width = (UINT)rw;
        cd.Height = (UINT)rh;
        cd.MipLevels = 1;
        cd.ArraySize = 1;
        cd.Format = rd.Format;
        cd.SampleDesc.Count = 1;
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&cd, NULL, &click_src_copy))) return NULL;
      }
      D3D11_BOX box = {(UINT)sx, (UINT)sy, 0, (UINT)(sx + rw), (UINT)(sy + rh), 1};
      ctx->CopySubresourceRegion(click_src_copy.Get(), 0, 0, 0, 0, rgb_tex, 0, &box);
      ox = oy = 0;
      src_w = (uint32_t)rw;
      src_h = (uint32_t)rh;
      if (FAILED(dev->CreateShaderResourceView(click_src_copy.Get(), NULL, &srv))) return NULL;
    }

    D3D11_MAPPED_SUBRESOURCE mp = {};
    if (FAILED(ctx->Map(click_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) return NULL;
    ClickGlassCb cb = {};
    cb.rw = (uint32_t)rw;
    cb.rh = (uint32_t)rh;
    cb.ox = ox;
    cb.oy = oy;
    cb.src_w = src_w;
    cb.src_h = src_h;
    cb.dx0 = (uint32_t)dx0;
    cb.dy0 = (uint32_t)dy0;
    cb.dx1 = (uint32_t)dx1;
    cb.dy1 = (uint32_t)dy1;
    cb.count = (uint32_t)n_clicks;
    cb.scale = dpi_scale;
    for (int i = 0; i < n_clicks && i < REC_CLICK_MAX; i++) {
      cb.clicks[i][0] = clicks[i].x;
      cb.clicks[i][1] = clicks[i].y;
      cb.clicks[i][2] = clicks[i].age_s;
      cb.clicks[i][3] = (float)clicks[i].button;
    }
    memcpy(mp.pData, &cb, sizeof cb);
    ctx->Unmap(click_cb.Get(), 0);

    ID3D11ShaderResourceView *srvs[1] = {srv.Get()};
    ID3D11SamplerState *samps[1] = {click_lin.Get()};
    ID3D11UnorderedAccessView *uavs[1] = {click_out_uav.Get()};
    ID3D11Buffer *cbs[1] = {click_cb.Get()};
    ctx->CSSetShader(click_cs.Get(), NULL, 0);
    ctx->CSSetConstantBuffers(0, 1, cbs);
    ctx->CSSetShaderResources(0, 1, srvs);
    ctx->CSSetSamplers(0, 1, samps);
    ctx->CSSetUnorderedAccessViews(0, 1, uavs, NULL);
    ctx->Dispatch((UINT)((dx1 - dx0 + 15) / 16), (UINT)((dy1 - dy0 + 15) / 16), 1);
    ID3D11ShaderResourceView *null_srv[1] = {NULL};
    ID3D11UnorderedAccessView *null_uav[1] = {NULL};
    ctx->CSSetShaderResources(0, 1, null_srv);
    ctx->CSSetUnorderedAccessViews(0, 1, null_uav, NULL);
    return click_out_tex.Get();
  };

  std::vector<uint8_t> preview;
  bool preview_captured = false;
  Mp4Encoder mp4;
  bool enc_ok = mp4.open(wgc_ok ? dev.Get() : NULL, NULL, master_path, rw, rh, fps, want_audio);
  if (enc_ok && mp4.fps > 0) fps = mp4.fps;
  if (!enc_ok) {
    if (pool) pool->remove_FrameArrived(token);
    ComPtr<ABI::Windows::Foundation::IClosable> c;
    if (session && SUCCEEDED(session.As(&c))) c->Close();
    if (pool && SUCCEEDED(pool.As(&c))) c->Close();
    ws->stop();
    timeEndPeriod(1);
    mf_end();
    if (SUCCEEDED(ro_hr)) RoUninitialize();
    InterlockedExchange(&R.running, 0);
    rec_post("error", 0, 0, 0, 0, 0, 0, "", L"", "无法初始化视频编码器");
    return 0;
  }

  LARGE_INTEGER qpf, t_start, t_now;
  QueryPerformanceFrequency(&qpf);
  QueryPerformanceCounter(&t_start);
  RecPauseClock pause_clock;
  LONGLONG paused_ticks = 0;
  bool was_paused = false;

  SysAudioPump audio_pump;
  if (mp4.has_audio) {
    audio_pump.start(&mp4, &pause_clock, qpf.QuadPart);
  }
  MicAudioPump mic_pump;
  if (want_mic) {
    mic_pump.start(mic_path, mic_id, qpf.QuadPart, t_start.QuadPart, &pause_clock);
  }
  int live_audio_mask = (mp4.has_audio ? 1 : 0) | (mic_pump.active ? 2 : 0);

  int64_t slot = 0;
  int frames = 0;
  int64_t last_report_ms = -1000;
  int64_t last_elapsed_ms = 0;
  int64_t last_frame_ms = 0;
  int consecutive_write_fails = 0;
  bool write_failed_stop = false;
  std::vector<uint8_t> cpu_bgra;
  uint64_t last_shaded_seq = 0;
  uint64_t last_encoded_seq = 0;
  ID3D11Texture2D *cached_hdr_srgb = NULL;

  HANDLE pace_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  HANDLE wait_handles[2] = {R.wake_ev, pace_timer};
  HANDLE grace_handles[2] = {R.wake_ev, ws->new_frame_ev};

  rec_trace_vram("rec_start", dev.Get());
  rec_post("recording", 0, 0, 0, 0, 0, live_audio_mask, mp4.codec_name.c_str(), L"", "");

  while (InterlockedCompareExchange(&R.stop_req, 0, 0) == 0) {
    bool paused = InterlockedCompareExchange(&R.pause_req, 0, 0) != 0;
    QueryPerformanceCounter(&t_now);
    if (paused) {
      if (!was_paused) {
        was_paused = true;
        pause_clock.set_paused(true, t_now.QuadPart);
        rec_post("paused", last_elapsed_ms, frames, 0, 0, 0, live_audio_mask, mp4.codec_name.c_str(), L"", "");
      }
      WaitForSingleObject(R.wake_ev, 60);
      continue;
    } else if (was_paused) {
      was_paused = false;
      pause_clock.set_paused(false, t_now.QuadPart);
      bool dummy_p = false, dummy_f = false;
      LONGLONG dummy_r = 0;
      pause_clock.snapshot(t_now.QuadPart, dummy_p, dummy_f, paused_ticks, dummy_r);
      rec_post("recording", last_elapsed_ms, frames, 0, 0, 0, live_audio_mask, mp4.codec_name.c_str(), L"", "");
    }

    LONGLONG elapsed_ticks = t_now.QuadPart - t_start.QuadPart - paused_ticks;
    if (elapsed_ticks < 0) elapsed_ticks = 0;
    int64_t elapsed_hns = rec_ticks_to_hns(elapsed_ticks, qpf.QuadPart);
    int64_t elapsed_ms = elapsed_hns / 10000LL;
    last_elapsed_ms = elapsed_ms;

    LONGLONG next_slot_hns = (slot * 10000000LL) / fps;
    if (elapsed_hns < next_slot_hns) {
      LONGLONG rem_hns = next_slot_hns - elapsed_hns;
      if (pace_timer && rem_hns >= 4000LL) {
        LARGE_INTEGER due;
        due.QuadPart = -(rem_hns > 500000LL ? 500000LL : rem_hns);
        if (SetWaitableTimer(pace_timer, &due, 0, NULL, NULL, FALSE)) {
          WaitForMultipleObjects(2, wait_handles, FALSE, 50);
        } else {
          WaitForSingleObject(R.wake_ev, 1);
        }
      } else if (rem_hns >= 10000LL) {
        DWORD wait_ms = (DWORD)(rem_hns / 10000LL);
        if (wait_ms > 50) wait_ms = 50;
        WaitForSingleObject(R.wake_ev, wait_ms);
      } else {
        SwitchToThread();
      }
      continue;
    }

    std::shared_ptr<WgcFrameHold> fr;
    ComPtr<ID3D11Texture2D> src_tex;
    uint64_t fr_seq = 0;
    if (wgc_ok) {
      AcquireSRWLockShared(&ws->lock);
      fr = ws->last_frame;
      fr_seq = ws->frame_seq;
      ReleaseSRWLockShared(&ws->lock);
      if (fr_seq == last_encoded_seq && ws->new_frame_ev && elapsed_hns - next_slot_hns < 20000LL) {
        ResetEvent(ws->new_frame_ev);
        AcquireSRWLockShared(&ws->lock);
        fr = ws->last_frame;
        fr_seq = ws->frame_seq;
        ReleaseSRWLockShared(&ws->lock);
        if (fr_seq == last_encoded_seq) {
          WaitForMultipleObjects(2, grace_handles, FALSE, fps > 60 ? 2 : 3);
          AcquireSRWLockShared(&ws->lock);
          fr = ws->last_frame;
          fr_seq = ws->frame_seq;
          ReleaseSRWLockShared(&ws->lock);
        }
      }
      if (fr && fr->frame) {
        ComPtr<WD3D::IDirect3DSurface> surf;
        ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> acc;
        if (SUCCEEDED(fr->frame->get_Surface(&surf)) && SUCCEEDED(surf.As(&acc))) {
          acc->GetInterface(IID_PPV_ARGS(&src_tex));
        }
      }
    }

    LARGE_INTEGER click_now;
    QueryPerformanceCounter(&click_now);
    RecClickEvent clicks[REC_CLICK_MAX];
    int n_clicks = rec_draw_sample_clicks(click_now.QuadPart, qpf.QuadPart, clicks);

    LONGLONG dur_hns = 10000000LL / fps;
    bool wrote = false;
    if (mp4.gpu_path && src_tex) {
      ID3D11Texture2D *rgb_tex = src_tex.Get();
      int sx = rx, sy = ry;
      if (is_hdr) {
        if (fr_seq != last_shaded_seq || !cached_hdr_srgb) {
          cached_hdr_srgb = prepare_hdr_srgb(src_tex.Get());
          last_shaded_seq = fr_seq;
        }
        rgb_tex = cached_hdr_srgb;
        sx = 0;
        sy = 0;
      }
      if (rgb_tex) {
        if (!preview_captured) {
          int pp = 0;
          bool pbgra = true;
          std::vector<uint8_t> pbuf;
          if (read_cpu_srgb(rgb_tex, sx, sy, pbuf, pp, pbgra)) {
            build_preview_bmp(pbuf.data(), rw, rh, pp, pbgra, preview);
            preview_captured = true;
          }
          staging_tex.Reset();
        }
        ID3D11Texture2D *enc_tex = rgb_tex;
        int enc_sx = sx, enc_sy = sy;
        bool enc_keep_view = is_hdr;
        uint64_t enc_cache_seq = fr_seq;
        if (n_clicks > 0) {
          ID3D11Texture2D *fx = apply_click_glass_gpu(rgb_tex, sx, sy, clicks, n_clicks);
          if (fx) {
            enc_tex = fx;
            enc_sx = 0;
            enc_sy = 0;
            enc_keep_view = false;
            enc_cache_seq = 0;
          }
        }
        wrote = mp4.write_gpu_frame(dev.Get(), ctx.Get(), enc_tex, 0, false, enc_sx, enc_sy, rw, rh, next_slot_hns,
                                    dur_hns, enc_keep_view, enc_cache_seq);
      }
    } else {
      int pitch = 0;
      bool is_bgra = true;
      bool got = false;
      const uint8_t *px = NULL;
      if (src_tex) {
        ID3D11Texture2D *rgb_tex = src_tex.Get();
        if (is_hdr) {
          if (fr_seq != last_shaded_seq || !cached_hdr_srgb) {
            cached_hdr_srgb = prepare_hdr_srgb(src_tex.Get());
            last_shaded_seq = fr_seq;
          }
          rgb_tex = cached_hdr_srgb;
        }
        if (rgb_tex) got = read_cpu_srgb(rgb_tex, is_hdr ? 0 : rx, is_hdr ? 0 : ry, cpu_bgra, pitch, is_bgra);
        px = cpu_bgra.data();
      } else {
        got = capture_gdi(px, pitch, is_bgra);
      }
      if (got && px) {
        if (!preview_captured) {
          build_preview_bmp(px, rw, rh, pitch, is_bgra, preview);
          preview_captured = true;
        }
        const uint8_t *enc_px = px;
        if (n_clicks > 0) {
          size_t frame_bytes = (size_t)pitch * (size_t)rh;
          cpu_fx_buf.resize(frame_bytes);
          memcpy(cpu_fx_buf.data(), px, frame_bytes);
          if (rec_click_apply_rgba_cpu(px, cpu_fx_buf.data(), pitch, rw, rh, is_bgra ? 1 : 0, clicks, n_clicks,
                                       dpi_scale)) {
            enc_px = cpu_fx_buf.data();
          }
        }
        wrote = mp4.write_cpu_frame(enc_px, pitch, is_bgra, next_slot_hns, dur_hns);
      }
    }

    if (wrote) {
      last_encoded_seq = fr_seq;
      frames++;
      last_frame_ms = elapsed_ms;
      consecutive_write_fails = 0;
      slot++;
      int64_t behind_slots = (elapsed_hns - (slot * 10000000LL) / fps) * fps / 10000000LL;
      if (behind_slots > 3) slot += behind_slots - 1;
    } else {
      consecutive_write_fails++;
      if (consecutive_write_fails >= 40 && elapsed_ms - last_frame_ms >= 2000) {
        rec_log("rec: sustained frame write failure, stopping recording");
        write_failed_stop = true;
        break;
      }
      WaitForSingleObject(R.wake_ev, 5);
    }

    if (elapsed_ms - last_report_ms >= 100) {
      last_report_ms = elapsed_ms;
      int64_t shown_ms = consecutive_write_fails >= 5 ? last_frame_ms : elapsed_ms;
      rec_post("recording", shown_ms, frames, 0, 0, 0, live_audio_mask, mp4.codec_name.c_str(), L"", "");
    }
  }

  if (pace_timer) CloseHandle(pace_timer);
  QueryPerformanceCounter(&t_now);
  pause_clock.freeze(t_now.QuadPart);
  bool cancel = InterlockedCompareExchange(&R.stop_req, 0, 0) == 2;
  int64_t recorded_ms = frames > 0 ? last_frame_ms : 0;
  if (audio_pump.active) audio_pump.stop();
  bool had_mic = false;
  int mic_had_sound = 1;
  int64_t mic_lost_ms = -1;
  if (mic_pump.active) {
    mic_pump.stop(recorded_ms);
    had_mic = !cancel && !write_failed_stop && mic_pump.had_data;
    mic_had_sound = mic_pump.had_sound;
    mic_lost_ms = mic_pump.lost_at_ms;
    if (!had_mic) DeleteFileW(mic_path.c_str());
  }
  if (want_mic && !had_mic) {
    mic_had_sound = 0;
    mic_lost_ms = mic_lost_ms >= 0 ? mic_lost_ms : 0;
  }
  int final_audio_mask = (mp4.has_audio ? 1 : 0) | (had_mic ? 2 : 0);
  if (!cancel && !write_failed_stop) {
    rec_post("saving", recorded_ms, frames, 0, 0, 0, final_audio_mask, mp4.codec_name.c_str(), L"", "");
  }

  bool had_audio = mp4.has_audio;
  std::string codec_used = mp4.codec_name;
  uint64_t final_bytes = mp4.finish(cancel || write_failed_stop || frames == 0);

  if (pool) pool->remove_FrameArrived(token);
  ComPtr<ABI::Windows::Foundation::IClosable> closable;
  if (session && SUCCEEDED(session.As(&closable))) closable->Close();
  if (pool && SUCCEEDED(pool.As(&closable))) closable->Close();
  session.Reset();
  pool.Reset();
  ws->stop();
  ws.reset();
  free_gdi();

  staging_tex.Reset();
  hdr_half_copy.Reset();
  hdr_srgb_uav.Reset();
  hdr_srgb_tex.Reset();
  to_srgb_k.Reset();
  to_srgb.Reset();
  rt_dev.Reset();
  if (ctx) {
    ctx->ClearState();
    ctx->Flush();
  }
  if (dev) {
    ComPtr<IDXGIDevice3> d3;
    if (SUCCEEDED(dev.As(&d3))) d3->Trim();
  }
  ctx.Reset();
  dev.Reset();
  rec_trace_vram("rec_after_trim", NULL);

  timeEndPeriod(1);
  mf_end();
  if (SUCCEEDED(ro_hr)) RoUninitialize();

  bool kept = false;
  if (!cancel && !write_failed_stop && final_bytes > 0) {
    AcquireSRWLockExclusive(&R.lock);
    if (R.session == my_session) {
      if (!R.master_path.empty() && R.master_path != master_path) DeleteFileW(R.master_path.c_str());
      if (!R.master_mic_path.empty() && R.master_mic_path != mic_path) DeleteFileW(R.master_mic_path.c_str());
      R.master_path = master_path;
      R.master_mic_path = had_mic ? mic_path : L"";
      R.master_bytes = final_bytes;
      R.master_ms = recorded_ms;
      R.master_w = rw;
      R.master_h = rh;
      R.master_fps = fps;
      R.master_audio = final_audio_mask;
      R.master_codec = codec_used;
      R.preview_bmp.swap(preview);
      kept = true;
    }
    ReleaseSRWLockExclusive(&R.lock);
  }
  InterlockedExchange(&R.running, 0);

  if (cancel) {
    DeleteFileW(master_path.c_str());
    if (had_mic) DeleteFileW(mic_path.c_str());
    rec_post("cancelled", recorded_ms, frames, 0, 0, 0, 0, codec_used.c_str(), L"", "");
  } else if (kept) {
    rec_post_ex("recorded", recorded_ms, frames, final_bytes, final_bytes, 100, final_audio_mask, codec_used.c_str(),
                master_path, "", mic_had_sound, mic_lost_ms);
  } else {
    DeleteFileW(master_path.c_str());
    if (had_mic) DeleteFileW(mic_path.c_str());
    if (write_failed_stop || final_bytes == 0)
      rec_post("error", recorded_ms, frames, 0, 0, 0, 0, codec_used.c_str(), L"",
               write_failed_stop ? "录屏失败" : "保存录屏文件失败");
  }
  return 0;
}

struct ExportJob {
  std::wstring src, mic_path, dst;
  std::string master_codec;
  int fmt, quality, max_side, gif_fps;
  uint64_t orig_bytes;
  int64_t total_ms;
  int64_t start_ms, end_ms;
  int src_w, src_h, src_fps;
  int src_audio_mask;
  int audio_mode;
  LONG gen;
};

static int eff_audio_mode_win(int mask, int req_mode) {
  if (req_mode == REC_AUDIO_MODE_MUTE || mask == 0) return REC_AUDIO_MODE_MUTE;
  if (mask == 1) return REC_AUDIO_MODE_SYS_ONLY;
  if (mask == 2) return REC_AUDIO_MODE_MIC_ONLY;
  if (req_mode >= 0 && req_mode <= 4) return req_mode;
  return REC_AUDIO_MODE_MERGE;
}

static ComPtr<IMFSample> make_stereo_pcm_sample(const int16_t *pcm, int frames, LONGLONG pts_hns) {
  if (!pcm || frames <= 0) return nullptr;
  DWORD byte_len = (DWORD)(frames * 4);
  ComPtr<IMFMediaBuffer> buf;
  if (FAILED(MFCreateMemoryBuffer(byte_len, &buf))) return nullptr;
  BYTE *dst = NULL;
  if (FAILED(buf->Lock(&dst, NULL, NULL))) return nullptr;
  memcpy(dst, pcm, byte_len);
  buf->Unlock();
  buf->SetCurrentLength(byte_len);
  ComPtr<IMFSample> sample;
  if (FAILED(MFCreateSample(&sample))) return nullptr;
  sample->AddBuffer(buf.Get());
  sample->SetSampleTime(pts_hns);
  sample->SetSampleDuration(((LONGLONG)frames * 10000000LL) / REC_AUDIO_RATE);
  return sample;
}

static bool export_called_off(const ExportJob &job) { return InterlockedCompareExchange(&R.exp_gen, 0, 0) != job.gen; }

static bool encode_sys_audio_to_m4a(const std::wstring &src_mp4, const std::wstring &dst_m4a,
                                    int64_t s_ms, int64_t e_ms, bool trimmed, LONGLONG pts_offset_hns,
                                    const ExportJob &job) {
  ComPtr<IMFSourceReader> reader;
  if (FAILED(MFCreateSourceReaderFromURL(src_mp4.c_str(), NULL, &reader))) return false;
  reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
  reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);

  ComPtr<IMFMediaType> pcm_mt;
  MFCreateMediaType(&pcm_mt);
  pcm_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
  pcm_mt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
  pcm_mt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
  pcm_mt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, REC_AUDIO_RATE);
  pcm_mt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
  pcm_mt->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
  pcm_mt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, REC_AUDIO_RATE * 4);
  if (FAILED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, pcm_mt.Get())))
    return false;

  ComPtr<IMFAttributes> wattr;
  MFCreateAttributes(&wattr, 1);
  wattr->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
  ComPtr<IMFSinkWriter> writer;
  if (FAILED(MFCreateSinkWriterFromURL(dst_m4a.c_str(), NULL, wattr.Get(), &writer))) return false;

  ComPtr<IMFMediaType> aac_mt;
  MFCreateMediaType(&aac_mt);
  aac_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
  aac_mt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
  aac_mt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
  aac_mt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, REC_AUDIO_RATE);
  aac_mt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
  aac_mt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 16000);
  DWORD aidx = 0;
  if (FAILED(writer->AddStream(aac_mt.Get(), &aidx)) ||
      FAILED(writer->SetInputMediaType(aidx, pcm_mt.Get(), NULL)) ||
      FAILED(writer->BeginWriting())) {
    return false;
  }

  LONGLONG start_hns = s_ms * 10000LL;
  LONGLONG end_hns = e_ms * 10000LL;
  if (trimmed && start_hns > 0) {
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_I8;
    pv.hVal.QuadPart = start_hns;
    reader->SetCurrentPosition(GUID_NULL, pv);
    PropVariantClear(&pv);
  }

  bool ok = true;
  while (!export_called_off(job)) {
    DWORD flags = 0;
    LONGLONG ts = 0;
    ComPtr<IMFSample> sample;
    HRESULT hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, NULL, &flags, &ts, &sample);
    if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) {
      ok = false;
      break;
    }
    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    if (!sample) continue;
    ComPtr<IMFSample> out_sample = sample;
    if (trimmed) {
      ComPtr<IMFMediaBuffer> abuf;
      BYTE *ap = NULL;
      DWORD alen = 0;
      if (FAILED(sample->ConvertToContiguousBuffer(&abuf)) || FAILED(abuf->Lock(&ap, NULL, &alen))) {
        ok = false;
        break;
      }
      int64_t total_f = (int64_t)(alen / 4);
      if (ts >= end_hns) {
        abuf->Unlock();
        break;
      }
      int64_t skip_f = 0, keep_f = 0, rel_ts = 0;
      if (!rec_trim_stereo_pcm_hns(total_f, ts, start_hns, end_hns, &skip_f, &keep_f, &rel_ts)) {
        abuf->Unlock();
        continue;
      }
      out_sample = make_stereo_pcm_sample((const int16_t *)(ap + skip_f * 4), (int)keep_f, rel_ts + pts_offset_hns);
      abuf->Unlock();
      if (!out_sample) {
        ok = false;
        break;
      }
    } else if (pts_offset_hns != 0) {
      out_sample->SetSampleTime(ts + pts_offset_hns);
    }
    if (FAILED(writer->WriteSample(aidx, out_sample.Get()))) {
      ok = false;
      break;
    }
  }
  if (!ok || export_called_off(job)) return false;
  return SUCCEEDED(writer->Finalize()) && file_size_of(dst_m4a) > 0;
}

static DWORD export_work(const ExportJob &job);

static DWORD WINAPI export_worker(LPVOID arg) {
  ExportJob *job = (ExportJob *)arg;
  // High-res 1ms timer prevents Sleep(1) in acquire_nv12 from stalling 15.6ms per full-pool wait during HW transcode.
  timeBeginPeriod(1);
  HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  DWORD r = export_work(*job);
  timeEndPeriod(1);
  delete job;
  mf_end();
  if (SUCCEEDED(co)) CoUninitialize();
  return r;
}

static DWORD export_work(const ExportJob &job) {
  const std::wstring &src = job.src;
  const std::wstring &dst = job.dst;
  int fmt = job.fmt;
  int quality = job.quality;
  int max_side = job.max_side;
  int gif_fps = job.gif_fps > 0 ? job.gif_fps : 15;
  uint64_t orig_bytes = job.orig_bytes;
  int64_t total_ms = job.total_ms > 0 ? job.total_ms : 1;
  int64_t s_ms = job.start_ms > 0 ? job.start_ms : 0;
  int64_t e_ms = (job.end_ms > 0 && job.end_ms < total_ms) ? job.end_ms : total_ms;
  if (s_ms >= e_ms) {
    s_ms = 0;
    e_ms = total_ms;
  }
  bool trimmed = (s_ms > 0 || e_ms < total_ms);
  LONGLONG start_hns = s_ms * 10000LL;
  LONGLONG end_hns = e_ms * 10000LL;
  LONGLONG span_hns = std::max(10000LL, end_hns - start_hns);
  int src_w = job.src_w;
  int src_h = job.src_h;
  int src_fps = job.src_fps > 0 ? job.src_fps : 30;
  int src_audio_mask = job.src_audio_mask;
  int eff_audio = eff_audio_mode_win(src_audio_mask, job.audio_mode);
  int master_eff = (src_audio_mask & 1) != 0 ? REC_AUDIO_MODE_SYS_ONLY : REC_AUDIO_MODE_MUTE;

  rec_make_dirs(dst);

  int out_w = src_w, out_h = src_h;
  compute_scaled_dims(src_w, src_h, max_side, &out_w, &out_h);
  bool need_resize = (out_w != src_w || out_h != src_h);
  bool master_is_hevc = (job.master_codec.rfind("HEVC", 0) == 0);
  bool want_hevc = (fmt == 0);
  bool direct_copy = !trimmed && (fmt == 0 || fmt == 1) && quality == 0 && !need_resize &&
                     (want_hevc == master_is_hevc) && (eff_audio == master_eff);

  std::wstring gen_tag = L".tmp." + std::to_wstring((long long)job.gen);
  if (direct_copy) {
    std::wstring tmp_copy = dst + gen_tag;
    bool ok = CopyFileW(src.c_str(), tmp_copy.c_str(), FALSE) != 0;
    if (ok && !export_called_off(job) && MoveFileExW(tmp_copy.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED)) {
      uint64_t sz = file_size_of(dst);
      InterlockedExchange(&R.exporting, 0);
      rec_post("exported", total_ms, 0, sz, orig_bytes, 100, eff_audio != REC_AUDIO_MODE_MUTE ? 1 : 0,
               job.master_codec.c_str(), dst, "");
      return 0;
    }
    DeleteFileW(tmp_copy.c_str());
    bool cancelled = export_called_off(job);
    InterlockedExchange(&R.exporting, 0);
    if (cancelled) {
      rec_post("export-cancelled", total_ms, 0, 0, orig_bytes, 0, 0, "", dst, "");
    } else {
      rec_post("export-error", total_ms, 0, 0, orig_bytes, 0, 0, "", dst, "保存文件失败");
    }
    return 0;
  }

  if (!mf_begin()) {
    InterlockedExchange(&R.exporting, 0);
    rec_post("export-error", total_ms, 0, 0, orig_bytes, 0, 0, "", dst, "初始化转码失败");
    return 0;
  }

  if (fmt == 0 || fmt == 1 || fmt == 3) {
    // Hardware HEVC decoding (DXVA / Microsoft HEVC Video Extension) can accept SetCurrentMediaType(NV12)
    // and then fail on the first ReadSample (e.g. E_OUTOFMEMORY for small dimensions such as height <= 128
    // or width < 144). Retry once with CPU decoding while keeping the D3D11 device available for HW/NVENC encoding.
    bool allow_gpu_dec = true;
    for (int dec_pass = 0; dec_pass < 2; dec_pass++) {
      ComPtr<ID3D11Device> dev;
      ComPtr<ID3D11DeviceContext> ctx;
      ComPtr<IMFDXGIDeviceManager> mgr;
      bool has_gpu = false;
      D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
      if (SUCCEEDED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
                                      D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels, 2,
                                      D3D11_SDK_VERSION, &dev, NULL, &ctx))) {
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);
        UINT tok = 0;
        if (SUCCEEDED(MFCreateDXGIDeviceManager(&tok, &mgr)) && SUCCEEDED(mgr->ResetDevice(dev.Get(), tok))) {
          has_gpu = true;
        }
      }

      bool gpu_dec = allow_gpu_dec && has_gpu;
      bool cpu_nv12 = false;
      ComPtr<IMFSourceReader> reader;

      if (gpu_dec) {
        ComPtr<IMFAttributes> rattr;
        MFCreateAttributes(&rattr, 3);
        rattr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        rattr->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
        rattr->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, mgr.Get());
        if (FAILED(MFCreateSourceReaderFromURL(src.c_str(), rattr.Get(), &reader))) {
          InterlockedExchange(&R.exporting, 0);
          rec_post("export-error", total_ms, 0, 0, orig_bytes, 0, 0, "", dst, "读取源视频失败");
          return 0;
        }
        reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
        ComPtr<IMFMediaType> vdec;
        MFCreateMediaType(&vdec);
        vdec->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        vdec->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        if (FAILED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, vdec.Get()))) {
          gpu_dec = false;
          reader.Reset();
        }
      }

      if (!gpu_dec) {
        ComPtr<IMFAttributes> sattr;
        MFCreateAttributes(&sattr, 1);
        sattr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        if (FAILED(MFCreateSourceReaderFromURL(src.c_str(), sattr.Get(), &reader))) {
          InterlockedExchange(&R.exporting, 0);
          rec_post("export-error", total_ms, 0, 0, orig_bytes, 0, 0, "", dst,
                   dec_pass == 0 ? "读取源视频失败" : "解码源视频失败");
          return 0;
        }
        reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
        ComPtr<IMFMediaType> vdec;
        MFCreateMediaType(&vdec);
        vdec->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        vdec->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        if (SUCCEEDED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, vdec.Get()))) {
          cpu_nv12 = true;
        } else {
          vdec->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
          if (FAILED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, vdec.Get()))) {
            reader.Reset();
            InterlockedExchange(&R.exporting, 0);
            rec_post("export-error", total_ms, 0, 0, orig_bytes, 0, 0, "", dst, "解码源视频失败");
            return 0;
          }
        }
      }

      UINT32 dec_w = (UINT32)src_w, dec_h = (UINT32)src_h;
      LONG def_stride = cpu_nv12 ? (LONG)src_w : (LONG)(src_w * 4);
      auto refresh_video_mt = [&]() {
        ComPtr<IMFMediaType> cur;
        if (SUCCEEDED(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) && cur) {
          UINT32 fw = 0, fh = 0;
          if (SUCCEEDED(MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &fw, &fh)) && fw > 0 && fh > 0) {
            dec_w = fw;
            dec_h = fh;
          }
          UINT32 raw_st = 0;
          if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_st)) && raw_st != 0) {
            def_stride = (LONG)raw_st;
          } else {
            def_stride = cpu_nv12 ? (LONG)dec_w : (LONG)(dec_w * 4);
          }
        }
      };
      refresh_video_mt();

      // Decode audio to 48 kHz stereo 16-bit PCM (exact ScreenReplay replay_export.cpp pattern: avoids raw AAC
      // passthrough stalls in IMFSinkWriter).
      bool need_sys_reader =
          (eff_audio == REC_AUDIO_MODE_SYS_ONLY || eff_audio == REC_AUDIO_MODE_MERGE) && ((src_audio_mask & 1) != 0);
      bool has_src_audio = false;
      if (need_sys_reader) {
        ComPtr<IMFMediaType> pcm_mt;
        MFCreateMediaType(&pcm_mt);
        pcm_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        pcm_mt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        pcm_mt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        pcm_mt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        pcm_mt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        pcm_mt->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        pcm_mt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000 * 4);
        if (SUCCEEDED(reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE)) &&
            SUCCEEDED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, pcm_mt.Get()))) {
          has_src_audio = true;
        } else {
          reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, FALSE);
        }
      }

      if ((need_sys_reader && !has_src_audio) || (eff_audio == REC_AUDIO_MODE_SYS_ONLY && (src_audio_mask & 1) == 0)) {
        reader.Reset();
        InterlockedExchange(&R.exporting, 0);
        rec_post("export-error", total_ms, 0, 0, orig_bytes, 0, 0, "", dst, "读取系统音轨失败");
        return 0;
      }

      bool need_mic_reader =
          (eff_audio == REC_AUDIO_MODE_MERGE || eff_audio == REC_AUDIO_MODE_MIC_ONLY || eff_audio == REC_AUDIO_MODE_SEPARATE);
      FILE *mic_fp = NULL;
      RecMicPcmReader mic_reader;
      bool has_mic_reader = false;
      if (need_mic_reader && !job.mic_path.empty()) {
        mic_fp = _wfopen(job.mic_path.c_str(), L"rb");
        if (mic_fp && rec_mic_reader_init(&mic_reader, mic_fp, s_ms, e_ms)) {
          has_mic_reader = true;
        } else if (mic_fp) {
          fclose(mic_fp);
          mic_fp = NULL;
        }
      }
      if ((need_mic_reader && !has_mic_reader) || (eff_audio == REC_AUDIO_MODE_SEPARATE && (src_audio_mask & 1) == 0)) {
        if (mic_fp) fclose(mic_fp);
        reader.Reset();
        InterlockedExchange(&R.exporting, 0);
        rec_post("export-error", total_ms, 0, 0, orig_bytes, 0, 0, "", dst, "读取麦克风音轨失败");
        return 0;
      }
      bool want_enc_audio = (eff_audio != REC_AUDIO_MODE_MUTE) && (has_src_audio || has_mic_reader);
      bool is_separate = (eff_audio == REC_AUDIO_MODE_SEPARATE);
      std::wstring enc_out_path = dst + gen_tag + L".enc.mp4";
      std::wstring tmp_m4a_path = dst + gen_tag + L".sys.m4a";
      std::wstring tmp_mux_path = dst + gen_tag + L".mux.mp4";

      static const double kBppHevc[4]  = {0.072, 0.042, 0.024, 0.012};
      static const double kBppH264[4]  = {0.110, 0.062, 0.036, 0.018};
      static const double kBppAv1[4]   = {0.062, 0.038, 0.023, 0.011};
      static const int kQualHevc[4]    = {86, 70, 54, 34};
      static const int kQualH264[4]    = {86, 72, 58, 38};
      static const int kQualAv1[4]     = {88, 72, 56, 30};
      static const int kNvencCqHevc[4] = {22, 27, 33, 40};
      static const int kNvencCqH264[4] = {21, 26, 31, 38};
      static const int kNvencCqAv1[4]  = {28, 34, 41, 50};
      static const double kLoHevc[4]   = {800000.0, 450000.0, 260000.0, 130000.0};
      static const double kHiHevc[4]   = {16000000.0, 8500000.0, 4500000.0, 2000000.0};
      static const double kLoH264[4]   = {1200000.0, 680000.0, 380000.0, 200000.0};
      static const double kHiH264[4]   = {24000000.0, 12000000.0, 6000000.0, 2600000.0};
      static const double kLoAv1[4]    = {650000.0, 400000.0, 240000.0, 120000.0};
      static const double kHiAv1[4]    = {15000000.0, 8000000.0, 4200000.0, 1800000.0};
      int qi = quality < 0 ? 2 : (quality > 3 ? 3 : quality);
      double ef = Mp4Encoder::eff_fps(src_fps);
      double hi_mul = src_fps > 60 ? 1.5 : 1.0;
      double r_hevc = (double)out_w * out_h * ef * kBppHevc[qi];
      double r_h264 = (double)out_w * out_h * ef * kBppH264[qi];
      double r_av1  = (double)out_w * out_h * ef * kBppAv1[qi];

      bool can_gpu_enc = has_gpu && (gpu_dec || cpu_nv12);
      NvEncExporter nvenc;
      const char *no_nvenc = getenv("PINSHOT_NO_NVENC");
      bool allow_nvenc = can_gpu_enc && (!no_nvenc || !no_nvenc[0] || strcmp(no_nvenc, "0") == 0);
      bool use_nvenc = false;
      if (allow_nvenc && (fmt == 0 || fmt == 1 || fmt == 3)) {
        NvEncCodec nc = (fmt == 0) ? NvEncCodec::Hevc : (fmt == 1 ? NvEncCodec::H264 : NvEncCodec::Av1);
        int ncq = (fmt == 0) ? kNvencCqHevc[qi] : (fmt == 1 ? kNvencCqH264[qi] : kNvencCqAv1[qi]);
        use_nvenc = nvenc.open(dev.Get(), ctx.Get(), enc_out_path, nc, src_w, src_h, out_w, out_h, src_fps, ncq, want_enc_audio);
      }

      Mp4Encoder enc;
      if (!use_nvenc) {
        enc.gop_secs = 5;
        enc.export_mode = true;
        enc.custom_bps_hevc = (UINT32)(r_hevc < kLoHevc[qi] ? kLoHevc[qi] : (r_hevc > kHiHevc[qi] * hi_mul ? kHiHevc[qi] * hi_mul : r_hevc));
        enc.custom_bps_h264 = (UINT32)(r_h264 < kLoH264[qi] ? kLoH264[qi] : (r_h264 > kHiH264[qi] * hi_mul ? kHiH264[qi] * hi_mul : r_h264));
        enc.custom_bps_av1  = (UINT32)(r_av1  < kLoAv1[qi]  ? kLoAv1[qi]  : (r_av1  > kHiAv1[qi]  * hi_mul ? kHiAv1[qi]  * hi_mul : r_av1));
        enc.custom_quality  = (fmt == 0) ? kQualHevc[qi] : (fmt == 1 ? kQualH264[qi] : kQualAv1[qi]);

        if (!enc.open(can_gpu_enc ? dev.Get() : NULL, can_gpu_enc ? mgr.Get() : NULL, enc_out_path, out_w, out_h, src_fps,
                      want_enc_audio, fmt)) {
          if (mic_fp) fclose(mic_fp);
          reader.Reset();
          InterlockedExchange(&R.exporting, 0);
          rec_post("export-error", total_ms, 0, 0, orig_bytes, 0, 0, "", dst, "无法启动压缩编码");
          return 0;
        }
      }

      bool enc_has_audio = use_nvenc ? nvenc.has_audio() : enc.has_audio;
      std::string enc_codec = use_nvenc ? std::string(nvenc.codec_name()) : enc.codec_name;

      if (trimmed && start_hns > 0) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        pv.vt = VT_I8;
        pv.hVal.QuadPart = start_hns;
        reader->SetCurrentPosition(GUID_NULL, pv);
        PropVariantClear(&pv);
      }

      int last_pct = -1;
      std::vector<uint8_t> scaled_rgb;
      std::vector<uint8_t> packed_nv12;
      std::vector<uint8_t> scaled_nv12;
      ComPtr<ID3D11Texture2D> cpu_nv12_tex;
      ComPtr<ID3D11Texture2D> single_nv12;
      UINT single_w = 0, single_h = 0;

      bool video_done = false;
      bool audio_done = !(has_src_audio && enc_has_audio);
      uint8_t stream_kind[8] = {0};
      bool has_last_vts = false;
      LONGLONG last_vts = 0;
      bool wrote_any_video = false;
      bool gpu_dec_early_fail = false;

      bool use_pcm_mixer = enc_has_audio && (eff_audio == REC_AUDIO_MODE_MERGE || eff_audio == REC_AUDIO_MODE_MIC_ONLY ||
                                             eff_audio == REC_AUDIO_MODE_SEPARATE);
      int64_t total_out_audio_frames = std::max<int64_t>(0, ((e_ms - s_ms) * REC_AUDIO_RATE) / 1000);
      int64_t audio_out_pos = 0;
      std::vector<int16_t> sys_buf;
      int64_t sys_buf_start = 0;
      bool audio_write_err = false;
      bool cancelled = false;

      auto write_mixed_audio_up_to = [&](int64_t target_frame, bool flush_all) {
        if (!use_pcm_mixer || audio_write_err || cancelled) return;
        if (target_frame > total_out_audio_frames) target_frame = total_out_audio_frames;
        int16_t sys_chunk[1024 * 2];
        int16_t mic_chunk[1024];
        int16_t mix_chunk[1024 * 2];
        while (audio_out_pos < target_frame && !audio_write_err) {
          if (export_called_off(job)) {
            cancelled = true;
            break;
          }
          int64_t rem = target_frame - audio_out_pos;
          int chunk = (int)(rem > 1024 ? 1024 : rem);
          if (!flush_all && chunk < 1024) break;
          if (eff_audio == REC_AUDIO_MODE_MERGE && has_src_audio && !audio_done) {
            int64_t have_end = sys_buf_start + (int64_t)(sys_buf.size() / 2);
            if (have_end < audio_out_pos + chunk) break;
          }
          memset(sys_chunk, 0, (size_t)chunk * 4);
          if (eff_audio == REC_AUDIO_MODE_MERGE && !sys_buf.empty()) {
            int64_t buf_frames = (int64_t)(sys_buf.size() / 2);
            if (sys_buf_start < audio_out_pos) {
              int64_t drop_f = std::min(buf_frames, audio_out_pos - sys_buf_start);
              sys_buf.erase(sys_buf.begin(), sys_buf.begin() + (ptrdiff_t)(drop_f * 2));
              sys_buf_start += drop_f;
              buf_frames = (int64_t)(sys_buf.size() / 2);
            }
            int64_t ov_start = std::max(audio_out_pos, sys_buf_start);
            int64_t ov_end = std::min(audio_out_pos + chunk, sys_buf_start + buf_frames);
            if (ov_end > ov_start) {
              size_t dst_off = (size_t)(ov_start - audio_out_pos);
              size_t src_off = (size_t)(ov_start - sys_buf_start);
              size_t copy_f = (size_t)(ov_end - ov_start);
              memcpy(sys_chunk + dst_off * 2, sys_buf.data() + src_off * 2, copy_f * 4);
              int64_t consumed = ov_end - sys_buf_start;
              sys_buf.erase(sys_buf.begin(), sys_buf.begin() + (ptrdiff_t)(consumed * 2));
              sys_buf_start += consumed;
            }
          }
          size_t got_mic = 0;
          if (has_mic_reader) {
            got_mic = rec_mic_reader_read(&mic_reader, mic_chunk, (size_t)chunk);
            if (mic_reader.failed) {
              audio_write_err = true;
              break;
            }
          }
          rec_mix_stereo_s16(mix_chunk, (size_t)chunk, sys_chunk, (size_t)chunk, mic_chunk, got_mic, eff_audio);
          LONGLONG pts_hns = (audio_out_pos * 10000000LL) / REC_AUDIO_RATE;
          ComPtr<IMFSample> out_s = make_stereo_pcm_sample(mix_chunk, chunk, pts_hns);
          if (!out_s || !(use_nvenc ? nvenc.write_audio_sample(out_s.Get()) : enc.write_audio_sample(out_s.Get()))) {
            audio_write_err = true;
            break;
          }
          audio_out_pos += chunk;
        }
      };

      auto write_d3d_nv12_frame = [&](ID3D11Texture2D *dtex, UINT sub, LONGLONG out_ts, LONGLONG dur) -> bool {
        if (use_nvenc) {
          return nvenc.write_nv12(ctx.Get(), dtex, sub, src_w, src_h, out_ts, dur);
        }
        D3D11_TEXTURE2D_DESC sd = {};
        dtex->GetDesc(&sd);
        if (out_w == src_w && out_h == src_h && (int)sd.Width >= out_w && (int)sd.Height >= out_h) {
          return enc.write_gpu_nv12_direct(dev.Get(), ctx.Get(), dtex, sub, out_ts, dur);
        }
        if (!single_nv12 || single_w != sd.Width || single_h != sd.Height) {
          single_nv12.Reset();
          D3D11_TEXTURE2D_DESC td = {};
          td.Width = sd.Width;
          td.Height = sd.Height;
          td.MipLevels = 1;
          td.ArraySize = 1;
          td.Format = DXGI_FORMAT_NV12;
          td.SampleDesc.Count = 1;
          td.Usage = D3D11_USAGE_DEFAULT;
          td.BindFlags = D3D11_BIND_DECODER;
          if (SUCCEEDED(dev->CreateTexture2D(&td, NULL, &single_nv12))) {
            single_w = sd.Width;
            single_h = sd.Height;
          }
        }
        if (!single_nv12) return false;
        D3D11_BOX cbox = {0, 0, 0, sd.Width, sd.Height, 1};
        ctx->CopySubresourceRegion(single_nv12.Get(), 0, 0, 0, 0, dtex, sub, &cbox);
        return enc.write_gpu_frame(dev.Get(), ctx.Get(), single_nv12.Get(), 0, true, 0, 0, src_w, src_h, out_ts, dur, true);
      };

      while (!(video_done && audio_done) && !export_called_off(job)) {
        DWORD sidx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        HRESULT hr = reader->ReadSample((DWORD)MF_SOURCE_READER_ANY_STREAM, 0, &sidx, &flags, &ts, &sample);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) {
          if (gpu_dec && !wrote_any_video) gpu_dec_early_fail = true;
          break;
        }

        if (sidx >= 8) continue;
        if (!stream_kind[sidx]) {
          ComPtr<IMFMediaType> cur_mt;
          reader->GetCurrentMediaType(sidx, &cur_mt);
          GUID major = GUID_NULL;
          if (cur_mt) cur_mt->GetGUID(MF_MT_MAJOR_TYPE, &major);
          stream_kind[sidx] = major == MFMediaType_Video ? 1 : 2;
        }
        bool is_video = stream_kind[sidx] == 1;

        if (is_video && (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED)) {
          refresh_video_mt();
        }

        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
          if (is_video) video_done = true;
          else audio_done = true;
          continue;
        }
        if (!sample) continue;

        if (is_video) {
          if (video_done) continue;
          LONGLONG dur = 10000000LL / src_fps;
          sample->GetSampleDuration(&dur);
          if (dur <= 0) dur = 10000000LL / src_fps;
          if (trimmed && ts + dur <= start_hns) continue;
          if (trimmed && ts >= end_hns) {
            video_done = true;
            continue;
          }
          LONGLONG out_ts = trimmed ? (ts > start_hns ? ts - start_hns : 0) : ts;
          if (has_last_vts && out_ts <= last_vts) out_ts = last_vts + 10000LL;
          has_last_vts = true;
          last_vts = out_ts;

          bool wrote = false;
          if (gpu_dec && (use_nvenc || enc.gpu_path)) {
            ComPtr<IMFMediaBuffer> buf;
            ComPtr<IMFDXGIBuffer> dxgi_buf;
            ComPtr<ID3D11Texture2D> dtex;
            UINT sub = 0;
            if (SUCCEEDED(sample->GetBufferByIndex(0, &buf)) && SUCCEEDED(buf.As(&dxgi_buf)) &&
                SUCCEEDED(dxgi_buf->GetResource(IID_PPV_ARGS(&dtex))) &&
                SUCCEEDED(dxgi_buf->GetSubresourceIndex(&sub))) {
              wrote = write_d3d_nv12_frame(dtex.Get(), sub, out_ts, dur);
            } else if (!wrote_any_video) {
              gpu_dec_early_fail = true;
            }
          } else if (gpu_dec || cpu_nv12) {
            ComPtr<IMFMediaBuffer> buf;
            ComPtr<IMF2DBuffer> buf2d;
            ComPtr<IMF2DBuffer2> buf2d2;
            BYTE *scan0 = NULL;
            LONG pitch = 0;
            size_t avail = 0;
            bool locked_2d2 = false, locked_2d = false, locked_1d = false;
            DWORD bufs = 0;
            if (SUCCEEDED(sample->GetBufferCount(&bufs)) && bufs == 1 && SUCCEEDED(sample->GetBufferByIndex(0, &buf))) {
              BYTE *bstart = NULL;
              DWORD blen = 0;
              if (SUCCEEDED(buf.As(&buf2d2)) &&
                  SUCCEEDED(buf2d2->Lock2DSize(MF2DBuffer_LockFlags_Read, &scan0, &pitch, &bstart, &blen))) {
                locked_2d2 = true;
                if (bstart && scan0 >= bstart && (size_t)(scan0 - bstart) <= (size_t)blen) {
                  avail = (size_t)blen - (size_t)(scan0 - bstart);
                }
              } else if (SUCCEEDED(buf.As(&buf2d)) && SUCCEEDED(buf2d->Lock2D(&scan0, &pitch))) {
                locked_2d = true;
              }
            }
            if (!locked_2d2 && !locked_2d) {
              buf.Reset();
              DWORD len = 0;
              if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && SUCCEEDED(buf->Lock(&scan0, NULL, &len))) {
                pitch = def_stride > 0 ? def_stride : (LONG)dec_w;
                avail = (size_t)len;
                locked_1d = true;
              }
            }
            if (locked_2d2 || locked_2d || locked_1d) {
              packed_nv12.resize((size_t)src_w * (size_t)src_h * 3 / 2);
              bool packed_ok = pitch > 0 &&
                               rec_pack_nv12(scan0, (size_t)pitch, (int)dec_w, (int)dec_h, avail,
                                             src_w, src_h, packed_nv12.data()) != 0;
              if (locked_2d2) buf2d2->Unlock2D();
              else if (locked_2d) buf2d->Unlock2D();
              else buf->Unlock();

              if (packed_ok) {
                if (use_nvenc || enc.gpu_path) {
                  if (!cpu_nv12_tex) {
                    D3D11_TEXTURE2D_DESC utd = {};
                    utd.Width = (UINT)src_w;
                    utd.Height = (UINT)src_h;
                    utd.MipLevels = 1;
                    utd.ArraySize = 1;
                    utd.Format = DXGI_FORMAT_NV12;
                    utd.SampleDesc.Count = 1;
                    utd.Usage = D3D11_USAGE_DEFAULT;
                    utd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    if (FAILED(dev->CreateTexture2D(&utd, NULL, &cpu_nv12_tex))) {
                      utd.BindFlags = 0;
                      dev->CreateTexture2D(&utd, NULL, &cpu_nv12_tex);
                    }
                  }
                  if (cpu_nv12_tex) {
                    ctx->UpdateSubresource(cpu_nv12_tex.Get(), 0, NULL, packed_nv12.data(), (UINT)src_w, 0);
                    wrote = write_d3d_nv12_frame(cpu_nv12_tex.Get(), 0, out_ts, dur);
                  }
                } else if (out_w == src_w && out_h == src_h) {
                  wrote = enc.write_cpu_nv12(packed_nv12.data(), out_ts, dur);
                } else {
                  scaled_nv12.resize((size_t)out_w * (size_t)out_h * 3 / 2);
                  if (rec_scale_nv12(packed_nv12.data(), src_w, src_h, scaled_nv12.data(), out_w, out_h)) {
                    wrote = enc.write_cpu_nv12(scaled_nv12.data(), out_ts, dur);
                  }
                }
              }
            }
          } else {
            ComPtr<IMFMediaBuffer> buf;
            ComPtr<IMF2DBuffer> buf2d;
            BYTE *scan0 = NULL;
            LONG pitch = 0;
            bool locked_2d = false, locked_1d = false;
            DWORD bufs = 0;
            if (SUCCEEDED(sample->GetBufferCount(&bufs)) && bufs == 1 && SUCCEEDED(sample->GetBufferByIndex(0, &buf)) &&
                SUCCEEDED(buf.As(&buf2d)) && SUCCEEDED(buf2d->Lock2D(&scan0, &pitch))) {
              locked_2d = true;
              if ((pitch < 0 ? -pitch : pitch) < (LONG)src_w * 4) {
                buf2d->Unlock2D();
                locked_2d = false;
              }
            }
            if (!locked_2d) {
              buf.Reset();
              BYTE *p = NULL;
              DWORD len = 0;
              if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && SUCCEEDED(buf->Lock(&p, NULL, &len))) {
                if (len >= (DWORD)((size_t)src_w * src_h * 4)) {
                  scan0 = p;
                  pitch = (LONG)src_w * 4;
                  locked_1d = true;
                } else {
                  buf->Unlock();
                }
              }
            }
            if (locked_2d || locked_1d) {
              if (out_w == src_w && out_h == src_h && pitch > 0) {
                wrote = enc.write_cpu_frame(scan0, (int)pitch, true, out_ts, dur);
              } else {
                scaled_rgb.resize((size_t)out_w * out_h * 4);
                for (int y = 0; y < out_h; y++) {
                  int sy = y * src_h / out_h;
                  const uint8_t *sr = scan0 + (ptrdiff_t)sy * pitch;
                  uint8_t *dr = scaled_rgb.data() + (size_t)y * out_w * 4;
                  for (int x = 0; x < out_w; x++) {
                    int sx = x * src_w / out_w;
                    memcpy(dr + (size_t)x * 4, sr + (size_t)sx * 4, 4);
                  }
                }
                wrote = enc.write_cpu_frame(scaled_rgb.data(), out_w * 4, true, out_ts, dur);
              }
              if (locked_2d) buf2d->Unlock2D();
              else buf->Unlock();
            }
          }

          if (!wrote) break;
          wrote_any_video = true;
          if (use_pcm_mixer && (eff_audio != REC_AUDIO_MODE_MERGE || !has_src_audio)) {
            int64_t vid_af = ((out_ts + dur) * REC_AUDIO_RATE) / 10000000LL;
            write_mixed_audio_up_to(vid_af, false);
            if (audio_write_err) break;
          }
          int pct = (int)((out_ts * 98LL) / span_hns);
          if (pct > 98) pct = 98;
          if (pct < 0) pct = 0;
          if (pct - last_pct >= 5) {
            last_pct = pct;
            rec_post("exporting", total_ms, 0, 0, orig_bytes, pct, enc_has_audio ? 1 : 0, enc_codec.c_str(), dst, "");
          }
        } else if (enc_has_audio && !audio_done) {
          if (use_pcm_mixer && eff_audio == REC_AUDIO_MODE_MERGE) {
            if (trimmed && ts >= end_hns) {
              audio_done = true;
              continue;
            }
            ComPtr<IMFMediaBuffer> abuf;
            BYTE *ap = NULL;
            DWORD alen = 0;
            if (FAILED(sample->ConvertToContiguousBuffer(&abuf)) || FAILED(abuf->Lock(&ap, NULL, &alen))) {
              audio_write_err = true;
              break;
            }
            int64_t total_f = (int64_t)(alen / 4);
            int64_t skip_f = 0, keep_f = total_f, rel_ts = ts;
            bool in_range = true;
            if (trimmed) {
              in_range = rec_trim_stereo_pcm_hns(total_f, ts, start_hns, end_hns, &skip_f, &keep_f, &rel_ts) != 0;
            }
            if (in_range && keep_f > 0) {
              int64_t sb_start = (rel_ts * REC_AUDIO_RATE) / 10000000LL;
              size_t sb_frames = (size_t)keep_f;
              const int16_t *sp = (const int16_t *)(ap + skip_f * 4);
              int64_t sb_end = sb_start + (int64_t)sb_frames;
              if (sb_end > audio_out_pos && sb_frames > 0) {
                if (sys_buf.empty()) {
                  if (sb_start < audio_out_pos) {
                    size_t skip = (size_t)(audio_out_pos - sb_start);
                    if (skip < sb_frames) {
                      sys_buf.insert(sys_buf.end(), sp + skip * 2, sp + sb_frames * 2);
                      sys_buf_start = audio_out_pos;
                    }
                  } else {
                    sys_buf.insert(sys_buf.end(), sp, sp + sb_frames * 2);
                    sys_buf_start = sb_start;
                  }
                } else {
                  int64_t cur_end = sys_buf_start + (int64_t)(sys_buf.size() / 2);
                  if (sb_start > cur_end + REC_AUDIO_SNAP_FRAMES) {
                    sys_buf.resize(sys_buf.size() + (size_t)(sb_start - cur_end) * 2, 0);
                    sys_buf.insert(sys_buf.end(), sp, sp + sb_frames * 2);
                  } else if (sb_start < cur_end - REC_AUDIO_SNAP_FRAMES) {
                    size_t drop = (size_t)(cur_end - sb_start);
                    if (drop < sb_frames) {
                      sys_buf.insert(sys_buf.end(), sp + drop * 2, sp + sb_frames * 2);
                    }
                  } else {
                    sys_buf.insert(sys_buf.end(), sp, sp + sb_frames * 2);
                  }
                }
              }
            }
            abuf->Unlock();
            int64_t have_end = sys_buf_start + (int64_t)(sys_buf.size() / 2);
            write_mixed_audio_up_to(have_end, false);
            if (audio_write_err || cancelled) break;
          } else {
            ComPtr<IMFSample> out_sample = sample;
            if (trimmed) {
              if (ts >= end_hns) {
                audio_done = true;
                continue;
              }
              ComPtr<IMFMediaBuffer> abuf;
              BYTE *ap = NULL;
              DWORD alen = 0;
              if (FAILED(sample->ConvertToContiguousBuffer(&abuf)) || FAILED(abuf->Lock(&ap, NULL, &alen))) {
                audio_write_err = true;
                break;
              }
              int64_t total_f = (int64_t)(alen / 4);
              int64_t skip_f = 0, keep_f = 0, rel_ts = 0;
              if (!rec_trim_stereo_pcm_hns(total_f, ts, start_hns, end_hns, &skip_f, &keep_f, &rel_ts)) {
                abuf->Unlock();
                continue;
              }
              out_sample = make_stereo_pcm_sample((const int16_t *)(ap + skip_f * 4), (int)keep_f, rel_ts);
              abuf->Unlock();
              if (!out_sample) {
                audio_write_err = true;
                break;
              }
            }
            if (!(use_nvenc ? nvenc.write_audio_sample(out_sample.Get()) : enc.write_audio_sample(out_sample.Get()))) {
              audio_write_err = true;
              break;
            }
          }
        }
      }
      cpu_nv12_tex.Reset();
      single_nv12.Reset();

      cancelled = cancelled || export_called_off(job);
      if (dec_pass == 0 && gpu_dec_early_fail && !cancelled) {
        if (mic_fp) {
          fclose(mic_fp);
          mic_fp = NULL;
        }
        if (use_nvenc) nvenc.finish(true);
        else enc.finish(true);
        DeleteFileW(enc_out_path.c_str());
        reader.Reset();
        mgr.Reset();
        if (ctx) {
          ctx->ClearState();
          ctx->Flush();
        }
        ctx.Reset();
        dev.Reset();
        allow_gpu_dec = false;
        continue;
      }

      if (!cancelled && !audio_write_err && use_pcm_mixer) {
        write_mixed_audio_up_to(total_out_audio_frames, true);
      }
      if (mic_fp) {
        fclose(mic_fp);
        mic_fp = NULL;
      }
      cancelled = cancelled || export_called_off(job);
      bool abort = cancelled || audio_write_err || !video_done || !audio_done || !has_last_vts ||
                   (want_enc_audio && !enc_has_audio);
      LONGLONG audio_pts_offset = use_nvenc ? nvenc.pts_offset() : 0;
      uint64_t out_bytes = use_nvenc ? nvenc.finish(abort) : enc.finish(abort);
      reader.Reset();
      mgr.Reset();
      if (ctx) {
        ctx->ClearState();
        ctx->Flush();
      }
      if (dev) {
        ComPtr<IDXGIDevice3> d3;
        if (SUCCEEDED(dev.As(&d3))) d3->Trim();
      }
      ctx.Reset();
      dev.Reset();
      rec_trace_vram("exp_after_trim", NULL);

      auto mux_cancel = [](void *p) -> bool { return export_called_off(*(const ExportJob *)p); };

      if (!cancelled && export_called_off(job)) cancelled = true;
      if (!cancelled && out_bytes > 0) {
        if (is_separate) {
          bool sep_ok = false;
          bool mux_cancelled = false;
          if (!export_called_off(job) &&
              encode_sys_audio_to_m4a(src, tmp_m4a_path, s_ms, e_ms, trimmed, audio_pts_offset, job) &&
              !export_called_off(job)) {
            FILE *f_main = _wfopen(enc_out_path.c_str(), L"rb");
            FILE *f_m4a = _wfopen(tmp_m4a_path.c_str(), L"rb");
            FILE *f_out = _wfopen(tmp_mux_path.c_str(), L"wb");
            if (f_main && f_m4a && f_out) {
              sep_ok = mp4mux::mp4_mux_append_audio_track_fp(f_main, f_m4a, f_out, mux_cancel, (void *)&job,
                                                             &mux_cancelled);
            }
            if (f_main) fclose(f_main);
            if (f_m4a) fclose(f_m4a);
            if (f_out && fclose(f_out) != 0) sep_ok = false;
          }
          DeleteFileW(enc_out_path.c_str());
          DeleteFileW(tmp_m4a_path.c_str());
          if (mux_cancelled || export_called_off(job)) {
            cancelled = true;
            DeleteFileW(tmp_mux_path.c_str());
            out_bytes = 0;
          } else if (sep_ok && MoveFileExW(tmp_mux_path.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED)) {
            out_bytes = file_size_of(dst);
          } else {
            DeleteFileW(tmp_mux_path.c_str());
            out_bytes = 0;
          }
        } else {
          if (export_called_off(job)) {
            cancelled = true;
            DeleteFileW(enc_out_path.c_str());
            out_bytes = 0;
          } else if (MoveFileExW(enc_out_path.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED)) {
            out_bytes = file_size_of(dst);
          } else {
            DeleteFileW(enc_out_path.c_str());
            out_bytes = 0;
          }
        }
      } else {
        DeleteFileW(enc_out_path.c_str());
        DeleteFileW(tmp_m4a_path.c_str());
        DeleteFileW(tmp_mux_path.c_str());
        out_bytes = 0;
      }

      InterlockedExchange(&R.exporting, 0);

      if (cancelled) {
        rec_post("export-cancelled", total_ms, 0, 0, orig_bytes, 0, 0, "", dst, "");
        return 0;
      }
      if (out_bytes > 0) {
        rec_post("exported", total_ms, 0, out_bytes, orig_bytes, 100, enc_has_audio ? 1 : 0, enc_codec.c_str(), dst, "");
      } else {
        rec_post("export-error", total_ms, 0, 0, orig_bytes, 0, 0, "", dst, "压缩编码失败");
      }
      return 0;
    }
    return 0;
  }

  int gif_w = out_w, gif_h = out_h;

  ComPtr<IMFAttributes> rattr;
  MFCreateAttributes(&rattr, 2);
  rattr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
  rattr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
  ComPtr<IMFSourceReader> reader;
  if (FAILED(MFCreateSourceReaderFromURL(src.c_str(), rattr.Get(), &reader))) {
    InterlockedExchange(&R.exporting, 0);
    rec_post("export-error", total_ms, 0, 0, orig_bytes, 0, 0, "GIF", dst, "读取源视频失败");
    return 0;
  }
  reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
  reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
  ComPtr<IMFMediaType> rgb_mt;
  MFCreateMediaType(&rgb_mt);
  rgb_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  rgb_mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
  if (FAILED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, rgb_mt.Get()))) {
    reader.Reset();
    InterlockedExchange(&R.exporting, 0);
    rec_post("export-error", total_ms, 0, 0, orig_bytes, 0, 0, "GIF", dst, "解码源视频失败");
    return 0;
  }

  PSGifWriter gif;
  FILE *gif_file = NULL;
  if (_wfopen_s(&gif_file, dst.c_str(), L"wb") != 0 || !gifOpen(&gif, gif_file, gif_w, gif_h)) {
    if (gif_file) DeleteFileW(dst.c_str());
    reader.Reset();
    InterlockedExchange(&R.exporting, 0);
    rec_post("export-error", total_ms, 0, 0, orig_bytes, 0, 0, "GIF", dst, "无法创建 GIF 文件");
    return 0;
  }

  UINT32 dec_w = (UINT32)src_w, dec_h = (UINT32)src_h;
  LONG def_stride = (LONG)(dec_w * 4);
  auto refresh_gif_mt = [&]() {
    ComPtr<IMFMediaType> cur_mt;
    if (SUCCEEDED(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur_mt)) && cur_mt) {
      UINT32 fw = 0, fh = 0;
      if (SUCCEEDED(MFGetAttributeSize(cur_mt.Get(), MF_MT_FRAME_SIZE, &fw, &fh)) && fw > 0 && fh > 0) {
        dec_w = fw;
        dec_h = fh;
      }
      UINT32 raw_st = 0;
      if (SUCCEEDED(cur_mt->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_st)) && raw_st != 0) {
        def_stride = (LONG)raw_st;
      } else {
        LONG st = (LONG)(dec_w * 4);
        MFGetStrideForBitmapInfoHeader(MFVideoFormat_RGB32.Data1, dec_w, &st);
        def_stride = st;
      }
    }
  };
  refresh_gif_mt();

  if (trimmed && start_hns > 0) {
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_I8;
    pv.hVal.QuadPart = start_hns;
    reader->SetCurrentPosition(GUID_NULL, pv);
    PropVariantClear(&pv);
  }

  LONGLONG step_hns = 10000000LL / gif_fps;
  int step_cs = std::max(2, (100 + gif_fps / 2) / gif_fps);
  LONGLONG next_want = start_hns;
  LONGLONG prev_ts = -1;
  int last_pct = -1;
  std::vector<uint8_t> rgb_frame((size_t)gif_w * gif_h * 3);

  bool gif_failed = false;
  while (!export_called_off(job)) {
    DWORD sidx = 0, flags = 0;
    LONGLONG ts = 0;
    ComPtr<IMFSample> sample;
    HRESULT hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &sidx, &flags, &ts, &sample);
    if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) {
      gif_failed = true;
      break;
    }
    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) refresh_gif_mt();
    if (trimmed && ts > end_hns) break;
    if (!sample || ts < next_want) continue;

    while (next_want <= ts) next_want += step_hns;

    BYTE *scan0 = NULL;
    LONG pitch = 0;
    ComPtr<IMFMediaBuffer> raw_buf;
    ComPtr<IMF2DBuffer> buf2d;
    bool locked_2d = false;
    bool locked_1d = false;
    DWORD buf_count = 0;
    if (SUCCEEDED(sample->GetBufferCount(&buf_count)) && buf_count == 1 &&
        SUCCEEDED(sample->GetBufferByIndex(0, &raw_buf)) && SUCCEEDED(raw_buf.As(&buf2d)) &&
        SUCCEEDED(buf2d->Lock2D(&scan0, &pitch))) {
      locked_2d = true;
    } else {
      raw_buf.Reset();
      if (SUCCEEDED(sample->ConvertToContiguousBuffer(&raw_buf))) {
        BYTE *p = NULL;
        DWORD len = 0;
        if (SUCCEEDED(raw_buf->Lock(&p, NULL, &len))) {
          LONG abs_st = def_stride < 0 ? -def_stride : def_stride;
          if (abs_st >= (LONG)(src_w * 4) && len >= (DWORD)((size_t)abs_st * (size_t)std::min(src_h, (int)dec_h))) {
            scan0 = def_stride < 0 ? (p + (size_t)(dec_h - 1) * (size_t)abs_st) : p;
            pitch = def_stride;
            locked_1d = true;
          } else {
            raw_buf->Unlock();
          }
        }
      }
    }

    if (locked_2d || locked_1d) {
      int copy_w = std::min(src_w, (int)dec_w);
      int copy_h = std::min(src_h, (int)dec_h);
      if (gif_w == copy_w && gif_h == copy_h) {
        for (int y = 0; y < gif_h; y++) {
          const uint8_t *s = scan0 + (ptrdiff_t)y * pitch;
          uint8_t *d = rgb_frame.data() + (size_t)y * gif_w * 3;
          for (int x = 0; x < gif_w; x++) {
            d[x * 3 + 0] = s[x * 4 + 2];
            d[x * 3 + 1] = s[x * 4 + 1];
            d[x * 3 + 2] = s[x * 4 + 0];
          }
        }
      } else {
        for (int y = 0; y < gif_h; y++) {
          int y0 = y * copy_h / gif_h, y1 = std::max(y0 + 1, (y + 1) * copy_h / gif_h);
          if (y1 > copy_h) y1 = copy_h;
          uint8_t *d = rgb_frame.data() + (size_t)y * gif_w * 3;
          for (int x = 0; x < gif_w; x++) {
            int x0 = x * copy_w / gif_w, x1 = std::max(x0 + 1, (x + 1) * copy_w / gif_w);
            if (x1 > copy_w) x1 = copy_w;
            uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
            for (int yy = y0; yy < y1; yy++) {
              const uint8_t *s = scan0 + (ptrdiff_t)yy * pitch;
              for (int xx = x0; xx < x1; xx++) {
                sr += s[xx * 4 + 2];
                sg += s[xx * 4 + 1];
                sb += s[xx * 4 + 0];
                cnt++;
              }
            }
            d[x * 3 + 0] = (uint8_t)(sr / cnt);
            d[x * 3 + 1] = (uint8_t)(sg / cnt);
            d[x * 3 + 2] = (uint8_t)(sb / cnt);
          }
        }
      }
      if (prev_ts >= 0 && ts > prev_ts) {
        int real_cs = (int)((ts - prev_ts + 50000LL) / 100000LL);
        if (real_cs > step_cs) gifExtendPendingDelay(&gif, std::min(real_cs - step_cs, 500));
      }
      prev_ts = ts;
      gifAddFrame(&gif, rgb_frame.data(), step_cs);
      if (locked_2d) buf2d->Unlock2D();
      else raw_buf->Unlock();
    }
    if ((!locked_2d && !locked_1d) || gif.failed || ferror(gif.fp)) {
      gif_failed = true;
      break;
    }

    int pct = (int)(((ts - start_hns) * 98LL) / span_hns);
    if (pct > 98) pct = 98;
    if (pct < 0) pct = 0;
    if (pct - last_pct >= 5) {
      last_pct = pct;
      rec_post("exporting", total_ms, 0, 0, orig_bytes, pct, 0, "GIF", dst, "");
    }
  }

  bool cancelled = export_called_off(job);
  uint64_t out_bytes = 0;
  if (!cancelled && !gif_failed) {
    if (prev_ts >= 0 && end_hns > prev_ts) {
      int tail_cs = (int)((end_hns - prev_ts + 50000LL) / 100000LL);
      if (tail_cs > step_cs) gifExtendPendingDelay(&gif, std::min(tail_cs - step_cs, 300));
    }
    out_bytes = gifFinish(&gif);
  }
  gifFree(&gif);
  if (cancelled) DeleteFileW(dst.c_str());
  reader.Reset();
  InterlockedExchange(&R.exporting, 0);

  if (cancelled) {
    rec_post("export-cancelled", total_ms, 0, 0, orig_bytes, 0, 0, "GIF", dst, "");
    return 0;
  }
  if (out_bytes > 0) {
    rec_post("exported", total_ms, 0, out_bytes, orig_bytes, 100, 0, "GIF", dst, "");
  } else {
    DeleteFileW(dst.c_str());
    rec_post("export-error", total_ms, 0, 0, orig_bytes, 0, 0, "GIF", dst, "生成 GIF 失败");
  }
  return 0;
}

struct TrimWinState {
  SRWLOCK lock = SRWLOCK_INIT;
  HANDLE wake = NULL;
  HANDLE thread = NULL;
  volatile LONG session = 0;
  bool stop_req = false;

  bool has_strip = false;
  int strip_gen = 0, strip_cnt = 0, strip_tw = 0, strip_th = 0;
  std::wstring strip_path;
  int64_t strip_total_ms = 0;
  int strip_src_w = 0, strip_src_h = 0;

  bool has_frame = false;
  int frame_id = 0, frame_ms = 0, frame_mw = 0, frame_mh = 0;
  std::wstring frame_path;
  int frame_src_w = 0, frame_src_h = 0;
};

static TrimWinState T;

static bool trim_open_reader(const std::wstring &path, ComPtr<IMFSourceReader> &out, int &dec_w, int &dec_h,
                             LONG &def_stride) {
  ComPtr<IMFAttributes> attr;
  MFCreateAttributes(&attr, 2);
  attr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
  attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
  ComPtr<IMFSourceReader> r;
  if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), attr.Get(), &r))) return false;
  r->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
  r->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
  ComPtr<IMFMediaType> mt;
  MFCreateMediaType(&mt);
  mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
  if (FAILED(r->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, mt.Get()))) return false;
  ComPtr<IMFMediaType> cur;
  if (SUCCEEDED(r->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) && cur) {
    UINT32 fw = 0, fh = 0;
    if (SUCCEEDED(MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &fw, &fh)) && fw > 0 && fh > 0) {
      dec_w = (int)fw;
      dec_h = (int)fh;
    }
    UINT32 raw_st = 0;
    if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_st)) && raw_st != 0) {
      def_stride = (LONG)raw_st;
    } else {
      LONG st = (LONG)(dec_w * 4);
      MFGetStrideForBitmapInfoHeader(MFVideoFormat_RGB32.Data1, (DWORD)dec_w, &st);
      def_stride = st;
    }
  }
  out = r;
  return true;
}

static bool trim_decode_sample_bgra(IMFSample *sample, int src_w, int src_h, int dec_w, int dec_h, LONG def_stride,
                                    std::vector<uint8_t> &bgra, int &out_w, int &out_h) {
  if (!sample) return false;
  BYTE *scan0 = NULL;
  LONG pitch = 0;
  ComPtr<IMFMediaBuffer> raw_buf;
  ComPtr<IMF2DBuffer> buf2d;
  bool locked_2d = false, locked_1d = false;
  DWORD bufs = 0;
  if (SUCCEEDED(sample->GetBufferCount(&bufs)) && bufs == 1 && SUCCEEDED(sample->GetBufferByIndex(0, &raw_buf)) &&
      SUCCEEDED(raw_buf.As(&buf2d)) && SUCCEEDED(buf2d->Lock2D(&scan0, &pitch))) {
    locked_2d = true;
  } else {
    raw_buf.Reset();
    if (SUCCEEDED(sample->ConvertToContiguousBuffer(&raw_buf))) {
      BYTE *p = NULL;
      DWORD len = 0;
      if (SUCCEEDED(raw_buf->Lock(&p, NULL, &len))) {
        LONG abs_st = def_stride < 0 ? -def_stride : def_stride;
        if (abs_st >= (LONG)(src_w * 4) && len >= (DWORD)((size_t)abs_st * (size_t)std::min(src_h, dec_h))) {
          scan0 = def_stride < 0 ? (p + (size_t)(dec_h - 1) * (size_t)abs_st) : p;
          pitch = def_stride;
          locked_1d = true;
        } else {
          raw_buf->Unlock();
        }
      }
    }
  }
  if (!locked_2d && !locked_1d) return false;
  out_w = std::min(src_w, dec_w);
  out_h = std::min(src_h, dec_h);
  bgra.resize((size_t)out_w * (size_t)out_h * 4);
  for (int y = 0; y < out_h; y++) {
    const uint8_t *s = scan0 + (ptrdiff_t)y * pitch;
    uint8_t *d = bgra.data() + (size_t)y * (size_t)out_w * 4;
    for (int x = 0; x < out_w; x++) {
      d[x * 4 + 0] = s[x * 4 + 0];
      d[x * 4 + 1] = s[x * 4 + 1];
      d[x * 4 + 2] = s[x * 4 + 2];
      d[x * 4 + 3] = 255;
    }
  }
  if (locked_2d) buf2d->Unlock2D();
  else raw_buf->Unlock();
  return true;
}

static void trim_blit_scaled(const uint8_t *src, int sw, int sh, uint8_t *dst, int dst_w, int dx, int dw, int dh,
                             bool cover) {
  int cx0 = 0, cy0 = 0, cw = sw, ch = sh;
  if (cover && sw > 0 && sh > 0) {
    double s_asp = (double)sw / sh, d_asp = (double)dw / dh;
    if (s_asp > d_asp) {
      cw = std::max(1, std::min(sw, (int)(sh * d_asp + 0.5)));
      cx0 = (sw - cw) / 2;
    } else {
      ch = std::max(1, std::min(sh, (int)(sw / d_asp + 0.5)));
      cy0 = (sh - ch) / 2;
    }
  }
  for (int y = 0; y < dh; y++) {
    int y0 = cy0 + y * ch / dh, y1 = std::min(sh, std::max(y0 + 1, cy0 + (y + 1) * ch / dh));
    uint8_t *d = dst + ((size_t)y * (size_t)dst_w + (size_t)dx) * 4;
    for (int x = 0; x < dw; x++) {
      int x0 = cx0 + x * cw / dw, x1 = std::min(sw, std::max(x0 + 1, cx0 + (x + 1) * cw / dw));
      uint32_t sb = 0, sg = 0, sr = 0, cnt = 0;
      for (int yy = y0; yy < y1; yy++) {
        const uint8_t *srp = src + (size_t)yy * (size_t)sw * 4;
        for (int xx = x0; xx < x1; xx++, cnt++) {
          sb += srp[xx * 4 + 0];
          sg += srp[xx * 4 + 1];
          sr += srp[xx * 4 + 2];
        }
      }
      if (cnt == 0) cnt = 1;
      d[x * 4 + 0] = (uint8_t)(sb / cnt);
      d[x * 4 + 1] = (uint8_t)(sg / cnt);
      d[x * 4 + 2] = (uint8_t)(sr / cnt);
      d[x * 4 + 3] = 255;
    }
  }
}

static bool trim_seek_read_bgra(IMFSourceReader *r, int src_w, int src_h, int &dec_w, int &dec_h, LONG &def_stride,
                                int target_ms, int &last_ms, std::vector<uint8_t> &bgra, int &bw, int &bh,
                                int &actual_ms) {
  LONGLONG target_hns = (LONGLONG)target_ms * 10000LL;
  if (last_ms < 0 || target_ms < last_ms || target_ms - last_ms > 800) {
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_I8;
    pv.hVal.QuadPart = target_hns;
    r->SetCurrentPosition(GUID_NULL, pv);
    PropVariantClear(&pv);
  }
  ComPtr<IMFSample> best;
  LONGLONG best_ts = 0;
  for (int guard = 0; guard < 180; guard++) {
    DWORD sidx = 0, flags = 0;
    LONGLONG ts = 0;
    ComPtr<IMFSample> smp;
    HRESULT hr = r->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &sidx, &flags, &ts, &smp);
    if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
    if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
      ComPtr<IMFMediaType> cur;
      if (SUCCEEDED(r->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) && cur) {
        UINT32 fw = 0, fh = 0;
        if (SUCCEEDED(MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &fw, &fh)) && fw > 0 && fh > 0) {
          dec_w = (int)fw;
          dec_h = (int)fh;
        }
        UINT32 raw_st = 0;
        if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_st)) && raw_st != 0) def_stride = (LONG)raw_st;
      }
    }
    if (smp) {
      best = smp;
      best_ts = ts;
      if (ts >= target_hns) break;
    }
  }
  if (!best) return false;
  actual_ms = (int)(best_ts / 10000LL);
  last_ms = actual_ms;
  return trim_decode_sample_bgra(best.Get(), src_w, src_h, dec_w, dec_h, def_stride, bgra, bw, bh);
}

static DWORD WINAPI trim_worker(LPVOID) {
  HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  bool mf_ok = mf_begin();
  ComPtr<IMFSourceReader> reader;
  std::wstring reader_path;
  int dec_w = 0, dec_h = 0;
  LONG def_stride = 0;
  int last_ms = -1;
  std::vector<uint8_t> bgra;

  for (;;) {
    bool do_strip = false, do_frame = false, stop_now = false;
    int s_gen = 0, s_cnt = 0, s_tw = 0, s_th = 0, s_sw = 0, s_sh = 0;
    int64_t s_total = 0;
    std::wstring s_path;
    int f_id = 0, f_ms = 0, f_mw = 0, f_mh = 0, f_sw = 0, f_sh = 0;
    std::wstring f_path;
    AcquireSRWLockExclusive(&T.lock);
    LONG sess = InterlockedCompareExchange(&T.session, 0, 0);
    if (T.stop_req) {
      stop_now = true;
    } else if (T.has_frame) {
      do_frame = true;
      T.has_frame = false;
      f_id = T.frame_id;
      f_ms = T.frame_ms;
      f_mw = T.frame_mw;
      f_mh = T.frame_mh;
      f_path = T.frame_path;
      f_sw = T.frame_src_w;
      f_sh = T.frame_src_h;
    } else if (T.has_strip) {
      do_strip = true;
      T.has_strip = false;
      s_gen = T.strip_gen;
      s_cnt = T.strip_cnt;
      s_tw = T.strip_tw;
      s_th = T.strip_th;
      s_path = T.strip_path;
      s_total = T.strip_total_ms;
      s_sw = T.strip_src_w;
      s_sh = T.strip_src_h;
    }
    ReleaseSRWLockExclusive(&T.lock);

    if (stop_now) break;
    if (!do_frame && !do_strip) {
      WaitForSingleObject(T.wake, 5000);
      AcquireSRWLockShared(&T.lock);
      bool idle_exit = T.stop_req || (!T.has_frame && !T.has_strip);
      ReleaseSRWLockShared(&T.lock);
      if (idle_exit) {
        reader.Reset();
        reader_path.clear();
        last_ms = -1;
      }
      continue;
    }
    if (!mf_ok) continue;

    if (do_frame && !f_path.empty()) {
      if (!reader || reader_path != f_path) {
        reader.Reset();
        reader_path.clear();
        last_ms = -1;
        dec_w = f_sw;
        dec_h = f_sh;
        def_stride = (LONG)(f_sw * 4);
        if (trim_open_reader(f_path, reader, dec_w, dec_h, def_stride)) reader_path = f_path;
      }
      int bw = 0, bh = 0, ams = f_ms;
      if (reader && trim_seek_read_bgra(reader.Get(), f_sw, f_sh, dec_w, dec_h, def_stride, f_ms, last_ms, bgra, bw, bh,
                                        ams)) {
        if (InterlockedCompareExchange(&T.session, 0, 0) == sess) {
          double s = std::min(1.0, std::min((double)f_mw / std::max(1, bw), (double)f_mh / std::max(1, bh)));
          int ow = std::max(2, (int)(bw * s + 0.5));
          int oh = std::max(2, (int)(bh * s + 0.5));
          std::vector<uint8_t> bmp(54 + (size_t)ow * (size_t)oh * 4);
          rec_bmp_header(bmp.data(), ow, oh);
          trim_blit_scaled(bgra.data(), bw, bh, bmp.data() + 54, ow, 0, ow, oh, false);
          char j[128];
          int n = snprintf(j, sizeof j, "{\"do\":\"rec-frame\",\"id\":%d,\"ms\":%d,\"w\":%d,\"h\":%d}", f_id, ams, ow, oh);
          if (n > 0) mb_post("ps", j, ps_print_len(n, sizeof j), bmp.data(), bmp.size());
        }
      }
    } else if (do_strip && !s_path.empty()) {
      ComPtr<IMFSourceReader> sr;
      int sdw = s_sw, sdh = s_sh;
      LONG sst = (LONG)(s_sw * 4);
      if (trim_open_reader(s_path, sr, sdw, sdh, sst)) {
        int total_w = s_cnt * s_tw;
        std::vector<uint8_t> bmp(54 + (size_t)total_w * (size_t)s_th * 4, 0);
        rec_bmp_header(bmp.data(), total_w, s_th);
        int slast = -1;
        bool any = false;
        for (int i = 0; i < s_cnt; i++) {
          if (InterlockedCompareExchange(&T.session, 0, 0) != sess) break;
          int tms = s_cnt > 1 ? (int)((double)s_total * ((double)i + 0.5) / (double)s_cnt) : 0;
          int bw = 0, bh = 0, ams = tms;
          if (trim_seek_read_bgra(sr.Get(), s_sw, s_sh, sdw, sdh, sst, tms, slast, bgra, bw, bh, ams)) {
            trim_blit_scaled(bgra.data(), bw, bh, bmp.data() + 54, total_w, i * s_tw, s_tw, s_th, true);
            any = true;
          }
        }
        if (any && InterlockedCompareExchange(&T.session, 0, 0) == sess) {
          char j[128];
          int n = snprintf(j, sizeof j, "{\"do\":\"rec-strip\",\"gen\":%d,\"w\":%d,\"h\":%d}", s_gen, total_w, s_th);
          if (n > 0) mb_post("ps", j, ps_print_len(n, sizeof j), bmp.data(), bmp.size());
        }
      }
    }
  }

  reader.Reset();
  if (mf_ok) mf_end();
  if (SUCCEEDED(co)) CoUninitialize();
  return 0;
}

static void trim_ensure_worker() {
  if (!T.wake) T.wake = CreateEventW(NULL, FALSE, FALSE, NULL);
  if (T.wake && !T.thread) {
    T.stop_req = false;
    T.thread = CreateThread(NULL, 0, trim_worker, NULL, 0, NULL);
  }
}

extern "C" {

int32_t ps_rec_prepare(int32_t x, int32_t y, int32_t w, int32_t h) {
  if (InterlockedCompareExchange(&R.running, 0, 0) != 0 || InterlockedCompareExchange(&R.exporting, 0, 0) != 0) return 0;
  rec_frame_hide();
  rec_draw_close();
  R.ui_hwnds.clear();
  if (w < 16 || h < 16) return 0;
  POINT c = {x + w / 2, y + h / 2};
  HMONITOR mon = MonitorFromPoint(c, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi = {};
  mi.cbSize = sizeof mi;
  if (!GetMonitorInfoW(mon, &mi)) return 0;
  if (x < mi.rcMonitor.left) {
    w -= mi.rcMonitor.left - x;
    x = mi.rcMonitor.left;
  }
  if (y < mi.rcMonitor.top) {
    h -= mi.rcMonitor.top - y;
    y = mi.rcMonitor.top;
  }
  if (x + w > mi.rcMonitor.right) w = mi.rcMonitor.right - x;
  if (y + h > mi.rcMonitor.bottom) h = mi.rcMonitor.bottom - y;
  w &= ~1;
  h &= ~1;
  if (w < 16 || h < 16) return 0;
  R.prepared = 1;
  R.x = x;
  R.y = y;
  R.w = w;
  R.h = h;
  R.aspect_w = 0;
  R.aspect_h = 0;
  R.mon = mon;
  R.mx = mi.rcMonitor.left;
  R.my = mi.rcMonitor.top;
  R.mw = mi.rcMonitor.right - mi.rcMonitor.left;
  R.mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
  rec_draw_open(x, y, w, h);
  if (!getenv("PINSHOT_TEST_CLOAKED") || !getenv("PINSHOT_TEST_CLOAKED")[0]) rec_frame_show(RGB(0x2F, 0x9B, 0xFF), 0, 1);
  return 1;
}

uint8_t *ps_rec_rect(void) {
  if (!R.prepared) return ps_buf_empty();
  char s[64];
  int n = snprintf(s, sizeof s, "%d,%d,%d,%d", R.x, R.y, R.w, R.h);
  return rec_bytes_of(s, ps_print_len(n, sizeof s));
}

void ps_rec_set_aspect(int32_t rw, int32_t rh) {
  if (rw > 0 && rh > 0) {
    R.aspect_w = rw;
    R.aspect_h = rh;
  } else {
    R.aspect_w = 0;
    R.aspect_h = 0;
  }
}

void ps_rec_set_rect(int32_t x, int32_t y, int32_t w, int32_t h) {
  if (!R.prepared || InterlockedCompareExchange(&R.running, 0, 0) != 0) return;
  int ml = R.mx, mt = R.my, mr = R.mx + R.mw, mb = R.my + R.mh;
  if (x < ml) {
    w -= ml - x;
    x = ml;
  }
  if (y < mt) {
    h -= mt - y;
    y = mt;
  }
  if (x + w > mr) w = mr - x;
  if (y + h > mb) h = mb - y;
  w &= ~1;
  h &= ~1;
  if (w < 16 || h < 16) return;
  R.x = x;
  R.y = y;
  R.w = w;
  R.h = h;
  if (R.frame) ps_update_region_frame(R.frame, R.x, R.y, R.w, R.h, R.frame_color, R.frame_dashed, R.frame_interactive);
  rec_draw_open(R.x, R.y, R.w, R.h);
}

static bool reg_value_is_deny(HKEY root, const wchar_t *subkey) {
  HKEY hk = NULL;
  if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hk) != ERROR_SUCCESS) return false;
  wchar_t val[64] = {};
  DWORD cb = sizeof(val) - sizeof(wchar_t);
  DWORD type = 0;
  bool deny = false;
  if (RegQueryValueExW(hk, L"Value", NULL, &type, (LPBYTE)val, &cb) == ERROR_SUCCESS && type == REG_SZ) {
    if (_wcsicmp(val, L"Deny") == 0) deny = true;
  }
  RegCloseKey(hk);
  return deny;
}

int32_t ps_mic_perm(void) {
  const wchar_t *kBase = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\microphone";
  const wchar_t *kNonPkg = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\microphone\\NonPackaged";
  if (reg_value_is_deny(HKEY_CURRENT_USER, kBase) ||
      reg_value_is_deny(HKEY_CURRENT_USER, kNonPkg) ||
      reg_value_is_deny(HKEY_LOCAL_MACHINE, kBase)) {
    return 2;
  }
  return 1;
}

void ps_mic_request_perm(void) {
  int32_t p = ps_mic_perm();
  char buf[64];
  int n = snprintf(buf, sizeof buf, "{\"do\":\"rec-mic-perm\",\"perm\":%d}", p);
  if (n > 0) mb_post("ps", buf, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1, NULL, 0);
}

uint8_t *ps_mic_devices(void) {
  HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  bool co_init = SUCCEEDED(co);

  std::string def_id, def_name;
  std::string out = "{\"default_id\":\"";
  std::vector<std::pair<std::string, std::string>> devs;

  {
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
      ComPtr<IMMDevice> def_dev;
      if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &def_dev)) && def_dev) {
        LPWSTR wid = NULL;
        if (SUCCEEDED(def_dev->GetId(&wid)) && wid) {
          def_id = wide_to_utf8(wid);
          CoTaskMemFree(wid);
        }
      }
      ComPtr<IMMDeviceCollection> coll;
      if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &coll)) && coll) {
        UINT cnt = 0;
        coll->GetCount(&cnt);
        for (UINT i = 0; i < cnt; i++) {
          ComPtr<IMMDevice> dev;
          if (FAILED(coll->Item(i, &dev)) || !dev) continue;
          LPWSTR wid = NULL;
          if (FAILED(dev->GetId(&wid)) || !wid) continue;
          std::string id = wide_to_utf8(wid);
          CoTaskMemFree(wid);
          std::string name;
          ComPtr<IPropertyStore> store;
          if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store)) && store) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(store->GetValue(PS_PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
              name = wide_to_utf8(pv.pwszVal);
            }
            PropVariantClear(&pv);
          }
          if (id.empty() || name.empty()) continue;
          if (!def_id.empty() && id == def_id) def_name = name;
          devs.push_back({id, name});
        }
      }
    }
  }
  if (def_name.empty() && !devs.empty()) {
    def_id = devs[0].first;
    def_name = devs[0].second;
  }

  out += json_escape(def_id);
  out += "\",\"default_name\":\"";
  out += json_escape(def_name);
  out += "\",\"devices\":[";
  for (size_t i = 0; i < devs.size(); i++) {
    if (i > 0) out += ",";
    out += "{\"id\":\"";
    out += json_escape(devs[i].first);
    out += "\",\"name\":\"";
    out += json_escape(devs[i].second);
    out += "\"}";
  }
  out += "]}";

  if (co_init) CoUninitialize();
  return rec_bytes_of(out.data(), out.size());
}

struct PsMicNotifyClient : public IMMNotificationClient {
  LONG ref = 1;
  ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref); }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG r = (ULONG)InterlockedDecrement(&ref);
    if (r == 0) delete this;
    return r;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, VOID **ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
      *ppv = static_cast<IMMNotificationClient *>(this);
      AddRef();
      return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
  }
  static void notify() {
    const char *msg = "{\"do\":\"rec-mic-devices\"}";
    mb_post("ps", msg, strlen(msg), NULL, 0);
  }
  HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
    notify();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
    notify();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
    notify();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole, LPCWSTR) override {
    if (flow == eCapture) notify();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
};

static SRWLOCK g_mic_watch_lock = SRWLOCK_INIT;
static IMMDeviceEnumerator *g_mic_watch_enum = NULL;
static PsMicNotifyClient *g_mic_watch_client = NULL;
static bool g_mic_watch_co = false;

void ps_mic_watch(int32_t on) {
  AcquireSRWLockExclusive(&g_mic_watch_lock);
  if (on && !g_mic_watch_enum) {
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    bool co_init = SUCCEEDED(co);
    IMMDeviceEnumerator *en = NULL;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, IID_PPV_ARGS(&en))) && en) {
      PsMicNotifyClient *cl = new PsMicNotifyClient();
      if (SUCCEEDED(en->RegisterEndpointNotificationCallback(cl))) {
        g_mic_watch_enum = en;
        g_mic_watch_client = cl;
        g_mic_watch_co = co_init;
      } else {
        cl->Release();
        en->Release();
        if (co_init) CoUninitialize();
      }
    } else if (co_init) {
      CoUninitialize();
    }
  } else if (!on && g_mic_watch_enum) {
    if (g_mic_watch_client) {
      g_mic_watch_enum->UnregisterEndpointNotificationCallback(g_mic_watch_client);
      g_mic_watch_client->Release();
      g_mic_watch_client = NULL;
    }
    g_mic_watch_enum->Release();
    g_mic_watch_enum = NULL;
    if (g_mic_watch_co) {
      g_mic_watch_co = false;
      CoUninitialize();
    }
  }
  ReleaseSRWLockExclusive(&g_mic_watch_lock);
}

int32_t ps_rec_start_mic(int32_t fps, int32_t cursor, int32_t audio_mask, const uint8_t *mic_id, int64_t mic_id_len) {
  if (!R.prepared || InterlockedCompareExchange(&R.running, 0, 0) != 0) return 0;
  if (R.rec_thread) {
    WaitForSingleObject(R.rec_thread, 3000);
    CloseHandle(R.rec_thread);
    R.rec_thread = NULL;
  }
  R.fps = fps < 10 ? 10 : (fps > 120 ? 120 : fps);
  R.cursor = cursor ? 1 : 0;
  R.want_audio = (audio_mask & 1) ? 1 : 0;
  R.want_mic = ((audio_mask & 2) && ps_mic_perm() == 1) ? 1 : 0;
  int mlen = (mic_id && mic_id_len > 0 && mic_id_len <= 0x7FFFFFFF) ? (int)mic_id_len : 0;
  R.mic_id = mlen > 0 ? utf8_to_wide((const char *)mic_id, mlen) : L"";
  InterlockedExchange(&R.stop_req, 0);
  InterlockedExchange(&R.pause_req, 0);
  if (!R.wake_ev) R.wake_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
  ResetEvent(R.wake_ev);
  InterlockedExchange(&R.running, 1);
  LONG session = InterlockedCompareExchange(&R.session, 0, 0);
  R.rec_thread = CreateThread(NULL, 0, rec_worker, (LPVOID)(intptr_t)session, 0, NULL);
  if (!R.rec_thread) {
    InterlockedExchange(&R.running, 0);
    return 0;
  }
  rec_frame_show(RGB(0xEF, 0x44, 0x44), 0, 0);
  rec_draw_set_recording(1, R.cursor);
  return 1;
}

int32_t ps_rec_start(int32_t fps, int32_t cursor, int32_t audio) {
  return ps_rec_start_mic(fps, cursor, audio ? 1 : 0, NULL, 0);
}

void ps_rec_pause(int32_t on) {
  if (InterlockedCompareExchange(&R.running, 0, 0) == 0) return;
  int p = on ? 1 : 0;
  InterlockedExchange(&R.pause_req, p);
  if (R.wake_ev) SetEvent(R.wake_ev);
  rec_draw_set_recording(p ? 0 : 1, R.cursor);
  rec_frame_show(p ? RGB(0xF5, 0xA5, 0x24) : RGB(0xEF, 0x44, 0x44), p, 0);
}

void ps_rec_stop(int32_t cancel) {
  rec_frame_hide();
  rec_draw_close();
  if (InterlockedCompareExchange(&R.running, 0, 0) == 0) return;
  InterlockedExchange(&R.stop_req, cancel ? 2 : 1);
  if (R.wake_ev) SetEvent(R.wake_ev);
}

int32_t ps_rec_export(const uint8_t *dest_path, int64_t dest_path_len, int32_t fmt, int32_t quality, int32_t max_side,
                      int32_t gif_fps, int32_t start_ms, int32_t end_ms, int32_t audio_mode) {
  if (InterlockedCompareExchange(&R.exporting, 0, 0) != 0 && R.exp_thread &&
      WaitForSingleObject(R.exp_thread, 3000) != WAIT_OBJECT_0)
    return 0;
  if (InterlockedCompareExchange(&R.exporting, 0, 0) != 0) return 0;
  if (R.exp_thread) {
    CloseHandle(R.exp_thread);
    R.exp_thread = NULL;
  }
  int len = (dest_path && dest_path_len > 0 && dest_path_len <= 0x7FFFFFFF) ? (int)dest_path_len : 0;
  ExportJob *job = new ExportJob();
  job->dst = utf8_to_wide((const char *)dest_path, len);
  AcquireSRWLockShared(&R.lock);
  job->src = R.master_path;
  job->mic_path = R.master_mic_path;
  job->master_codec = R.master_codec;
  job->orig_bytes = R.master_bytes;
  job->total_ms = R.master_ms;
  job->src_w = R.master_w;
  job->src_h = R.master_h;
  job->src_fps = R.master_fps;
  job->src_audio_mask = R.master_audio;
  ReleaseSRWLockShared(&R.lock);
  if (job->src.empty() || job->dst.empty()) {
    delete job;
    return 0;
  }
  job->fmt = fmt;
  job->quality = quality;
  job->max_side = max_side;
  job->gif_fps = gif_fps;
  job->start_ms = start_ms;
  job->end_ms = end_ms;
  job->audio_mode = audio_mode;
  job->gen = InterlockedIncrement(&R.exp_gen);
  InterlockedExchange(&R.exporting, 1);
  // The export worker enters Pion while the main thread can continue running UI code.
  if (fmt == 2) pion_enter_mt();
  R.exp_thread = CreateThread(NULL, 0, export_worker, job, 0, NULL);
  if (!R.exp_thread) {
    delete job;
    InterlockedExchange(&R.exporting, 0);
    return 0;
  }
  return 1;
}

void ps_rec_strip(int32_t gen, int32_t count, int32_t thumb_w, int32_t thumb_h) {
  std::wstring path;
  int64_t total_ms = 0;
  int sw = 0, sh = 0;
  AcquireSRWLockShared(&R.lock);
  path = R.master_path;
  total_ms = R.master_ms;
  sw = R.master_w;
  sh = R.master_h;
  ReleaseSRWLockShared(&R.lock);
  if (path.empty() || sw <= 0 || sh <= 0) return;
  AcquireSRWLockExclusive(&T.lock);
  trim_ensure_worker();
  T.strip_gen = gen;
  T.strip_cnt = std::max(1, std::min(20, (int)count));
  T.strip_tw = std::max(16, std::min(160, (int)thumb_w));
  T.strip_th = std::max(16, std::min(120, (int)thumb_h));
  T.strip_path = path;
  T.strip_total_ms = std::max<int64_t>(1, total_ms);
  T.strip_src_w = sw;
  T.strip_src_h = sh;
  T.has_strip = true;
  ReleaseSRWLockExclusive(&T.lock);
  if (T.wake) SetEvent(T.wake);
}

void ps_rec_frame(int32_t req_id, int32_t ms, int32_t max_w, int32_t max_h) {
  std::wstring path;
  int sw = 0, sh = 0;
  AcquireSRWLockShared(&R.lock);
  path = R.master_path;
  sw = R.master_w;
  sh = R.master_h;
  ReleaseSRWLockShared(&R.lock);
  if (path.empty() || sw <= 0 || sh <= 0) return;
  AcquireSRWLockExclusive(&T.lock);
  trim_ensure_worker();
  T.frame_id = req_id;
  T.frame_ms = ms < 0 ? 0 : ms;
  T.frame_mw = std::max(32, std::min(1920, (int)max_w));
  T.frame_mh = std::max(32, std::min(1080, (int)max_h));
  T.frame_path = path;
  T.frame_src_w = sw;
  T.frame_src_h = sh;
  T.has_frame = true;
  ReleaseSRWLockExclusive(&T.lock);
  if (T.wake) SetEvent(T.wake);
}

static SRWLOCK g_master_rd_lock = SRWLOCK_INIT;
static HANDLE g_master_rd_h = INVALID_HANDLE_VALUE;
static std::wstring g_master_rd_path;

static void rec_master_rd_close(void) {
  AcquireSRWLockExclusive(&g_master_rd_lock);
  if (g_master_rd_h != INVALID_HANDLE_VALUE) {
    CloseHandle(g_master_rd_h);
    g_master_rd_h = INVALID_HANDLE_VALUE;
  }
  g_master_rd_path.clear();
  ReleaseSRWLockExclusive(&g_master_rd_lock);
}

double ps_rec_master_size(void) {
  AcquireSRWLockShared(&R.lock);
  std::wstring p = R.master_path;
  ReleaseSRWLockShared(&R.lock);
  if (p.empty()) return 0.0;
  WIN32_FILE_ATTRIBUTE_DATA fa = {};
  if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa)) return 0.0;
  return (double)(((uint64_t)fa.nFileSizeHigh << 32) | (uint64_t)fa.nFileSizeLow);
}

uint8_t *ps_rec_master_read(double offset, int32_t length) {
  if (length <= 0 || offset < 0.0) return ps_buf_empty();
  AcquireSRWLockShared(&R.lock);
  std::wstring p = R.master_path;
  ReleaseSRWLockShared(&R.lock);
  if (p.empty()) return ps_buf_empty();
  uint8_t *out = ps_buf_alloc((size_t)length);
  if (!out) return ps_buf_empty();
  DWORD got = 0;
  AcquireSRWLockExclusive(&g_master_rd_lock);
  if (g_master_rd_h == INVALID_HANDLE_VALUE || g_master_rd_path != p) {
    if (g_master_rd_h != INVALID_HANDLE_VALUE) CloseHandle(g_master_rd_h);
    g_master_rd_h = CreateFileW(p.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    g_master_rd_path = (g_master_rd_h != INVALID_HANDLE_VALUE) ? p : L"";
  }
  if (g_master_rd_h != INVALID_HANDLE_VALUE) {
    OVERLAPPED ov = {};
    uint64_t off = (uint64_t)offset;
    ov.Offset = (DWORD)off;
    ov.OffsetHigh = (DWORD)(off >> 32);
    if (!ReadFile(g_master_rd_h, out, (DWORD)length, &got, &ov)) got = 0;
  }
  ReleaseSRWLockExclusive(&g_master_rd_lock);
  if (got == 0) {
    ps_buf_free(out);
    return ps_buf_empty();
  }
  if ((int32_t)got == length) return out;
  uint8_t *trimmed = ps_buf_from_bytes(out, (size_t)got);
  ps_buf_free(out);
  return trimmed ? trimmed : ps_buf_empty();
}

static HANDLE trim_stop() {
  HANDLE th = NULL;
  AcquireSRWLockExclusive(&T.lock);
  InterlockedIncrement(&T.session);
  T.has_frame = false;
  T.has_strip = false;
  T.frame_path.clear();
  T.strip_path.clear();
  if (T.thread && !T.stop_req) {
    T.stop_req = true;
    th = T.thread;
    SetEvent(T.wake);
  }
  ReleaseSRWLockExclusive(&T.lock);
  return th;
}

static DWORD WINAPI trim_reap(LPVOID th) {
  WaitForSingleObject(th, INFINITE);
  AcquireSRWLockExclusive(&T.lock);
  CloseHandle(th);
  T.thread = NULL;
  if (T.has_frame || T.has_strip) trim_ensure_worker();
  ReleaseSRWLockExclusive(&T.lock);
  return 0;
}

void ps_rec_export_cancel(void) { InterlockedIncrement(&R.exp_gen); }

int32_t ps_rec_reuse(const uint8_t *src_path, int64_t src_path_len, const uint8_t *dst_path, int64_t dst_path_len) {
  int slen = (src_path && src_path_len > 0 && src_path_len <= 0x7FFFFFFF) ? (int)src_path_len : 0;
  int dlen = (dst_path && dst_path_len > 0 && dst_path_len <= 0x7FFFFFFF) ? (int)dst_path_len : 0;
  std::wstring src = utf8_to_wide((const char *)src_path, slen);
  if (src.empty()) return 0;
  DWORD attr = GetFileAttributesW(src.c_str());
  if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) || file_size_of(src) == 0)
    return 0;
  std::wstring dst = dlen > 0 ? utf8_to_wide((const char *)dst_path, dlen) : std::wstring();
  if (dst.empty() || _wcsicmp(src.c_str(), dst.c_str()) == 0) {
    return 1;
  }
  rec_make_dirs(dst);
  if (!CopyFileW(src.c_str(), dst.c_str(), FALSE)) return -1;
  return 1;
}

static volatile LONG g_av1 = -1;
static DWORD WINAPI av1_probe(LPVOID) {
  int here = 0;
  HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  if (mf_begin()) {
    MFT_REGISTER_TYPE_INFO ot = {MFMediaType_Video, PS_MFVideoFormat_AV1};
    IMFActivate **acts = NULL;
    UINT32 cnt = 0;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                           MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER, NULL, &ot,
                           &acts, &cnt);
    if (SUCCEEDED(hr) && acts) {
      for (UINT32 i = 0; i < cnt; i++)
        if (acts[i]) acts[i]->Release();
      CoTaskMemFree(acts);
    }
    here = (SUCCEEDED(hr) && cnt > 0) ? 1 : 0;
    mf_end();
  }
  if (SUCCEEDED(co)) CoUninitialize();
  InterlockedExchange(&g_av1, here);
  char buf[48];
  int n = snprintf(buf, sizeof buf, "{\"do\":\"rec-av1\",\"on\":%d}", here);
  if (n > 0) mb_post("ps", buf, ps_print_len(n, sizeof buf), NULL, 0);
  return 0;
}

int32_t ps_rec_has_av1(void) {
  LONG v = InterlockedCompareExchange(&g_av1, 0, 0);
  if (v >= 0) return v;
  if (v == -1 && InterlockedCompareExchange(&g_av1, -2, -1) == -1) {
    HANDLE t = CreateThread(NULL, 0, av1_probe, NULL, 0, NULL);
    if (t) CloseHandle(t);
    else InterlockedExchange(&g_av1, 0);
  }
  return -1;
}

uint8_t *ps_rec_preview(void) {
  AcquireSRWLockShared(&R.lock);
  uint8_t *b = R.preview_bmp.empty() ? ps_buf_empty()
                                     : rec_bytes_of(R.preview_bmp.data(), R.preview_bmp.size());
  ReleaseSRWLockShared(&R.lock);
  return b;
}

struct EndedRec {
  HANDLE rec_thread, exp_thread, trim_thread;
  std::wstring master_path;
  std::wstring master_mic_path;
};

static DWORD WINAPI rec_reaper(LPVOID arg) {
  EndedRec *e = (EndedRec *)arg;
  if (e->trim_thread) trim_reap(e->trim_thread);
  if (e->rec_thread) {
    WaitForSingleObject(e->rec_thread, INFINITE);
    CloseHandle(e->rec_thread);
  }
  if (e->exp_thread) {
    WaitForSingleObject(e->exp_thread, INFINITE);
    CloseHandle(e->exp_thread);
  }
  if (!e->master_path.empty()) DeleteFileW(e->master_path.c_str());
  if (!e->master_mic_path.empty()) DeleteFileW(e->master_mic_path.c_str());
  delete e;
  return 0;
}

void ps_rec_end(void) {
  ps_mic_watch(0);
  rec_master_rd_close();
  rec_frame_hide();
  rec_draw_close();
  R.ui_hwnds.clear();
  HANDLE tth = trim_stop();
  AcquireSRWLockExclusive(&R.lock);
  InterlockedIncrement(&R.session);
  EndedRec *e = new EndedRec();
  e->master_path.swap(R.master_path);
  e->master_mic_path.swap(R.master_mic_path);
  R.master_bytes = 0;
  R.master_audio = 0;
  R.preview_bmp.clear();
  R.preview_bmp.shrink_to_fit();
  ReleaseSRWLockExclusive(&R.lock);
  if (InterlockedCompareExchange(&R.running, 0, 0) != 0) {
    InterlockedExchange(&R.stop_req, 2);
    if (R.wake_ev) SetEvent(R.wake_ev);
  }
  InterlockedIncrement(&R.exp_gen);
  e->rec_thread = R.rec_thread;
  e->exp_thread = R.exp_thread;
  e->trim_thread = tth;
  R.rec_thread = NULL;
  R.exp_thread = NULL;
  R.prepared = 0;
  R.aspect_w = 0;
  R.aspect_h = 0;
  if (!e->rec_thread && !e->exp_thread && !e->trim_thread) {
    if (!e->master_path.empty()) DeleteFileW(e->master_path.c_str());
    if (!e->master_mic_path.empty()) DeleteFileW(e->master_mic_path.c_str());
    delete e;
    return;
  }
  HANDLE t = CreateThread(NULL, 0, rec_reaper, e, 0, NULL);
  if (t) {
    CloseHandle(t);
  } else {
    rec_reaper(e);
  }
}

static void rec_sweep_ext(const wchar_t *tmp, const wchar_t *ext) {
  wchar_t pat[MAX_PATH + 32] = {};
  swprintf_s(pat, L"%lsPinShot_rec_*%ls", tmp, ext);
  WIN32_FIND_DATAW fd;
  HANDLE f = FindFirstFileW(pat, &fd);
  if (f == INVALID_HANDLE_VALUE) return;
  do {
    unsigned long pid = wcstoul(fd.cFileName + wcslen(L"PinShot_rec_"), NULL, 10);
    bool alive = false;
    if (pid != 0) {
      HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, (DWORD)pid);
      if (p) {
        alive = WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
        CloseHandle(p);
      } else {
        alive = GetLastError() == ERROR_ACCESS_DENIED;
      }
    }
    if (!alive) {
      wchar_t full[MAX_PATH * 2];
      swprintf_s(full, L"%ls%ls", tmp, fd.cFileName);
      DeleteFileW(full);
    }
  } while (FindNextFileW(f, &fd));
  FindClose(f);
}

static DWORD WINAPI rec_sweep_work(LPVOID) {
  wchar_t tmp[MAX_PATH] = {};
  DWORD n = GetTempPathW(MAX_PATH, tmp);
  if (n == 0 || n >= MAX_PATH) return 0;
  rec_sweep_ext(tmp, L".mp4");
  rec_sweep_ext(tmp, L".pcm");
  return 0;
}

void ps_rec_sweep_temp(void) {
  HANDLE t = CreateThread(NULL, 64 * 1024, rec_sweep_work, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
  if (t) CloseHandle(t);
}

void ps_rec_quit(void) {
  ps_mic_watch(0);
  rec_master_rd_close();
  AcquireSRWLockShared(&R.lock);
  std::wstring p = R.master_path;
  std::wstring mp = R.master_mic_path;
  ReleaseSRWLockShared(&R.lock);
  if (!p.empty()) DeleteFileW(p.c_str());
  if (!mp.empty()) DeleteFileW(mp.c_str());
}

extern void mb_app_next_clear(void);
extern void mb_app_next_clear_ex(int clear, int no_activate);

void ps_next_win_clear(void) {
  mb_app_next_clear();
}

// (Invar's mb_app_next_clear also opens the window without activating it; panels that take keys need the focus)
void ps_next_win_clear_active(void) {
  const char *cl = getenv("PINSHOT_TEST_CLOAKED");
  mb_app_next_clear_ex(1, (cl && cl[0]) ? 1 : 0);
}

extern void mb_render_set_clear(int wid, int on);

void ps_rec_exclude(int32_t wid) {
  HWND h = (HWND)mb_app_hwnd_of(wid);
  if (!h) return;
  if (std::find(R.ui_hwnds.begin(), R.ui_hwnds.end(), h) == R.ui_hwnds.end()) {
    R.ui_hwnds.push_back(h);
  }
  mb_render_set_clear(wid, 1);
  DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_DONOTROUND;
  DwmSetWindowAttribute(h, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof corner);
  COLORREF no_border = 0xFFFFFFFEu;
  DwmSetWindowAttribute(h, 34 /* DWMWA_BORDER_COLOR */, &no_border, sizeof no_border);
  const char *cl = getenv("PINSHOT_TEST_CLOAKED");
  if (!cl || !cl[0]) rec_exclude_hwnd(h);
  rec_frame_keep_below();
}

}
