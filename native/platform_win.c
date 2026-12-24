#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include "rec_math.h"
#include "wgc_shm.h"
#include "test_mode.h"
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <psapi.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <mmsystem.h>
#include <wtsapi32.h>
#include <dpapi.h>
#include "wic_util_win.h"
#include "ps_buf.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "crypt32.lib")

extern void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen);
extern void *mb_app_hwnd_of(int wid);

int64_t ps_buf_len(const void *p) {
  if (!p) return 0;
  const ps_buf_hdr_t *h = ((const ps_buf_hdr_t *)p) - 1;
  return (int64_t)h->len;
}

void ps_buf_free(void *p) {
  if (!p) return;
  ps_buf_hdr_t *h = ((ps_buf_hdr_t *)p) - 1;
  free(h);
}

static uint8_t *ps_bytes(const void *p, size_t n) {
  return ps_buf_from_bytes(p, n);
}

static uint8_t *ps_text(const char *s) { return ps_bytes(s, strlen(s)); }

static wchar_t *ps_wide(const char *utf8) {
  int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
  wchar_t *w = (wchar_t *)malloc(sizeof(wchar_t) * (n > 0 ? n : 1));
  if (n > 0) MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w, n);
  else w[0] = 0;
  return w;
}

static wchar_t *ps_wide_slice(const uint8_t *p, int64_t len) {
  char *s = ps_cstr_copy(p, len);
  wchar_t *w = ps_wide(s ? s : "");
  free(s);
  return w;
}

static uint8_t *ps_utf8_bytes(const wchar_t *w) {
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
  if (n <= 1) return ps_buf_empty();
  uint8_t *b = ps_buf_alloc((size_t)(n - 1));
  if (!b) return ps_buf_empty();
  WideCharToMultiByte(CP_UTF8, 0, w, -1, (char *)b, n - 1, NULL, NULL);
  return b;
}

static void ps_tell(const char *json) { mb_post("ps", json, strlen(json), NULL, 0); }

static double ps_ms(void) {
  static LARGE_INTEGER f;
  LARGE_INTEGER t;
  if (!f.QuadPart) QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t);
  return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

#define WM_PS_TAKEN (WM_APP + 42)
#define WM_PS_WINDOWS (WM_APP + 47)
#define PS_FREE_TIMER 7
#define PS_WGC_TIMER 8
#define PS_IDLE_TRIM_TIMER 9
#define PS_TRIM_SOON_TIMER 10
#define PS_WARM_TRIM_TIMER 11
#define IDLE_TRIM_MS 3000
#define WARM_TRIM_MS 30000
static int wgc_off;
static const GUID display_state_guid = {0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};

typedef struct {
  HBITMAP dib;
  void *staging;
  HANDLE shm;
  void *shm_view;
  int uses_warm;
  uint8_t *bits;
  int w, h, pitch;
} Shot;



int ps_wgc_restart(void);
int ps_wgc_borderless_ok(void);
int ps_wgc_dd_ok(void);
int ps_wgc_dd_black(void);
int ps_wgc_dd_cursor_baked(void);
int ps_wgc_last_dd_cursor_baked(void);
int ps_wgc_cursor_in_mon(HMONITOR mon);
int ps_wgc_last_used_dd(void);
int ps_wgc_mon_hdr(HMONITOR mon, float *white);
void *ps_wgc_take_dd(HMONITOR mon, int w, int h, uint8_t **bits, int *pitch);
void *ps_wgc_take_now(HMONITOR mon, int w, int h, uint8_t **bits, int *pitch);
void ps_wgc_release(void *taken);
void ps_wgc_trim(void);
static HMONITOR cap_mon;
static HMONITOR dd_cursor_skip_mon;
static int cap_used_helper;
static int cap_used_warm;
static int warm_fresh;
static double warm_age_s;
static double helper_ms, helper_white;
static int helper_said_half;

static Shot cap;
static volatile LONG cap_busy;
static int cap_ok;
static int cap_x, cap_y, cap_w, cap_h, cap_dpi;
static int cap_wx, cap_wy, cap_ww, cap_wh;
static double cap_t0, cap_ms, cap_key_lag;
static double cap_mon_ms, cap_hdr_ms, cap_dispatch_t, cap_sched_ms, cap_lock_ms, cap_ipc_ms;
static int cap_hdr_mode = -1;
static float cap_hdr_white = 1.0f;
static volatile LONG cap_gen;
static volatile LONG keep_gpu_warm = 1;
static void windows_list_begin(LONG gen);
static void windows_wait_ready(DWORD ms);
static void windows_timing_read(double *out_ms, int *out_ready);
static void windows_note_delivered(LONG gen, double *out_ms, int *out_late);
static void win_worker_shutdown(void);
static int warm_worker_ensure(void);
static void warm_worker_shutdown(void);
void ps_log(const uint8_t *line, int64_t line_len);

static UINT idle_trim_ms(void) {
  static int cached = -1;
  if (cached < 0) {
    const char *e = getenv("PINSHOT_IDLE_TRIM_MS");
    int v = e ? atoi(e) : IDLE_TRIM_MS;
    cached = v >= 100 ? v : IDLE_TRIM_MS;
  }
  return (UINT)cached;
}

static UINT monitor_dpi(HMONITOR mon) {
  UINT dx = 96, dy = 96;
  typedef HRESULT(WINAPI * GetDpiForMonitorFn)(HMONITOR, int, UINT *, UINT *);
  static GetDpiForMonitorFn dpi_of;
  static int tried;
  if (!tried) {
    tried = 1;
    HMODULE sh = LoadLibraryW(L"shcore.dll");
    if (sh) dpi_of = (GetDpiForMonitorFn)GetProcAddress(sh, "GetDpiForMonitor");
  }
  if (dpi_of) dpi_of(mon, 0, &dx, &dy);
  return dx;
}

static void shot_free(Shot *s) {
  if (s->dib) DeleteObject(s->dib);
  if (s->staging) ps_wgc_release(s->staging);
  if (s->shm_view) UnmapViewOfFile(s->shm_view);
  if (s->shm) CloseHandle(s->shm);
  memset(s, 0, sizeof *s);
}

static HWND tray_hwnd;

static uint8_t *ps_raw_bmp(const uint8_t *bits, int32_t w, int32_t hh, int32_t pitch) {
  if (!bits || w <= 0 || hh <= 0) return ps_buf_empty();
  size_t row = (size_t)w * 4;
  if ((size_t)pitch < row) return ps_buf_empty();
  size_t img = row * (size_t)hh;
  uint8_t *b = ps_buf_alloc(54 + img);
  if (!b) return ps_buf_empty();
  ps_bmp_header(b, w, hh);
  if ((size_t)pitch == row) {
    memcpy(b + 54, bits, img);
  } else {
    for (int32_t y = 0; y < hh; y++) memcpy(b + 54 + (size_t)y * row, bits + (size_t)y * (size_t)pitch, row);
  }
  return b;
}


static int monitor_under_pointer(void) {
  static int aware;
  if (!aware) aware = SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) || 1;
  POINT p;
  GetCursorPos(&p);
  HMONITOR mon = MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi = {sizeof mi};
  if (!GetMonitorInfoW(mon, &mi)) return 0;
  int w = mi.rcMonitor.right - mi.rcMonitor.left, h = mi.rcMonitor.bottom - mi.rcMonitor.top;
  if (w <= 0 || h <= 0) return 0;
  cap_x = mi.rcMonitor.left, cap_y = mi.rcMonitor.top, cap_w = w, cap_h = h, cap_dpi = (int)monitor_dpi(mon);
  cap_wx = mi.rcWork.left - cap_x, cap_wy = mi.rcWork.top - cap_y;
  cap_ww = mi.rcWork.right - mi.rcWork.left, cap_wh = mi.rcWork.bottom - mi.rcWork.top;
  cap_mon = mon;
  return 1;
}


static int test_screen_into(uint8_t *bits, int w, int h, int pitch) {
  wchar_t path[MAX_PATH];
  if (!ps_test_run() || !GetEnvironmentVariableW(L"PINSHOT_TEST_SCREEN", path, MAX_PATH)) return 0;
  HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  IWICImagingFactory *f = NULL;
  IWICBitmapDecoder *dec = NULL;
  IWICBitmapFrameDecode *fr = NULL;
  IWICBitmapSource *cv = NULL;
  int ok = 0;
  memset(bits, 0, (size_t)pitch * h);
  if (SUCCEEDED(ps_wic_factory(&f)) &&
      SUCCEEDED(IWICImagingFactory_CreateDecoderFromFilename(f, path, NULL, GENERIC_READ,
                                                             WICDecodeMetadataCacheOnDemand, &dec)) &&
      SUCCEEDED(IWICBitmapDecoder_GetFrame(dec, 0, &fr)) &&
      (cv = ps_wic_convert(f, (IWICBitmapSource *)fr, &GUID_WICPixelFormat32bppBGR)) != NULL) {
    UINT iw = 0, ih = 0;
    IWICBitmapSource_GetSize(cv, &iw, &ih);
    WICRect r = {0, 0, (INT)(iw < (UINT)w ? iw : (UINT)w), (INT)(ih < (UINT)h ? ih : (UINT)h)};
    ok = SUCCEEDED(IWICBitmapSource_CopyPixels(cv, &r, (UINT)pitch, (UINT)pitch * h, bits));
  }
  if (cv) IWICBitmapSource_Release(cv);
  if (fr) IWICBitmapFrameDecode_Release(fr);
  if (dec) IWICBitmapDecoder_Release(dec);
  if (f) IWICImagingFactory_Release(f);
  if (SUCCEEDED(co)) CoUninitialize();
  return ok;
}

static DWORD WINAPI cap_work(void *arg) {
  (void)arg;
  int ok = 0;
  if (cap.dib && test_screen_into(cap.bits, cap_w, cap_h, cap.pitch)) {
    cap_ok = 1;
    cap_ms = ps_ms() - cap_t0;
    InterlockedExchange(&cap_busy, 0);
    if (tray_hwnd) PostMessageW(tray_hwnd, WM_PS_TAKEN, 1, 0);
    return 0;
  }
  HDC screen = GetDC(NULL);
  HDC mem = CreateCompatibleDC(screen);
  if (cap.dib) {
    HGDIOBJ old = SelectObject(mem, cap.dib);
    ok = BitBlt(mem, 0, 0, cap_w, cap_h, screen, cap_x, cap_y, SRCCOPY) != 0;
    SelectObject(mem, old);
    GdiFlush();
  }
  DeleteDC(mem);
  ReleaseDC(NULL, screen);
  cap_ok = ok;
  cap_ms = ps_ms() - cap_t0;
  InterlockedExchange(&cap_busy, 0);
  if (tray_hwnd) PostMessageW(tray_hwnd, WM_PS_TAKEN, (WPARAM)ok, 0);
  return 0;
}

static int gdi_begin(void);

static char cap_helper_fail[48];

typedef struct {
  wchar_t shm_name[80];
  wchar_t ev_name[80];
  HANDLE ev;
  int x, y, w, h;
} WgcHelperArgs;

static DWORD WINAPI wgc_helper_work(void *arg) {
  WgcHelperArgs *a = (WgcHelperArgs *)arg;
  int ok = 0;
  wchar_t exe[MAX_PATH * 2] = {0};
  if (GetModuleFileNameW(NULL, exe, MAX_PATH * 2) > 0) {
    wchar_t cmd[MAX_PATH * 2 + 256];
    _snwprintf(cmd, MAX_PATH * 2 + 255, L"\"%ls\" --wgc-shot %ls %ls %d %d %d %d", exe, a->shm_name, a->ev_name, a->x,
               a->y, a->w, a->h);
    cmd[MAX_PATH * 2 + 255] = 0;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    if (CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
      HANDLE waits[2] = {a->ev, pi.hProcess};
      DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 800);
      WgcShmHeader *hdr = (WgcShmHeader *)cap.shm_view;
      if (hdr && hdr->ok == 1 && hdr->w == a->w && hdr->h == a->h && hdr->pitch >= a->w * 4) {
        cap.bits = (uint8_t *)hdr + sizeof(WgcShmHeader);
        cap.w = hdr->w;
        cap.h = hdr->h;
        cap.pitch = hdr->pitch;
        helper_ms = hdr->take_ms;
        helper_white = hdr->white;
        helper_said_half = hdr->said_half;
        cap_used_helper = 1;
        ok = 1;
      } else if (wr == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 100);
        lstrcpynA(cap_helper_fail, "helper timeout 800ms", sizeof cap_helper_fail);
      } else {
        lstrcpynA(cap_helper_fail, "helper failed", sizeof cap_helper_fail);
      }
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);
    } else {
      lstrcpynA(cap_helper_fail, "helper spawn failed", sizeof cap_helper_fail);
    }
  }
  CloseHandle(a->ev);
  free(a);
  if (!ok) {
    if (cap.shm_view) UnmapViewOfFile(cap.shm_view), cap.shm_view = NULL;
    if (cap.shm) CloseHandle(cap.shm), cap.shm = NULL;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = cap_w;
    bi.bmiHeader.biHeight = -cap_h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;
    cap.dib = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (cap.dib && bits) {
      cap.bits = (uint8_t *)bits;
      cap.w = cap_w, cap.h = cap_h, cap.pitch = cap_w * 4;
      HDC screen = GetDC(NULL);
      HDC mem = CreateCompatibleDC(screen);
      HGDIOBJ old = SelectObject(mem, cap.dib);
      ok = BitBlt(mem, 0, 0, cap_w, cap_h, screen, cap_x, cap_y, SRCCOPY) != 0;
      SelectObject(mem, old);
      GdiFlush();
      DeleteDC(mem);
      ReleaseDC(NULL, screen);
    }
  }
  cap_ok = ok;
  cap_ms = ps_ms() - cap_t0;
  InterlockedExchange(&cap_busy, 0);
  if (tray_hwnd) PostMessageW(tray_hwnd, WM_PS_TAKEN, (WPARAM)ok, 0);
  return 0;
}

static int wgc_helper_begin(void) {
  static volatile LONG seq;
  LONG id = InterlockedIncrement(&seq);
  WgcHelperArgs *a = (WgcHelperArgs *)calloc(1, sizeof *a);
  if (!a) return 0;
  DWORD pid = GetCurrentProcessId();
  _snwprintf(a->shm_name, 79, L"Local\\PinShot.Shot.%lu.%ld", pid, id);
  _snwprintf(a->ev_name, 79, L"Local\\PinShot.Shot.%lu.%ld.ev", pid, id);
  a->x = cap_x, a->y = cap_y, a->w = cap_w, a->h = cap_h;
  size_t total = sizeof(WgcShmHeader) + (size_t)cap_w * (size_t)cap_h * 4;
  cap.shm = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, (DWORD)(total >> 32), (DWORD)total, a->shm_name);
  if (!cap.shm) {
    free(a);
    return 0;
  }
  cap.shm_view = MapViewOfFile(cap.shm, FILE_MAP_ALL_ACCESS, 0, 0, total);
  if (!cap.shm_view) {
    CloseHandle(cap.shm);
    cap.shm = NULL;
    free(a);
    return 0;
  }
  memset(cap.shm_view, 0, sizeof(WgcShmHeader));
  a->ev = CreateEventW(NULL, TRUE, FALSE, a->ev_name);
  if (!a->ev) {
    UnmapViewOfFile(cap.shm_view);
    CloseHandle(cap.shm);
    cap.shm_view = NULL;
    cap.shm = NULL;
    free(a);
    return 0;
  }
  InterlockedExchange(&cap_busy, 1);
  HANDLE t = CreateThread(NULL, 0, wgc_helper_work, a, 0, NULL);
  if (!t) {
    InterlockedExchange(&cap_busy, 0);
    CloseHandle(a->ev);
    UnmapViewOfFile(cap.shm_view);
    CloseHandle(cap.shm);
    cap.shm_view = NULL;
    cap.shm = NULL;
    free(a);
    return 0;
  }
  CloseHandle(t);
  return 1;
}

typedef struct {
  HANDLE shm, req, rsp, stop, proc;
  void *view;
  size_t buf_cap;
  int init_x, init_y, init_w, init_h;
} WarmHelper;

static WarmHelper warm;
static CRITICAL_SECTION warm_lock;
static INIT_ONCE warm_lock_once = INIT_ONCE_STATIC_INIT;
static volatile LONG warm_seq;
static volatile LONG warm_recycle_pending;
static volatile LONG warm_bg_busy;
static volatile LONG capture_open;

static BOOL CALLBACK warm_lock_init_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
  (void)once;
  (void)param;
  (void)ctx;
  InitializeCriticalSection(&warm_lock);
  return TRUE;
}

static void warm_lock_enter(void) {
  InitOnceExecuteOnce(&warm_lock_once, warm_lock_init_cb, NULL, NULL);
  EnterCriticalSection(&warm_lock);
}

static void warm_lock_leave(void) { LeaveCriticalSection(&warm_lock); }

static int warm_alive_locked(void) {
  return warm.proc && warm.view && warm.req && warm.rsp && warm.stop && WaitForSingleObject(warm.proc, 0) == WAIT_TIMEOUT;
}

static int warm_alive(void) {
  warm_lock_enter();
  int ok = warm_alive_locked();
  warm_lock_leave();
  return ok;
}

static void cap_drop(void) {
  warm_lock_enter();
  shot_free(&cap);
  warm_lock_leave();
}

static void warm_stop_locked(void) {
  if (warm.stop) SetEvent(warm.stop);
  if (warm.proc) {
    if (WaitForSingleObject(warm.proc, 250) == WAIT_TIMEOUT) {
      TerminateProcess(warm.proc, 1);
      WaitForSingleObject(warm.proc, 100);
    }
    CloseHandle(warm.proc);
    warm.proc = NULL;
  }
  if (warm.view) {
    // A zero-copy capture borrows this mapping until cap_drop, even after the helper exits.
    if (cap.uses_warm && !cap.shm_view) cap.shm_view = warm.view;
    else UnmapViewOfFile(warm.view);
    warm.view = NULL;
  }
  if (warm.shm) CloseHandle(warm.shm), warm.shm = NULL;
  if (warm.req) CloseHandle(warm.req), warm.req = NULL;
  if (warm.rsp) CloseHandle(warm.rsp), warm.rsp = NULL;
  if (warm.stop) CloseHandle(warm.stop), warm.stop = NULL;
  warm.buf_cap = 0;
  warm.init_x = warm.init_y = warm.init_w = warm.init_h = 0;
}

static void warm_helper_stop(void) {
  InterlockedExchange(&warm_recycle_pending, 0);
  warm_lock_enter();
  warm_stop_locked();
  warm_lock_leave();
}

typedef struct {
  int has_hdr;
  int hx, hy, hw, hh;
  size_t max_bytes;
} HdrScan;

static BOOL CALLBACK hdr_scan_cb(HMONITOR mon, HDC dc, LPRECT r, LPARAM lp) {
  (void)dc;
  HdrScan *s = (HdrScan *)lp;
  int w = r->right - r->left, h = r->bottom - r->top;
  if (w > 0 && h > 0) {
    size_t b = (size_t)w * (size_t)h * 4;
    if (b > s->max_bytes) s->max_bytes = b;
    float white = 1.0f;
    if (ps_wgc_mon_hdr(mon, &white) > 0 && !s->has_hdr) {
      s->has_hdr = 1;
      s->hx = r->left, s->hy = r->top, s->hw = w, s->hh = h;
    }
  }
  return TRUE;
}

static int warm_ensure_locked(size_t need_bytes, int ix, int iy, int iw, int ih) {
  if (warm_alive_locked() && warm.buf_cap >= need_bytes) return 1;
  warm_stop_locked();
  if (need_bytes == 0) return 0;
  HdrScan scan = {0, 0, 0, 0, 0, 0};
  EnumDisplayMonitors(NULL, NULL, hdr_scan_cb, (LPARAM)&scan);
  size_t cap_bytes = scan.max_bytes > need_bytes ? scan.max_bytes : need_bytes;
  DWORD pid = GetCurrentProcessId();
  LONG seq = InterlockedIncrement(&warm_seq);
  wchar_t shm_n[64], req_n[64], rsp_n[64], stop_n[64];
  _snwprintf(shm_n, 63, L"Local\\PinShot.WarmShm.%lu.%ld", pid, seq);
  _snwprintf(req_n, 63, L"Local\\PinShot.WarmReq.%lu.%ld", pid, seq);
  _snwprintf(rsp_n, 63, L"Local\\PinShot.WarmRsp.%lu.%ld", pid, seq);
  _snwprintf(stop_n, 63, L"Local\\PinShot.WarmStop.%lu.%ld", pid, seq);
  shm_n[63] = req_n[63] = rsp_n[63] = stop_n[63] = 0;
  size_t total = sizeof(WgcWarmHeader) + cap_bytes;
  warm.shm = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, (DWORD)(total >> 32), (DWORD)total, shm_n);
  if (warm.shm) warm.view = MapViewOfFile(warm.shm, FILE_MAP_ALL_ACCESS, 0, 0, total);
  warm.req = CreateEventW(NULL, FALSE, FALSE, req_n);
  warm.rsp = CreateEventW(NULL, FALSE, FALSE, rsp_n);
  warm.stop = CreateEventW(NULL, TRUE, FALSE, stop_n);
  wchar_t exe[MAX_PATH * 2];
  if (!warm.view || !warm.req || !warm.rsp || !warm.stop || GetModuleFileNameW(NULL, exe, MAX_PATH * 2) == 0) {
    warm_stop_locked();
    return 0;
  }
  memset(warm.view, 0, sizeof(WgcWarmHeader));
  wchar_t cmd[MAX_PATH * 2 + 320];
  _snwprintf(cmd, MAX_PATH * 2 + 319, L"\"%ls\" --wgc-warm %ls %ls %ls %ls %lu %llu %d %d %d %d", exe, shm_n, req_n,
             rsp_n, stop_n, (unsigned long)pid, (unsigned long long)cap_bytes, ix, iy, iw, ih);
  cmd[MAX_PATH * 2 + 319] = 0;
  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof si);
  memset(&pi, 0, sizeof pi);
  si.cb = sizeof si;
  if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
    warm_stop_locked();
    return 0;
  }
  CloseHandle(pi.hThread);
  warm.proc = pi.hProcess;
  warm.buf_cap = cap_bytes;
  warm.init_x = ix, warm.init_y = iy, warm.init_w = iw, warm.init_h = ih;
  return 1;
}

static void warm_prewarm_if_hdr(void) {
  if (wgc_off || !keep_gpu_warm || !ps_wgc_borderless_ok()) return;
  HdrScan scan = {0, 0, 0, 0, 0, 0};
  EnumDisplayMonitors(NULL, NULL, hdr_scan_cb, (LPARAM)&scan);
  if (!scan.has_hdr || scan.max_bytes == 0) return;
  warm_lock_enter();
  int ok = warm_ensure_locked(scan.max_bytes, scan.hx, scan.hy, scan.hw, scan.hh);
  warm_lock_leave();
  if (ok) warm_worker_ensure();
}

static DWORD WINAPI warm_maint_work(void *arg) {
  int do_recycle = (int)(INT_PTR)arg;
  warm_lock_enter();
  if (!InterlockedCompareExchange(&capture_open, 0, 0) && !InterlockedCompareExchange(&cap_busy, 0, 0) &&
      !cap.uses_warm && warm_alive_locked()) {
    if (do_recycle) {
      int ix = warm.init_x, iy = warm.init_y, iw = warm.init_w, ih = warm.init_h;
      size_t cap_bytes = warm.buf_cap;
      warm_stop_locked();
      if (InterlockedCompareExchange(&keep_gpu_warm, 0, 0) && !wgc_off && ps_wgc_borderless_ok() && cap_bytes > 0) {
        warm_ensure_locked(cap_bytes, ix, iy, iw, ih);
      }
    } else {
      WgcWarmHeader *hdr = (WgcWarmHeader *)warm.view;
      hdr->cmd = 2;
      hdr->ok = 0;
      ResetEvent(warm.rsp);
      SetEvent(warm.req);
      HANDLE waits[2] = {warm.rsp, warm.proc};
      DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 500);
      if (wr != WAIT_OBJECT_0 || !hdr->ok) warm_stop_locked();
    }
  }
  warm_lock_leave();
  InterlockedExchange(&warm_bg_busy, 0);
  return 0;
}

static void warm_maint_async(int do_recycle) {
  if (InterlockedCompareExchange(&warm_bg_busy, 1, 0) != 0) return;
  HANDLE t = CreateThread(NULL, 0, warm_maint_work, (void *)(INT_PTR)do_recycle, 0, NULL);
  if (t) CloseHandle(t);
  else InterlockedExchange(&warm_bg_busy, 0);
}

static HANDLE warm_worker_thread, warm_worker_go, warm_worker_stop;

static void wgc_warm_run(void) {
  double t_enter = ps_ms();
  cap_sched_ms = t_enter - cap_dispatch_t;
  int ok = 0;
  size_t need = (cap_w > 0 && cap_h > 0) ? (size_t)cap_w * (size_t)cap_h * 4 : 0;
  warm_lock_enter();
  cap_lock_ms = ps_ms() - t_enter;
  if (need > 0 && warm_ensure_locked(need, cap_x, cap_y, cap_w, cap_h)) {
    WgcWarmHeader *hdr = (WgcWarmHeader *)warm.view;
    hdr->cmd = 1;
    hdr->ok = 0;
    hdr->x = cap_x;
    hdr->y = cap_y;
    hdr->w = cap_w;
    hdr->h = cap_h;
    hdr->hdr_mode = cap_hdr_mode;
    hdr->hdr_white = cap_hdr_white;
    ResetEvent(warm.rsp);
    double t_ipc0 = ps_ms();
    SetEvent(warm.req);
    HANDLE waits[2] = {warm.rsp, warm.proc};
    DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 1500);
    cap_ipc_ms = ps_ms() - t_ipc0;
    if (wr == WAIT_OBJECT_0 && hdr->ok == 1 && hdr->pitch >= cap_w * 4) {
      cap.bits = (uint8_t *)hdr + sizeof(WgcWarmHeader);
      cap.uses_warm = 1;
      cap.w = cap_w;
      cap.h = cap_h;
      cap.pitch = hdr->pitch;
      helper_ms = hdr->take_ms;
      helper_white = hdr->white;
      helper_said_half = hdr->said_half;
      warm_fresh = hdr->fresh;
      warm_age_s = hdr->age_s;
      cap_used_warm = 1;
      if (hdr->need_recycle) InterlockedExchange(&warm_recycle_pending, 1);
      ok = 1;
    } else {
      warm_stop_locked();
      lstrcpynA(cap_helper_fail, wr == WAIT_TIMEOUT ? "warm timeout" : "warm failed", sizeof cap_helper_fail);
    }
  } else {
    lstrcpynA(cap_helper_fail, "warm spawn failed", sizeof cap_helper_fail);
  }
  warm_lock_leave();
  if (!ok) {
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = cap_w;
    bi.bmiHeader.biHeight = -cap_h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;
    cap.dib = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (cap.dib && bits) {
      cap.bits = (uint8_t *)bits;
      cap.w = cap_w, cap.h = cap_h, cap.pitch = cap_w * 4;
      HDC screen = GetDC(NULL);
      HDC mem = CreateCompatibleDC(screen);
      HGDIOBJ old = SelectObject(mem, cap.dib);
      ok = BitBlt(mem, 0, 0, cap_w, cap_h, screen, cap_x, cap_y, SRCCOPY) != 0;
      SelectObject(mem, old);
      GdiFlush();
      DeleteDC(mem);
      ReleaseDC(NULL, screen);
    }
  }
  cap_ok = ok;
  cap_ms = ps_ms() - cap_t0;
  InterlockedExchange(&cap_busy, 0);
  if (tray_hwnd) PostMessageW(tray_hwnd, WM_PS_TAKEN, (WPARAM)ok, 0);
}

static DWORD WINAPI warm_worker_proc(void *arg) {
  (void)arg;
  HANDLE waits[2] = {warm_worker_stop, warm_worker_go};
  for (;;) {
    DWORD r = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (r != WAIT_OBJECT_0 + 1) break;
    wgc_warm_run();
  }
  return 0;
}

static int warm_worker_ensure(void) {
  if (warm_worker_thread && WaitForSingleObject(warm_worker_thread, 0) == WAIT_TIMEOUT) return 1;
  warm_worker_shutdown();
  warm_worker_go = CreateEventW(NULL, FALSE, FALSE, NULL);
  warm_worker_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!warm_worker_go || !warm_worker_stop) {
    warm_worker_shutdown();
    return 0;
  }
  warm_worker_thread = CreateThread(NULL, 64 * 1024, warm_worker_proc, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
  if (!warm_worker_thread) {
    warm_worker_shutdown();
    return 0;
  }
  return 1;
}

static void warm_worker_shutdown(void) {
  if (warm_worker_stop) SetEvent(warm_worker_stop);
  int exited = 1;
  if (warm_worker_thread) {
    exited = WaitForSingleObject(warm_worker_thread, 500) == WAIT_OBJECT_0;
    CloseHandle(warm_worker_thread);
    warm_worker_thread = NULL;
  }
  if (exited) {
    if (warm_worker_go) CloseHandle(warm_worker_go), warm_worker_go = NULL;
    if (warm_worker_stop) CloseHandle(warm_worker_stop), warm_worker_stop = NULL;
  }
}

static int wgc_warm_begin(void) {
  if (!warm_worker_ensure()) return 0;
  InterlockedExchange(&cap_busy, 1);
  cap_dispatch_t = ps_ms();
  SetEvent(warm_worker_go);
  return 1;
}

static int cap_begin_pixels(void) {
  cap_ok = 0;
  cap_used_helper = 0;
  cap_used_warm = 0;
  warm_fresh = 0;
  warm_age_s = 0.0;
  cap_helper_fail[0] = 0;
  int test_screen = ps_test_run() && getenv("PINSHOT_TEST_SCREEN");
  if (!wgc_off && !test_screen && tray_hwnd) {
    float hdr_white = 1.0f;
    double t_hdr0 = ps_ms();
    int is_hdr = ps_wgc_mon_hdr(cap_mon, &hdr_white);
    cap_hdr_ms = ps_ms() - t_hdr0;
    cap_hdr_mode = is_hdr;
    cap_hdr_white = hdr_white;
    if (is_hdr && ps_wgc_borderless_ok()) {
      if (keep_gpu_warm && (warm_alive() || dd_cursor_skip_mon == cap_mon)) {
        if (wgc_warm_begin()) return 1;
      }
      if (!keep_gpu_warm && dd_cursor_skip_mon == cap_mon && ps_wgc_cursor_in_mon(cap_mon)) {
        if (wgc_helper_begin()) return 1;
      }
    }
    if (ps_wgc_dd_ok()) {
      uint8_t *bits = NULL;
      int pitch = 0;
      void *t = ps_wgc_take_dd(cap_mon, cap_w, cap_h, &bits, &pitch);
      if (t) {
        cap.staging = t;
        cap.bits = bits;
        cap.w = cap_w, cap.h = cap_h, cap.pitch = pitch;
        cap_ok = 1;
        cap_ms = ps_ms() - cap_t0;
        PostMessageW(tray_hwnd, WM_PS_TAKEN, 1, 0);
        return 1;
      }
      if (ps_wgc_last_dd_cursor_baked()) {
        if (!is_hdr) return gdi_begin();
        dd_cursor_skip_mon = cap_mon;
        if (keep_gpu_warm && ps_wgc_borderless_ok() && wgc_warm_begin()) return 1;
      }
      if (ps_wgc_borderless_ok()) {
        if (!keep_gpu_warm && !is_hdr) return gdi_begin();
        if (keep_gpu_warm && is_hdr && wgc_warm_begin()) return 1;
        if (wgc_helper_begin()) return 1;
      }
      return gdi_begin();
    }
    if (ps_wgc_borderless_ok()) {
      if (keep_gpu_warm && is_hdr && wgc_warm_begin()) return 1;
      if (!keep_gpu_warm) {
        if (!is_hdr) return gdi_begin();
        if (wgc_helper_begin()) return 1;
      }
    }
    uint8_t *bits = NULL;
    int pitch = 0;
    void *t = ps_wgc_take_now(cap_mon, cap_w, cap_h, &bits, &pitch);
    if (t) {
      cap.staging = t;
      cap.bits = bits;
      cap.w = cap_w, cap.h = cap_h, cap.pitch = pitch;
      cap_ok = 1;
      cap_ms = ps_ms() - cap_t0;
      PostMessageW(tray_hwnd, WM_PS_TAKEN, 1, 0);
      return 1;
    }
  }
  return gdi_begin();
}

static int cap_begin(void) {
  if (cap_busy) return 0;
  cap_t0 = ps_ms();
  if (!monitor_under_pointer()) return 0;
  cap_drop();
  cap_mon_ms = ps_ms() - cap_t0;
  cap_hdr_ms = 0.0;
  cap_sched_ms = 0.0;
  cap_lock_ms = 0.0;
  cap_ipc_ms = 0.0;
  cap_hdr_mode = -1;
  cap_hdr_white = 1.0f;
  int started = cap_begin_pixels();
  if (started) windows_list_begin(InterlockedIncrement(&cap_gen));
  return started;
}

static int gdi_begin(void) {
  BITMAPINFO bi;
  memset(&bi, 0, sizeof bi);
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = cap_w;
  bi.bmiHeader.biHeight = -cap_h;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void *bits = NULL;
  cap.dib = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
  if (!cap.dib || !bits) {
    cap_drop();
    return 0;
  }
  cap.bits = (uint8_t *)bits;
  cap.w = cap_w, cap.h = cap_h, cap.pitch = cap_w * 4;
  InterlockedExchange(&cap_busy, 1);
  HANDLE t = CreateThread(NULL, 0, cap_work, NULL, 0, NULL);
  if (!t) {
    InterlockedExchange(&cap_busy, 0);
    cap_drop();
    return 0;
  }
  CloseHandle(t);
  return 1;
}

static void tray_window_made(void);

int32_t ps_capture_now(void) {
  tray_window_made();
  if (!cap_begin()) return 0;
  MSG m;
  while (cap_busy) {
    if (PeekMessageW(&m, tray_hwnd, 0, 0, PM_REMOVE)) {
      if (m.message != WM_PS_TAKEN) DispatchMessageW(&m);
    } else {
      MsgWaitForMultipleObjects(0, NULL, FALSE, 1, QS_ALLINPUT);
    }
  }
  while (PeekMessageW(&m, tray_hwnd, WM_PS_TAKEN, WM_PS_TAKEN, PM_REMOVE)) {
  }
  windows_wait_ready(500);
  return cap_ok;
}

static int log_phases_always(void) {
  static int cached = -1;
  if (cached < 0) {
    const char *e = getenv("PINSHOT_LOG_PHASES");
    cached = (e && *e && strcmp(e, "0") != 0) ? 1 : 0;
  }
  return cached;
}

void ps_wgc_timing(double *out);
void ps_wgc_state(char *out, int n);
uint8_t *ps_capture_info(void) {
  if (!cap.bits || cap_busy) return ps_buf_empty();
  char s[448], lag[48] = {0}, blk[64] = {0}, phases[160] = {0};
  if (cap_key_lag >= 10.0) snprintf(lag, sizeof lag, "; key lag %.0f ms", cap_key_lag);
  if (!ps_wgc_last_used_dd()) {
    int bk = 0;
    if (ps_wgc_dd_black() > 0) bk += snprintf(blk + bk, sizeof blk - bk, "; dxgi black %d", ps_wgc_dd_black());
    if (ps_wgc_dd_cursor_baked() > 0 && bk < (int)sizeof blk)
      snprintf(blk + bk, sizeof blk - bk, "; dxgi cursor %d", ps_wgc_dd_cursor_baked());
  }
  double t[5] = {0, 0, 0, 0, 0};
  if (!cap_used_warm && !cap_used_helper && cap.staging) ps_wgc_timing(t);
  double inner_ms = (cap_used_warm || cap_used_helper) ? helper_ms : (cap.staging ? t[0] : 0.0);
  int slow = (cap_used_warm || cap_used_helper || cap.staging) ? (cap_ms - inner_ms >= 30.0) : (cap_ms >= 100.0);
  if (slow || log_phases_always()) {
    double wms = 0.0;
    int wrdy = 0;
    windows_timing_read(&wms, &wrdy);
    char ws[24];
    if (wrdy) snprintf(ws, sizeof ws, "%.1f", wms);
    else lstrcpynA(ws, "pending", sizeof ws);
    snprintf(phases, sizeof phases, "; phases mon %.1f hdr %.1f sched %.1f lock %.1f ipc %.1f win %s", cap_mon_ms,
             cap_hdr_ms, cap_sched_ms, cap_lock_ms, cap_ipc_ms, ws);
  }
  if (cap_used_warm) {
    snprintf(s, sizeof s, "%d,%d,%d,%d,%d,%.2f,wgc warm %.1f; hdr white %.2f%s; frame %.1f s old%s%s%s%s", cap_x, cap_y,
             cap_w, cap_h, cap_dpi, cap_ms, helper_ms, helper_white, helper_said_half > 0 ? " (copied first)" : "",
             warm_age_s, warm_fresh > 0 ? " (session made again)" : "", blk, lag, phases);
  } else if (cap_used_helper) {
    snprintf(s, sizeof s, "%d,%d,%d,%d,%d,%.2f,wgc helper %.1f; hdr white %.2f%s%s%s%s", cap_x, cap_y, cap_w, cap_h, cap_dpi,
             cap_ms, helper_ms, helper_white, helper_said_half > 0 ? " (copied first)" : "", blk, lag, phases);
  } else if (cap.staging) {
    snprintf(s, sizeof s, "%d,%d,%d,%d,%d,%.2f,%s copy %.1f; hdr white %.2f%s; frame %.1f s old%s%s%s%s", cap_x, cap_y, cap_w,
             cap_h, cap_dpi, cap_ms, ps_wgc_last_used_dd() ? "dxgi" : "wgc", t[0], t[1],
             t[2] > 0 ? " (copied first)" : "", t[3], t[4] > 0 ? " (session made again)" : "", blk, lag, phases);
  } else {
    char st[128];
    ps_wgc_state(st, sizeof st);
    snprintf(s, sizeof s, "%d,%d,%d,%d,%d,%.2f,gdi (%s%s%s%s%s)", cap_x, cap_y, cap_w, cap_h, cap_dpi, cap_ms,
             cap_helper_fail[0] ? cap_helper_fail : "", cap_helper_fail[0] ? "; " : "", st, lag, phases);
  }
  return ps_text(s);
}

uint8_t *ps_capture_take(void) {
  if (!cap.bits || cap_busy || !cap_ok) return ps_buf_empty();
  return ps_raw_bmp(cap.bits, cap.w, cap.h, cap.pitch);
}

int32_t ps_capture_bmp_len(void) {
  if (!cap.bits || cap_busy || !cap_ok || !cap.uses_warm) return 0;
  if (cap.w <= 0 || cap.h <= 0 || cap.pitch != cap.w * 4) return 0;
  size_t total = 54u + (size_t)cap.w * (size_t)cap.h * 4u;
  if (total > 0x7FFFFFFFu) return 0;
  return (int32_t)total;
}

const void *ps_capture_bmp_ptr(void) {
  if (ps_capture_bmp_len() <= 0) return NULL;
  uint8_t *dst = cap.bits - 54;
  ps_bmp_header(dst, cap.w, cap.h);
  return dst;
}

uint8_t *ps_capture_crop_rgba(int32_t x, int32_t y, int32_t w, int32_t h) {
  if (!cap.bits || cap_busy || !cap_ok || cap.w <= 0 || cap.h <= 0 || x < 0 || y < 0 || w <= 0 || h <= 0)
    return ps_buf_empty();
  if (x > cap.w - w || y > cap.h - h)
    return ps_buf_empty();
  size_t n = (size_t)w * (size_t)h * 4;
  if (n > 0x7FFFFFFFu)
    return ps_buf_empty();
  uint8_t *out = ps_buf_alloc(n);
  if (!out) return ps_buf_empty();
  for (int32_t row = 0; row < h; row++) {
    const uint8_t *s = cap.bits + (size_t)(y + row) * (size_t)cap.pitch + (size_t)x * 4;
    uint8_t *d = out + (size_t)row * (size_t)w * 4;
    for (int32_t col = 0; col < w; col++, s += 4, d += 4) {
      d[0] = s[2];
      d[1] = s[1];
      d[2] = s[0];
      d[3] = 255;
    }
  }
  return out;
}

void ps_capture_release(void) {
  if (cap_busy || (!cap.dib && !cap.staging && !cap.shm && !cap.uses_warm)) return;
  cap_drop();
  if (InterlockedExchange(&warm_recycle_pending, 0) && !capture_open && !cap_busy) {
    warm_maint_async(1);
  }
  if (tray_hwnd) {
    SetTimer(tray_hwnd, PS_FREE_TIMER, 1500, NULL);
    if (keep_gpu_warm && warm_alive()) SetTimer(tray_hwnd, PS_WARM_TRIM_TIMER, WARM_TRIM_MS, NULL);
  }
}

int32_t ps_pixel(int32_t x, int32_t y) {
  if (!cap.bits || cap_busy || x < 0 || y < 0 || x >= cap.w || y >= cap.h) return -1;
  const uint8_t *p = cap.bits + (size_t)y * cap.pitch + (size_t)x * 4;
  return (p[2] << 16) | (p[1] << 8) | p[0];
}

int32_t ps_mean(int32_t x, int32_t y, int32_t cell) {
  if (!cap.bits || cap_busy) return 0x808080;
  int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
  int x1 = x + cell > cap.w ? cap.w : x + cell, y1 = y + cell > cap.h ? cap.h : y + cell;
  if (x1 <= x0 || y1 <= y0) return 0x808080;
  int step = cell >= 24 ? 4 : (cell >= 8 ? 2 : 1);
  unsigned r = 0, g = 0, b = 0, n = 0;
  for (int yy = y0; yy < y1; yy += step) {
    const uint8_t *p = cap.bits + (size_t)yy * cap.pitch + (size_t)x0 * 4;
    for (int xx = x0; xx < x1; xx += step, p += 4 * step) {
      b += p[0];
      g += p[1];
      r += p[2];
      n++;
    }
  }
  unsigned qr = r / n / 4 * 4 + 2, qg = g / n / 4 * 4 + 2, qb = b / n / 4 * 4 + 2;
  return (int32_t)((qr << 16) | (qg << 8) | qb);
}

typedef struct {
  char *out;
  size_t len, cap;
  int depth;
  HWND *hwnds;
  size_t n, hwnds_cap;
  RECT parent;
  int x, y, w, h;
  HWND overlay;
} WinList;

typedef struct {
  LONG gen;
  int x, y, w, h;
  HWND overlay;
  double t0;
} WinReq;

static CRITICAL_SECTION win_lock;
static INIT_ONCE win_lock_once = INIT_ONCE_STATIC_INIT;
static HANDLE win_worker_thread, win_worker_go, win_worker_stop, win_done_ev;
static WinReq win_req;
static LONG win_ready_gen;
static double win_last_ms;
static int win_read_pending;
static int win_x, win_y;
static char *win_list;
static size_t win_list_len;
static HWND *win_hwnds;
static size_t win_hwnds_n;

static BOOL CALLBACK win_lock_init_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
  (void)once;
  (void)param;
  (void)ctx;
  InitializeCriticalSection(&win_lock);
  return TRUE;
}

static void win_lock_enter(void) {
  InitOnceExecuteOnce(&win_lock_once, win_lock_init_cb, NULL, NULL);
  EnterCriticalSection(&win_lock);
}

static void win_lock_leave(void) { LeaveCriticalSection(&win_lock); }

static void list_put(WinList *l, RECT r, HWND h) {
  if (l->n + 1 > l->hwnds_cap) {
    l->hwnds_cap = (l->n + 1) * 2;
    l->hwnds = (HWND *)realloc(l->hwnds, l->hwnds_cap * sizeof(HWND));
  }
  l->hwnds[l->n++] = h;
  char s[200], cls[96] = {0};
  GetClassNameA(h, cls, sizeof cls);
  int n = snprintf(s, sizeof s, "%ld,%ld,%ld,%ld;%s\n", r.left - l->x, r.top - l->y, r.right - r.left, r.bottom - r.top, cls);
  if (l->len + n + 1 > l->cap) {
    l->cap = (l->len + n + 1) * 2;
    l->out = (char *)realloc(l->out, l->cap);
  }
  memcpy(l->out + l->len, s, (size_t)n);
  l->len += (size_t)n;
}

static int rect_on_monitor(const WinList *l, RECT r) {
  RECT m = {l->x, l->y, l->x + l->w, l->y + l->h}, i;
  return IntersectRect(&i, &r, &m) && (i.right - i.left) >= 8 && (i.bottom - i.top) >= 8;
}

static void inset_dwm_border(HWND h, RECT *r) {
  if (IsZoomed(h)) return;
  BOOL ncr = FALSE;
  if (FAILED(DwmGetWindowAttribute(h, DWMWA_NCRENDERING_ENABLED, &ncr, sizeof ncr)) || !ncr) return;
  UINT thk = 0;
  if (FAILED(DwmGetWindowAttribute(h, 37 /* DWMWA_VISIBLE_FRAME_BORDER_THICKNESS */, &thk, sizeof thk)) || thk == 0 || thk > 16) return;
  RECT cr;
  if (!GetClientRect(h, &cr)) return;
  POINT p0 = {0, 0}, p1 = {cr.right, cr.bottom};
  if (!ClientToScreen(h, &p0) || !ClientToScreen(h, &p1)) return;
  LONG b = (LONG)thk;
  // Borderless windows also report non-zero border thickness; require left/right/bottom client inset
  // (top may be 0 on custom-titlebar apps where DWM still paints its translucent border over top rows).
  if (p0.x - r->left < b || r->right - p1.x < b || r->bottom - p1.y < b) return;
  if ((r->right - r->left) <= 2 * b || (r->bottom - r->top) <= 2 * b) return;
  r->left += b;
  r->top += b;
  r->right -= b;
  r->bottom -= b;
}

static BOOL CALLBACK child_found(HWND h, LPARAM lp) {
  WinList *l = (WinList *)lp;
  if (!IsWindowVisible(h)) return TRUE;
  RECT r;
  if (!GetWindowRect(h, &r)) return TRUE;
  if (!IntersectRect(&r, &r, &l->parent)) return TRUE;
  if ((r.right - r.left) < 40 || (r.bottom - r.top) < 24 || !rect_on_monitor(l, r)) return TRUE;
  list_put(l, r, h);
  return TRUE;
}

static HWND own_window(int wid);

static BOOL CALLBACK window_found(HWND h, LPARAM lp) {
  WinList *l = (WinList *)lp;
  if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
  DWORD pid = 0;
  GetWindowThreadProcessId(h, &pid);
  int is_self = pid == GetCurrentProcessId();
  int is_pin = is_self && GetPropW(h, L"PinShot.Pin") != NULL;
  LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
  if (is_self && !is_pin &&
      (h == l->overlay || GetPropW(h, L"PinShot.Own") != NULL || (ex & WS_EX_TOOLWINDOW) != 0)) {
    return TRUE;
  }
  BOOL cloaked = FALSE;
  DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
  if (cloaked) return TRUE;
  if ((ex & WS_EX_TRANSPARENT) && (ex & WS_EX_LAYERED)) return TRUE;
  if (ex & WS_EX_LAYERED) {
    BYTE alpha = 255;
    DWORD flags = 0;
    if (GetLayeredWindowAttributes(h, NULL, &alpha, &flags) && (flags & LWA_ALPHA) && alpha == 0) return TRUE;
  }
  RECT r;
  if (is_pin) {
    if (!GetWindowRect(h, &r)) return TRUE;
  } else if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r))) {
    inset_dwm_border(h, &r);
  } else if (!GetWindowRect(h, &r)) {
    return TRUE;
  }
  if ((r.right - r.left) < 8 || (r.bottom - r.top) < 8 || !rect_on_monitor(l, r)) return TRUE;
  list_put(l, r, h);
  if (!is_pin) {
    l->parent = r;
    EnumChildWindows(h, child_found, lp);
  }
  return TRUE;
}

static DWORD WINAPI win_worker_proc(void *arg) {
  (void)arg;
  HANDLE waits[2] = {win_worker_stop, win_worker_go};
  for (;;) {
    DWORD r = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (r != WAIT_OBJECT_0 + 1) break;
    for (;;) {
      WinReq req;
      win_lock_enter();
      req = win_req;
      int already = (req.gen == 0 || req.gen == win_ready_gen);
      win_lock_leave();
      if (already) break;
      WinList l = {NULL, 0, 0, 0, NULL, 0, 0, {0, 0, 0, 0}, req.x, req.y, req.w, req.h, req.overlay};
      EnumWindows(window_found, (LPARAM)&l);
      double ms = ps_ms() - req.t0;
      int publish = 0, more = 0;
      win_lock_enter();
      if (win_req.gen == req.gen) {
        free(win_list);
        win_list = l.out;
        win_list_len = l.len;
        free(win_hwnds);
        win_hwnds = l.hwnds;
        win_hwnds_n = l.n;
        win_x = req.x;
        win_y = req.y;
        win_ready_gen = req.gen;
        win_last_ms = ms;
        if (win_done_ev) SetEvent(win_done_ev);
        publish = 1;
      } else {
        free(l.out);
        free(l.hwnds);
        more = (win_req.gen != win_ready_gen);
      }
      win_lock_leave();
      if (publish && tray_hwnd) PostMessageW(tray_hwnd, WM_PS_WINDOWS, (WPARAM)req.gen, 0);
      if (!more) break;
      if (WaitForSingleObject(win_worker_stop, 0) == WAIT_OBJECT_0) return 0;
    }
  }
  return 0;
}

static int win_worker_ensure(void) {
  if (win_worker_thread && WaitForSingleObject(win_worker_thread, 0) == WAIT_TIMEOUT) return 1;
  win_worker_shutdown();
  win_worker_go = CreateEventW(NULL, FALSE, FALSE, NULL);
  win_worker_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
  win_done_ev = CreateEventW(NULL, TRUE, TRUE, NULL);
  if (!win_worker_go || !win_worker_stop || !win_done_ev) {
    win_worker_shutdown();
    return 0;
  }
  win_worker_thread = CreateThread(NULL, 64 * 1024, win_worker_proc, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
  if (!win_worker_thread) {
    win_worker_shutdown();
    return 0;
  }
  return 1;
}

static void win_worker_shutdown(void) {
  if (win_worker_stop) SetEvent(win_worker_stop);
  int exited = 1;
  if (win_worker_thread) {
    exited = WaitForSingleObject(win_worker_thread, 250) == WAIT_OBJECT_0;
    CloseHandle(win_worker_thread);
    win_worker_thread = NULL;
  }
  if (exited) {
    if (win_worker_go) CloseHandle(win_worker_go), win_worker_go = NULL;
    if (win_worker_stop) CloseHandle(win_worker_stop), win_worker_stop = NULL;
    if (win_done_ev) CloseHandle(win_done_ev), win_done_ev = NULL;
  }
}

static void windows_list_begin(LONG gen) {
  HWND ov = own_window(0);
  double t0 = ps_ms();
  if (!win_worker_ensure()) {
    WinList l = {NULL, 0, 0, 0, NULL, 0, 0, {0, 0, 0, 0}, cap_x, cap_y, cap_w, cap_h, ov};
    EnumWindows(window_found, (LPARAM)&l);
    win_lock_enter();
    win_req.gen = gen;
    win_req.x = cap_x, win_req.y = cap_y, win_req.w = cap_w, win_req.h = cap_h;
    win_req.overlay = ov;
    win_req.t0 = t0;
    free(win_list);
    win_list = l.out;
    win_list_len = l.len;
    free(win_hwnds);
    win_hwnds = l.hwnds;
    win_hwnds_n = l.n;
    win_x = cap_x;
    win_y = cap_y;
    win_ready_gen = gen;
    win_last_ms = ps_ms() - t0;
    win_read_pending = 0;
    win_lock_leave();
    return;
  }
  win_lock_enter();
  win_req.gen = gen;
  win_req.x = cap_x, win_req.y = cap_y, win_req.w = cap_w, win_req.h = cap_h;
  win_req.overlay = ov;
  win_req.t0 = t0;
  free(win_list);
  win_list = NULL;
  win_list_len = 0;
  free(win_hwnds);
  win_hwnds = NULL;
  win_hwnds_n = 0;
  win_ready_gen = 0;
  win_last_ms = 0.0;
  win_read_pending = 0;
  if (win_done_ev) ResetEvent(win_done_ev);
  win_lock_leave();
  SetEvent(win_worker_go);
}

static void windows_wait_ready(DWORD ms) {
  if (win_done_ev) WaitForSingleObject(win_done_ev, ms);
}

static void windows_timing_read(double *out_ms, int *out_ready) {
  win_lock_enter();
  int ready = (win_req.gen != 0 && win_ready_gen == win_req.gen);
  *out_ready = ready;
  *out_ms = ready ? win_last_ms : (win_req.gen ? ps_ms() - win_req.t0 : 0.0);
  win_lock_leave();
}

static void windows_note_delivered(LONG gen, double *out_ms, int *out_late) {
  win_lock_enter();
  int match = (win_ready_gen == gen && gen != 0);
  *out_ms = match ? win_last_ms : 0.0;
  *out_late = match ? win_read_pending : 0;
  if (match) win_read_pending = 0;
  win_lock_leave();
}

int32_t ps_window_shows(int32_t of, int32_t i, int32_t x, int32_t y) {
  HWND h = NULL, root_want = NULL;
  int ox = 0, oy = 0;
  win_lock_enter();
  if (i >= 0 && (size_t)i < win_hwnds_n && of >= 0 && (size_t)of < win_hwnds_n) {
    h = win_hwnds[i];
    root_want = win_hwnds[of];
    ox = win_x;
    oy = win_y;
  }
  win_lock_leave();
  if (!h || !root_want || !IsWindow(h)) return 0;
  HWND cur = GetAncestor(h, GA_ROOT);
  if (!cur || cur == h || cur != root_want) return 0;
  POINT screen = {x + ox, y + oy};
  for (int depth = 0; depth < 32; depth++) {
    POINT pt = screen;
    ScreenToClient(cur, &pt);
    HWND next = ChildWindowFromPointEx(cur, pt, CWP_SKIPINVISIBLE | CWP_SKIPTRANSPARENT);
    if (!next || next == cur) break;
    cur = next;
    if (cur == h) return 1;
  }
  return cur == h || IsChild(h, cur) ? 1 : 0;
}

uint8_t *ps_windows(void) {
  win_lock_enter();
  if (win_req.gen != 0 && win_ready_gen != win_req.gen) win_read_pending = 1;
  uint8_t *out = ps_bytes(win_list, win_list_len);
  win_lock_leave();
  return out;
}

#define PS_CLASS L"PinShot.Tray"
static const wchar_t *test_id(void) {
  static wchar_t id[32];
  static int done;
  if (!done) {
    done = 1;
    if (!GetEnvironmentVariableW(L"PINSHOT_TEST_ID", id, 32)) id[0] = 0;
  }
  return id;
}
static const wchar_t *ps_class(void) {
  static wchar_t cls[64];
  if (!ps_test_run()) return PS_CLASS;
  if (!cls[0]) _snwprintf(cls, 63, L"PinShot.TestTray%ls", test_id());
  return cls;
}
#define WM_PS_TRAY (WM_APP + 40)
#define WM_PS_AGAIN (WM_APP + 41)
static NOTIFYICONDATAW tray;
static int tray_on;
static int tray_want = 1;
static UINT taskbar_created;
static HANDLE one_run;
static HPOWERNOTIFY power_note;
static int wts_note;

enum { HK_CAPTURE = 1, HK_PIN_CLIP = 2, HK_PINS = 3, HK_RESTORE = 4, HK_TRANSLATE = 5, HK_RECORD = 6, HK_MOST = 7 };
static int hk_on[HK_MOST];

static HICON own_icon(int size) {
  HICON i = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
  return i ? i : LoadIcon(NULL, IDI_APPLICATION);
}

static void tray_put(void) {
  if (ps_test_run()) return;
  if (tray.hIcon) DestroyIcon(tray.hIcon);
  memset(&tray, 0, sizeof tray);
  tray.cbSize = sizeof tray;
  tray.hWnd = tray_hwnd;
  tray.uID = 1;
  tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
  tray.uCallbackMessage = WM_PS_TRAY;
  tray.hIcon = own_icon(GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForWindow(tray_hwnd)));
  lstrcpynW(tray.szTip, L"PinShot", 64);
  if (Shell_NotifyIconW(NIM_ADD, &tray)) {
    tray.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &tray);
    tray_on = 1;
  }
}

static void tray_gone(void) {
  if (tray_hwnd) Shell_NotifyIconW(NIM_DELETE, &tray);
  tray_on = 0;
  if (tray.hIcon) {
    DestroyIcon(tray.hIcon);
    tray.hIcon = NULL;
  }
}

#define MENU_MOST 16
static wchar_t *menu_words[MENU_MOST];
static char menu_keys[MENU_MOST][32];
static int menu_n;

void ps_set_menu(const uint8_t *lines, int64_t lines_len) {
  for (int i = 0; i < menu_n; i++) free(menu_words[i]);
  menu_n = 0;
  int n = (lines && lines_len > 0 && lines_len <= 0x7FFFFFFF) ? (int)lines_len : 0;
  const char *s = (const char *)lines;
  int at = 0;
  while (at < n && menu_n < MENU_MOST) {
    int end = at;
    while (end < n && s[end] != '\n') end++;
    int tab = at;
    while (tab < end && s[tab] != '\t') tab++;
    char key[32] = {0}, words[256] = {0};
    int kl = tab - at < 31 ? tab - at : 31;
    memcpy(key, s + at, (size_t)kl);
    if (tab < end) {
      int wl = end - tab - 1 < 255 ? end - tab - 1 : 255;
      memcpy(words, s + tab + 1, (size_t)wl);
    }
    lstrcpynA(menu_keys[menu_n], key, 32);
    menu_words[menu_n] = ps_wide(words);
    menu_n++;
    at = end + 1;
  }
}

void ps_quit(void);

static void tray_menu(int x, int y) {
  HMENU m = CreatePopupMenu();
  for (int i = 0; i < menu_n; i++) {
    if (!strcmp(menu_keys[i], "-")) AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    else AppendMenuW(m, MF_STRING, (UINT_PTR)(i + 1), menu_words[i]);
  }
  SetForegroundWindow(tray_hwnd);
  int chose = (int)TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, x, y, tray_hwnd, NULL);
  PostMessageW(tray_hwnd, WM_NULL, 0, 0);
  DestroyMenu(m);
  if (chose > 0 && chose <= menu_n) {
    if (!strcmp(menu_keys[chose - 1], "quit")) {
      ps_quit();
      return;
    }
    char json[96];
    snprintf(json, sizeof json, "{\"do\":\"menu\",\"item\":\"%s\"}", menu_keys[chose - 1]);
    ps_tell(json);
  }
}

static char cap_by[16];
static char ask_waiting[16];
#define WM_PS_ASK (WM_APP + 45)
#define WM_PS_MOVE (WM_APP + 46)
static void gpu_trim_now(int force_trim);
#define WM_PS_TRIM (WM_APP + 43)

static void capture_asked(const char *by) {
  if (capture_open == 2) {
    lstrcpynA(ask_waiting, by, sizeof ask_waiting);
    return;
  }
  if (capture_open) return;
  if (tray_hwnd) {
    KillTimer(tray_hwnd, PS_IDLE_TRIM_TIMER);
    KillTimer(tray_hwnd, PS_WARM_TRIM_TIMER);
  }
  if (strcmp(by, "key") != 0) cap_key_lag = 0.0;
  if (!cap_begin()) return;
  lstrcpynA(cap_by, by, sizeof cap_by);
  char json[256];
  snprintf(json, sizeof json,
           "{\"do\":\"prepare\",\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"wx\":%d,\"wy\":%d,\"ww\":%d,\"wh\":%d,\"dpi\":%d,\"t\":%.3f,\"mode\":\"%s\"}",
           cap_x, cap_y, cap_w, cap_h, cap_wx, cap_wy, cap_ww, cap_wh, cap_dpi, cap_t0, by);
  ps_tell(json);
}

void ps_quit(void);

static LRESULT CALLBACK tray_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  if (taskbar_created && msg == taskbar_created) {
    if (tray_want) tray_put();
    return 0;
  }
  switch (msg) {
    case WM_HOTKEY:
      AllowSetForegroundWindow(GetCurrentProcessId());
      if (wp == HK_CAPTURE) {
        cap_key_lag = (double)((DWORD)GetTickCount() - (DWORD)GetMessageTime());
        capture_asked("key");
      }
      else if (wp == HK_PIN_CLIP) ps_tell("{\"do\":\"pin-clipboard\"}");
      else if (wp == HK_PINS) ps_tell("{\"do\":\"pins\"}");
      else if (wp == HK_RESTORE) ps_tell("{\"do\":\"pin-restore\"}");
      else if (wp == HK_TRANSLATE) ps_tell("{\"do\":\"capture-translate\"}");
      else if (wp == HK_RECORD) ps_tell("{\"do\":\"capture-record\"}");
      return 0;
    case WM_PS_AGAIN:
      if (wp == 1) ps_tell("{\"do\":\"menu\",\"item\":\"settings\"}");
      else if (wp == 2) ps_quit();
      else if (wp == 3) ;
      else if (!tray_want) ps_tell("{\"do\":\"menu\",\"item\":\"settings\"}");
      else capture_asked("again");
      return 0;
    case WM_PS_TRIM:
      if (capture_open || cap_busy) return 0;
      gpu_trim_now(0);
      if (keep_gpu_warm) SetTimer(h, PS_IDLE_TRIM_TIMER, idle_trim_ms(), NULL);
      return 0;
    case WM_PS_ASK:
      if (ask_waiting[0] && !capture_open) {
        char by[16];
        lstrcpynA(by, ask_waiting, sizeof by);
        ask_waiting[0] = 0;
        capture_asked(by);
      }
      return 0;
    case WM_DISPLAYCHANGE:
      if (!wgc_off) SetTimer(h, PS_WGC_TIMER, 250, NULL);
      return 0;
    case WM_POWERBROADCAST:
      if (wp == PBT_APMRESUMEAUTOMATIC) {
        SetTimer(h, PS_WGC_TIMER, 1500, NULL);
      } else if (wp == PBT_POWERSETTINGCHANGE && lp &&
                 !memcmp(&((POWERBROADCAST_SETTING *)lp)->PowerSetting, &display_state_guid, sizeof(GUID)) &&
                 ((POWERBROADCAST_SETTING *)lp)->DataLength >= sizeof(DWORD)) {
        DWORD st = *(DWORD *)((POWERBROADCAST_SETTING *)lp)->Data;
        static int display_state_known = 0;
        static DWORD display_state_last = 1;
        // RegisterPowerSettingNotification delivers the current display state immediately on startup;
        // only restart capture sessions on an actual wake back to display-on.
        if (display_state_known && display_state_last != 1 && st == 1) {
          SetTimer(h, PS_WGC_TIMER, 1500, NULL);
        }
        display_state_known = 1;
        display_state_last = st;
      }
      return TRUE;
    case WM_WTSSESSION_CHANGE:
      if (wp == WTS_SESSION_UNLOCK || wp == WTS_CONSOLE_CONNECT || wp == WTS_REMOTE_CONNECT)
        SetTimer(h, PS_WGC_TIMER, 1500, NULL);
      return 0;
    case WM_TIMER:
      if (wp == PS_WGC_TIMER) {
        KillTimer(h, PS_WGC_TIMER);
        dd_cursor_skip_mon = NULL;
        if (!wgc_off) {
          ps_wgc_restart();
          if (!capture_open && !cap_busy) {
            warm_helper_stop();
            warm_prewarm_if_hdr();
          }
        }
      }
      if (wp == PS_TRIM_SOON_TIMER) {
        KillTimer(h, PS_TRIM_SOON_TIMER);
        PostMessageW(h, WM_PS_TRIM, 0, 0);
      }
      if (wp == PS_FREE_TIMER) {
        KillTimer(h, PS_FREE_TIMER);
        if (keep_gpu_warm && !capture_open && !cap_busy) SetTimer(h, PS_IDLE_TRIM_TIMER, idle_trim_ms(), NULL);
      }
      if (wp == PS_IDLE_TRIM_TIMER) {
        KillTimer(h, PS_IDLE_TRIM_TIMER);
        if (!capture_open && !cap_busy) gpu_trim_now(1);
      }
      if (wp == PS_WARM_TRIM_TIMER) {
        KillTimer(h, PS_WARM_TRIM_TIMER);
        if (keep_gpu_warm && !capture_open && !cap_busy && warm_alive()) warm_maint_async(0);
      }
      return 0;
    case WM_PS_TAKEN: {
      char json[128];
      snprintf(json, sizeof json, "{\"do\":\"capture\",\"ok\":%s,\"by\":\"%s\"}", wp ? "true" : "false", cap_by);
      ps_tell(json);
      return 0;
    }
    case WM_PS_WINDOWS: {
      if ((LONG)wp == InterlockedCompareExchange(&cap_gen, 0, 0) && capture_open) {
        double wms = 0.0;
        int late = 0;
        windows_note_delivered((LONG)wp, &wms, &late);
        if (late && wms >= 30.0) {
          char line[64];
          int n = snprintf(line, sizeof line, "windows: ready in %.1f ms", wms);
          if (n > 0) ps_log((const uint8_t *)line, n);
        }
        ps_tell("{\"do\":\"windows\"}");
      }
      return 0;
    }
    case WM_PS_TRAY:
      switch (LOWORD(lp)) {
        case NIN_SELECT:
        case NIN_KEYSELECT: capture_asked("icon"); break;
        case WM_CONTEXTMENU: tray_menu(GET_X_LPARAM(wp), GET_Y_LPARAM(wp)); break;
        case NIN_BALLOONUSERCLICK: ps_tell("{\"do\":\"menu\",\"item\":\"settings\"}"); break;
      }
      return 0;
    case WM_QUERYENDSESSION:
      return TRUE;
    case WM_ENDSESSION:
      if (wp) ps_quit();
      return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

void ps_capture_open(int32_t on) {
  InterlockedExchange(&capture_open, on);
  if (on && tray_hwnd) {
    KillTimer(tray_hwnd, PS_IDLE_TRIM_TIMER);
    KillTimer(tray_hwnd, PS_WARM_TRIM_TIMER);
  }
  if (!on && ask_waiting[0] && tray_hwnd) PostMessageW(tray_hwnd, WM_PS_ASK, 0, 0);
}

static void tray_window_made(void) {
  if (tray_hwnd) return;
  WNDCLASSEXW wc = {sizeof wc};
  wc.lpfnWndProc = tray_proc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = ps_class();
  RegisterClassExW(&wc);
  // (a top-level window never shown, not one of HWND_MESSAGE: Explorer's TaskbarCreated is broadcast to top-level ones)
  tray_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, ps_class(), L"PinShot", WS_POPUP, 0, 0, 0, 0, NULL, NULL, wc.hInstance, NULL);
}

void ps_capture_ask(void) { capture_asked("menu"); }
void ps_capture_mode(int32_t mode) { capture_asked(mode == 1 ? "translate" : "record"); }

void ps_rec_sweep_temp(void);

extern void mb_render_set_atlas_size(int size);
extern void mb_render_set_video_support(int on);

int32_t ps_start(int32_t again) {
  mb_render_set_atlas_size(1024);
  mb_render_set_video_support(0);
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  wchar_t run_name[96];
  _snwprintf(run_name, 95, L"Local\\PinShot.TestRun%ls", test_id());
  run_name[95] = 0;
  one_run = CreateMutexW(NULL, TRUE, ps_test_run() ? run_name : L"Local\\PinShot.OneRun");
  if (one_run && GetLastError() == ERROR_ALREADY_EXISTS) {
    CloseHandle(one_run);
    one_run = NULL;
    HWND other = FindWindowW(ps_class(), NULL);
    if (other) {
      DWORD pid = 0;
      GetWindowThreadProcessId(other, &pid);
      AllowSetForegroundWindow(pid);
      PostMessageW(other, WM_PS_AGAIN, (WPARAM)again, 0);
    }
    return 0;
  }
  tray_window_made();
  if (!_wgetenv(L"MBUI_SHADERS")) {
    wchar_t local[MAX_PATH] = {0}, app_dir[MAX_PATH * 2] = {0}, sh_dir[MAX_PATH * 2] = {0};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    if (n > 0 && n < MAX_PATH - 40) {
      _snwprintf(app_dir, MAX_PATH * 2 - 1, L"%ls\\PinShot", local);
      CreateDirectoryW(app_dir, NULL);
      _snwprintf(sh_dir, MAX_PATH * 2 - 1, L"%ls\\shaders", app_dir);
      CreateDirectoryW(sh_dir, NULL);
      _wputenv_s(L"MBUI_SHADERS", sh_dir);
    }
  }
  taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
  ChangeWindowMessageFilterEx(tray_hwnd, taskbar_created, MSGFLT_ALLOW, NULL);
  atexit(tray_gone);
  if (!ps_test_run()) {
    RegisterApplicationRestart(L"", RESTART_NO_CRASH | RESTART_NO_HANG);
  }
  ps_rec_sweep_temp();
  const char *how = getenv("PINSHOT_CAPTURE");
  wgc_off = how && !strcmp(how, "gdi");
  if (!wgc_off) {
    power_note = RegisterPowerSettingNotification(tray_hwnd, &display_state_guid, DEVICE_NOTIFY_WINDOW_HANDLE);
    wts_note = WTSRegisterSessionNotification(tray_hwnd, NOTIFY_FOR_THIS_SESSION) ? 1 : 0;
  }
  return 1;
}

extern void *mb_render_context(void);
extern void *mb_render_device(void);
extern void mb_render_trim(void);
void ps_wgc_set_keep(int keep);
void ps_gpu_flush(void);
int ps_capture_keep_on(void) { return keep_gpu_warm; }

void ps_set_capture_keep(int32_t keep) {
  InterlockedExchange(&keep_gpu_warm, keep != 0);
  if (!wgc_off) ps_wgc_set_keep(keep);
  if (!keep) {
    if (tray_hwnd) {
      KillTimer(tray_hwnd, PS_IDLE_TRIM_TIMER);
      KillTimer(tray_hwnd, PS_WARM_TRIM_TIMER);
      PostMessageW(tray_hwnd, WM_PS_TRIM, 0, 0);
    }
    if (!capture_open && !cap_busy) {
      warm_helper_stop();
      warm_worker_shutdown();
    }
  } else {
    warm_prewarm_if_hdr();
  }
}

void ps_tray_note(const uint8_t *title, int64_t title_len, const uint8_t *text, int64_t text_len) {
  if (!tray_on) return;
  NOTIFYICONDATAW n = tray;
  n.uFlags = NIF_INFO;
  n.dwInfoFlags = NIIF_INFO;
  wchar_t *t = ps_wide_slice(title, title_len), *b = ps_wide_slice(text, text_len);
  lstrcpynW(n.szInfoTitle, t, 64);
  lstrcpynW(n.szInfo, b, 256);
  free(t);
  free(b);
  Shell_NotifyIconW(NIM_MODIFY, &n);
}

int32_t ps_tray_on(void) { return tray_on; }

void ps_set_tray(int32_t on) {
  tray_want = on ? 1 : 0;
  if (ps_test_run()) return;
  if (tray_want) {
    if (!tray_on && tray_hwnd) tray_put();
  } else {
    if (tray_on) tray_gone();
  }
}

int32_t ps_hotkey(int32_t which, int32_t mods, int32_t vk) {
  if (which <= 0 || which >= HK_MOST || !tray_hwnd) return 0;
  if (hk_on[which]) UnregisterHotKey(tray_hwnd, which);
  hk_on[which] = 0;
  if (vk == 0 || ps_test_run()) return 1;
  hk_on[which] = RegisterHotKey(tray_hwnd, which, (UINT)mods | MOD_NOREPEAT, (UINT)vk) ? 1 : 0;
  return hk_on[which];
}

static HHOOK key_hook;
static int key_mods;

static void key_record_end(const char *how, int mods, int vk) {
  if (key_hook) {
    UnhookWindowsHookEx(key_hook);
    key_hook = NULL;
  }
  key_mods = 0;
  char json[96];
  snprintf(json, sizeof json, "{\"do\":\"key-pressed\",\"how\":\"%s\",\"mods\":%d,\"vk\":%d}", how, mods, vk);
  ps_tell(json);
}

static int key_mod_of(DWORD vk) {
  switch (vk) {
    case VK_MENU: case VK_LMENU: case VK_RMENU: return MOD_ALT;
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: return MOD_CONTROL;
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: return MOD_SHIFT;
    case VK_LWIN: case VK_RWIN: return MOD_WIN;
  }
  return 0;
}

static LRESULT CALLBACK key_hook_proc(int code, WPARAM wp, LPARAM lp) {
  if (code != HC_ACTION || !key_hook) return CallNextHookEx(NULL, code, wp, lp);
  const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)lp;
  if (k->flags & LLKHF_INJECTED) return CallNextHookEx(NULL, code, wp, lp);
  DWORD pid = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &pid);
  if (pid != GetCurrentProcessId()) {
    key_record_end("cancel", 0, 0);
    return CallNextHookEx(NULL, code, wp, lp);
  }
  int down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
  int mod = key_mod_of(k->vkCode);
  if (mod) {
    if (down) key_mods |= mod;
    else key_mods &= ~mod;
    return 1;
  }
  if (!down) return 1;
  int vk = (int)k->vkCode;
  if (vk == VK_ESCAPE && key_mods == 0) key_record_end("cancel", 0, 0);
  else if ((vk == VK_BACK || vk == VK_DELETE) && key_mods == 0) key_record_end("clear", 0, 0);
  else key_record_end("key", key_mods, vk);
  return 1;
}

int32_t ps_key_record(int32_t on) {
  if (!on) {
    if (key_hook) UnhookWindowsHookEx(key_hook);
    key_hook = NULL;
    key_mods = 0;
    return 1;
  }
  if (key_hook) return 1;
  key_mods = 0;
  if (GetAsyncKeyState(VK_MENU) & 0x8000) key_mods |= MOD_ALT;
  if (GetAsyncKeyState(VK_CONTROL) & 0x8000) key_mods |= MOD_CONTROL;
  if (GetAsyncKeyState(VK_SHIFT) & 0x8000) key_mods |= MOD_SHIFT;
  if ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) key_mods |= MOD_WIN;
  key_hook = SetWindowsHookExW(WH_KEYBOARD_LL, key_hook_proc, GetModuleHandleW(NULL), 0);
  return key_hook ? 1 : 0;
}

uint8_t *ps_key_name(int32_t vk) {
  wchar_t name[64] = {0};
  if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
    name[0] = (wchar_t)vk;
  } else if (vk >= VK_F1 && vk <= VK_F24) {
    _snwprintf(name, 63, L"F%d", vk - VK_F1 + 1);
  } else {
    const wchar_t *fixed = NULL;
    switch (vk) {
      case VK_SNAPSHOT: fixed = L"PrtSc"; break;
      case VK_SPACE: fixed = L"Space"; break;
      case VK_RETURN: fixed = L"Enter"; break;
      case VK_TAB: fixed = L"Tab"; break;
      case VK_PAUSE: fixed = L"Pause"; break;
      case VK_INSERT: fixed = L"Insert"; break;
      case VK_HOME: fixed = L"Home"; break;
      case VK_END: fixed = L"End"; break;
      case VK_PRIOR: fixed = L"PgUp"; break;
      case VK_NEXT: fixed = L"PgDn"; break;
      case VK_LEFT: fixed = L"\x2190"; break;
      case VK_UP: fixed = L"\x2191"; break;
      case VK_RIGHT: fixed = L"\x2192"; break;
      case VK_DOWN: fixed = L"\x2193"; break;
    }
    if (fixed) {
      lstrcpynW(name, fixed, 64);
    } else {
      UINT sc = MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC_EX);
      LONG lp = (LONG)((sc & 0xFF) << 16);
      if (sc & 0xFF00) lp |= 1 << 24;
      if (!GetKeyNameTextW(lp, name, 63)) _snwprintf(name, 63, L"Key %d", vk);
    }
  }
  return ps_utf8_bytes(name);
}

// A window kept beside another (a pin's text bar beside the pin): below it, its right edge on the other's; above
// it where the screen ends below; inside its foot where neither has room. Moved, shown and hidden with it.
void ps_hit_inset(int32_t wid, int32_t l, int32_t t, int32_t r, int32_t b);

static void follow_place(HWND child) {
  HWND parent = (HWND)GetPropW(child, L"PinShot.FollowOf");
  if (!parent || !IsWindow(parent)) return;
  int w = (int)(INT_PTR)GetPropW(child, L"PinShot.FollowW"), hh = (int)(INT_PTR)GetPropW(child, L"PinShot.FollowH");
  RECT pr;
  if (!GetWindowRect(parent, &pr)) return;
  UINT dpi = GetDpiForWindow(parent);
  if (!dpi) dpi = 96;
  int cw = MulDiv(w, (int)dpi, 96), ch = MulDiv(hh, (int)dpi, 96), gap = MulDiv(2, (int)dpi, 96);
  HMONITOR m = MonitorFromRect(&pr, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi = {sizeof mi};
  GetMonitorInfoW(m, &mi);
  RECT a = mi.rcWork;
  int x = pr.right - cw;
  if (x + cw > a.right) x = a.right - cw;
  if (x < a.left) x = a.left;
  int y = pr.bottom + gap;
  if (y + ch > a.bottom) y = pr.top - gap - ch;
  if (y < a.top) y = pr.bottom - ch;
  BOOL shown = IsWindowVisible(parent);
  int pad = MulDiv((int)(INT_PTR)GetPropW(child, L"PinShot.FollowHalo"), (int)dpi, 96);
  ps_hit_inset((int32_t)(INT_PTR)GetPropW(child, L"PinShot.Wid"), pad, pad, pad, pad);
  SetWindowPos(child, NULL, x - pad, y - pad, cw + 2 * pad, ch + 2 * pad, SWP_NOACTIVATE | SWP_NOZORDER | (shown ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
}

static void sync_pin_timer(HWND h) {
  INT_PTR tr = (INT_PTR)GetPropW(h, L"PinShot.TrFrames");
  INT_PTR act = (INT_PTR)GetPropW(h, L"PinShot.ActFrames");
  if (tr > 0 || act > 0) SetTimer(h, 0x5053, 16, NULL);
  else KillTimer(h, 0x5053);
}

// Pin `wid` drawn again every 16 ms for `n` more frames (0: stopped), each frame a "tick" told: what moves in it
// (a translation being waited for) moves on.
void ps_pin_frames(int32_t wid, int32_t n) {
  HWND h = own_window(wid);
  if (!h) return;
  if (n <= 0) RemovePropW(h, L"PinShot.TrFrames");
  else SetPropW(h, L"PinShot.TrFrames", (HANDLE)(INT_PTR)n);
  sync_pin_timer(h);
}

void mb_render_set_clear(int wid, int on);

void ps_follow(int32_t child_wid, int32_t parent_wid, int32_t w, int32_t h, int32_t halo) {
  HWND child = own_window(child_wid);
  if (!child) return;
  mb_render_set_clear(child_wid, 1);
  HWND parent = parent_wid > 0 ? own_window(parent_wid) : NULL;
  HWND was = (HWND)GetPropW(child, L"PinShot.FollowOf");
  if (was && was != parent) RemovePropW(was, L"PinShot.Follower");
  if (!parent) {
    RemovePropW(child, L"PinShot.FollowOf");
    return;
  }
  SetPropW(child, L"PinShot.FollowOf", parent);
  SetPropW(child, L"PinShot.FollowHalo", (HANDLE)(INT_PTR)halo);
  SetPropW(child, L"PinShot.FollowW", (HANDLE)(INT_PTR)w);
  SetPropW(child, L"PinShot.FollowH", (HANDLE)(INT_PTR)h);
  SetPropW(parent, L"PinShot.Follower", child);
  // (owned by it: above it in the order of windows, whatever it is raised or lowered to)
  SetWindowLongPtrW(child, GWLP_HWNDPARENT, (LONG_PTR)parent);
  follow_place(child);
}

static void ps_hit_inset_sync(HWND h) {
  if (!h || !IsWindow(h)) return;
  UINT_PTR packed = (UINT_PTR)GetPropW(h, L"PinShot.HitInset");
  LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
  if (!packed || ps_test_run()) {
    RemovePropW(h, L"PinShot.HitHeld");
    LONG_PTR next = ex & ~WS_EX_TRANSPARENT;
    if (GetPropW(h, L"PinShot.HitLayered") != NULL) {
      RemovePropW(h, L"PinShot.HitLayered");
      if (!GetPropW(h, L"PinShot.Opacity")) next &= ~WS_EX_LAYERED;
    }
    if (next != ex) {
      SetWindowLongPtrW(h, GWL_EXSTYLE, next);
      SetWindowPos(h, NULL, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    return;
  }
  int il = (int)(packed & 0xFFFF);
  int it = (int)((packed >> 16) & 0xFFFF);
  int ir = (int)((packed >> 32) & 0xFFFF);
  int ib = (int)((packed >> 48) & 0xFFFF);
  RECT wr;
  POINT pt;
  if (!GetWindowRect(h, &wr) || !GetCursorPos(&pt)) return;
  int px = pt.x - wr.left;
  int py = pt.y - wr.top;
  BOOL inside = px >= il && py >= it && px < (wr.right - wr.left) - ir && py < (wr.bottom - wr.top) - ib;
  BOOL btn_down = ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) | GetAsyncKeyState(VK_MBUTTON)) & 0x8000) != 0;
  if (!btn_down) {
    RemovePropW(h, L"PinShot.HitHeld");
  } else if ((inside && !(ex & WS_EX_TRANSPARENT)) || GetCapture() == h) {
    SetPropW(h, L"PinShot.HitHeld", (HANDLE)1);
  }
  BOOL keep_solid = inside || GetCapture() == h || (btn_down && GetPropW(h, L"PinShot.HitHeld") != NULL);
  BOOL want_pass = !keep_solid;
  if (!(ex & WS_EX_LAYERED)) {
    SetPropW(h, L"PinShot.HitLayered", (HANDLE)1);
    ex |= WS_EX_LAYERED;
    SetWindowLongPtrW(h, GWL_EXSTYLE, want_pass ? (ex | WS_EX_TRANSPARENT) : (ex & ~WS_EX_TRANSPARENT));
    SetLayeredWindowAttributes(h, 0, 255, LWA_ALPHA);
    SetWindowPos(h, NULL, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    return;
  }
  BOOL is_pass = (ex & WS_EX_TRANSPARENT) != 0;
  if (want_pass != is_pass) {
    SetWindowLongPtrW(h, GWL_EXSTYLE, want_pass ? (ex | WS_EX_TRANSPARENT) : (ex & ~WS_EX_TRANSPARENT));
    SetWindowPos(h, NULL, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  }
}

int ps_hwnd_hit_solid(HWND h, int sx, int sy) {
  if (!h || !IsWindow(h) || !IsWindowVisible(h)) return 0;
  if (GetPropW(h, L"PinShot.Closing")) return 0;
  RECT wr;
  if (!GetWindowRect(h, &wr)) return 0;
  int il = 0, it = 0, ir = 0, ib = 0;
  UINT_PTR packed = (UINT_PTR)GetPropW(h, L"PinShot.HitInset");
  if (packed) {
    il = (int)(packed & 0xFFFF);
    it = (int)((packed >> 16) & 0xFFFF);
    ir = (int)((packed >> 32) & 0xFFFF);
    ib = (int)((packed >> 48) & 0xFFFF);
  }
  return (sx >= wr.left + il && sy >= wr.top + it && sx < wr.right - ir && sy < wr.bottom - ib) ? 1 : 0;
}

void ps_hwnd_hit_sync(HWND h) {
  ps_hit_inset_sync(h);
}

static LRESULT CALLBACK own_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR wid) {
  (void)id;
  switch (msg) {
    case WM_WINDOWPOSCHANGED: {
      HWND f = (HWND)GetPropW(h, L"PinShot.Follower");
      if (f && IsWindow(f) && (HWND)GetPropW(f, L"PinShot.FollowOf") == h) follow_place(f);
      break;
    }
    case WM_MOUSEMOVE:
    case WM_NCMOUSEMOVE:
      if (GetPropW(h, L"PinShot.HitInset")) ps_hit_inset_sync(h);
      break;
    case WM_QUERYENDSESSION:
      return TRUE;
    case WM_ENDSESSION:
      if (wp) ps_quit();
      return 0;
    case WM_DPICHANGED:
      InvalidateRect(h, NULL, FALSE);
      return 0;
    case WM_CLOSE: {
      if (GetPropW(h, L"PinShot.Closing")) break;
      char json[64];
      snprintf(json, sizeof json, "{\"do\":\"close\",\"wid\":%d}", (int)wid);
      ps_tell(json);
      return 0;
    }
    case WM_ACTIVATE: {
      int on = LOWORD(wp) != WA_INACTIVE;
      int other = 0;
      if (!on && lp) other = (int)(INT_PTR)GetPropW((HWND)lp, L"PinShot.Wid");
      char json[96];
      snprintf(json, sizeof json, "{\"do\":\"active\",\"wid\":%d,\"on\":%d,\"other\":%d}", (int)wid, on, other);
      ps_tell(json);
      if (wid == 0) {
        InvalidateRect(h, NULL, FALSE);
        break;
      }
      SetPropW(h, L"PinShot.ActFrames", (HANDLE)(INT_PTR)(on ? 30 : 2));
      sync_pin_timer(h);
      break;
    }
    case WM_PS_MOVE: {
      // (the system's move, as a title bar's, while the button is held; then the press let go of where it ends:
      // the move's loop takes the button's release, which mbui never hears)
      // (none where the button is up already: the press was a click, its release heard)
      if (GetKeyState(VK_LBUTTON) >= 0) return 0;
      POINT p;
      GetCursorPos(&p);
      ReleaseCapture();
      SendMessageW(h, WM_NCLBUTTONDOWN, HTCAPTION, MAKELPARAM(p.x, p.y));
      GetCursorPos(&p);
      ScreenToClient(h, &p);
      PostMessageW(h, WM_LBUTTONUP, 0, MAKELPARAM(p.x, p.y));
      return 0;
    }
    case WM_TIMER:
      if (wp == 0x5053) {
        INT_PTR tr = (INT_PTR)GetPropW(h, L"PinShot.TrFrames");
        INT_PTR act = (INT_PTR)GetPropW(h, L"PinShot.ActFrames");
        char json[48];
        snprintf(json, sizeof json, "{\"do\":\"tick\",\"wid\":%d}", (int)wid);
        ps_tell(json);
        InvalidateRect(h, NULL, FALSE);
        if (tr <= 1) RemovePropW(h, L"PinShot.TrFrames");
        else SetPropW(h, L"PinShot.TrFrames", (HANDLE)(tr - 1));
        if (act <= 1) RemovePropW(h, L"PinShot.ActFrames");
        else SetPropW(h, L"PinShot.ActFrames", (HANDLE)(act - 1));
        sync_pin_timer(h);
        return 0;
      }
      if (wp == 0x5054) {
        ps_hit_inset_sync(h);
        return 0;
      }
      break;
    case WM_USER + 0x51: {
      if (ps_test_run()) {
        extern int mb_render_snap_win(int wid, const wchar_t *path);
        wchar_t path[MAX_PATH] = {0};
        if (!GetEnvironmentVariableW(L"PINSHOT_SNAP_PATH", path, MAX_PATH) || !path[0]) {
          wchar_t tmp[MAX_PATH] = {0};
          GetTempPathW(MAX_PATH, tmp);
          _snwprintf(path, MAX_PATH, L"%lspinshot-snap.png", tmp);
        }
        return mb_render_snap_win((int)wid, path);
      }
      break;
    }
    case WM_NCHITTEST: {
      UINT_PTR packed = (UINT_PTR)GetPropW(h, L"PinShot.HitInset");
      if (packed) {
        int il = (int)(packed & 0xFFFF);
        int it = (int)((packed >> 16) & 0xFFFF);
        int ir = (int)((packed >> 32) & 0xFFFF);
        int ib = (int)((packed >> 48) & 0xFFFF);
        RECT wr;
        GetWindowRect(h, &wr);
        int px = (int)(short)LOWORD(lp) - wr.left;
        int py = (int)(short)HIWORD(lp) - wr.top;
        if (px < il || py < it || px >= (wr.right - wr.left) - ir || py >= (wr.bottom - wr.top) - ib) {
          return HTTRANSPARENT;
        }
      }
      break;
    }
    case WM_NCDESTROY:
      KillTimer(h, 0x5053);
      KillTimer(h, 0x5054);
      RemovePropW(h, L"PinShot.TrFrames");
      RemovePropW(h, L"PinShot.ActFrames");
      RemovePropW(h, L"PinShot.Closing");
      RemovePropW(h, L"PinShot.Clear");
      RemovePropW(h, L"PinShot.Cloaked");
      RemovePropW(h, L"PinShot.FollowHalo");
      RemovePropW(h, L"PinShot.Wid");
      RemovePropW(h, L"PinShot.Own");
      RemovePropW(h, L"PinShot.Pin");
      RemovePropW(h, L"PinShot.HitInset");
      RemovePropW(h, L"PinShot.HitHeld");
      RemovePropW(h, L"PinShot.HitLayered");
      RemovePropW(h, L"PinShot.Opacity");
      RemoveWindowSubclass(h, own_proc, 1);
      break;
  }
  return DefSubclassProc(h, msg, wp, lp);
}

static HWND own_window(int wid) { return (HWND)mb_app_hwnd_of(wid); }

void ps_move_window(int32_t wid) {
  HWND h = own_window(wid);
  if (h) PostMessageW(h, WM_PS_MOVE, 0, 0);
}

void ps_let_close(int32_t wid) {
  HWND h = own_window(wid);
  if (!h) return;
  SetPropW(h, L"PinShot.Closing", (HANDLE)1);
  KillTimer(h, 0x5054);
  RemovePropW(h, L"PinShot.HitInset");
  LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
  if (ex & WS_EX_LAYERED) {
    SetLayeredWindowAttributes(h, 0, 0, LWA_ALPHA);
  }
  BOOL on = TRUE;
  DwmSetWindowAttribute(h, DWMWA_CLOAK, &on, sizeof on);
  ShowWindow(h, SW_HIDE);
}

void ps_hit_inset(int32_t wid, int32_t l, int32_t t, int32_t r, int32_t b) {
  HWND h = own_window(wid);
  if (!h) return;
  if (l <= 0 && t <= 0 && r <= 0 && b <= 0) {
    KillTimer(h, 0x5054);
    RemovePropW(h, L"PinShot.HitInset");
    ps_hit_inset_sync(h);
    return;
  }
  UINT_PTR packed = ((UINT_PTR)(l & 0xFFFF)) |
                    (((UINT_PTR)(t & 0xFFFF)) << 16) |
                    (((UINT_PTR)(r & 0xFFFF)) << 32) |
                    (((UINT_PTR)(b & 0xFFFF)) << 48);
  SetPropW(h, L"PinShot.HitInset", (HANDLE)packed);
  ps_hit_inset_sync(h);
  if (!ps_test_run()) SetTimer(h, 0x5054, 10, NULL);
}

extern void mb_app_window_keep_cloaked(int wid, int on);
extern void mb_render_set_clear(int wid, int on);

static void test_cloak(HWND h, int wid) {
  static int cloaked = -1;
  if (cloaked < 0) cloaked = ps_test_run() && getenv("PINSHOT_TEST_CLOAKED") ? 1 : 0;
  if (!cloaked || !h || wid == 0) return;
  BOOL b = TRUE;
  DwmSetWindowAttribute(h, DWMWA_CLOAK, &b, sizeof b);
  mb_app_window_keep_cloaked(wid, 1);
}

int32_t ps_own(int32_t wid, int32_t topmost) {
  HWND h = own_window(wid);
  if (!h) return 0;
  test_cloak(h, wid);
  LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE);
  style &= ~(LONG_PTR)(WS_OVERLAPPEDWINDOW);
  style |= WS_POPUP;
  SetWindowLongPtrW(h, GWL_STYLE, style);
  LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
  ex &= ~(LONG_PTR)WS_EX_APPWINDOW;
  ex |= WS_EX_TOOLWINDOW;
  if (topmost == 2) ex |= WS_EX_NOACTIVATE;
  SetWindowLongPtrW(h, GWL_EXSTYLE, ex);
  SetPropW(h, L"PinShot.Wid", (HANDLE)(INT_PTR)wid);
  SetPropW(h, L"PinShot.Own", (HANDLE)1);
  DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_DONOTROUND;
  DwmSetWindowAttribute(h, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof corner);
  COLORREF no_border = 0xFFFFFFFEu;
  DwmSetWindowAttribute(h, 34 /* DWMWA_BORDER_COLOR */, &no_border, sizeof no_border);
  BOOL no = TRUE;
  DwmSetWindowAttribute(h, DWMWA_TRANSITIONS_FORCEDISABLED, &no, sizeof no);
  SetWindowSubclass(h, own_proc, 1, (DWORD_PTR)wid);
  SetWindowPos(h, topmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  if (wid == 0 && !keep_gpu_warm) ps_gpu_flush();
  return 1;
}

// Window `wid` given DWM's shadow round it (a pin: it stands off what is under it). A popup has none of its own; DWM
// draws one round a window whose frame it renders and that reaches into the client by a pixel.
void ps_shadow(int32_t wid) {
  HWND h = own_window(wid);
  if (!h) return;
  SetPropW(h, L"PinShot.Pin", (HANDLE)1);
  enum DWMNCRENDERINGPOLICY p = DWMNCRP_ENABLED;
  DwmSetWindowAttribute(h, DWMWA_NCRENDERING_POLICY, &p, sizeof p);
  MARGINS m = {1, 1, 1, 1};
  DwmExtendFrameIntoClientArea(h, &m);
}

void ps_toast_place(int32_t wid, int32_t w, int32_t h) {
  HWND hw = own_window(wid);
  if (!hw) return;
  test_cloak(hw, wid);
  mb_render_set_clear(wid, 1);
  LONG_PTR ex = GetWindowLongPtrW(hw, GWL_EXSTYLE);
  if ((ex & (WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)) != (WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)) {
    SetWindowLongPtrW(hw, GWL_EXSTYLE, ex | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
  }
  DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_DONOTROUND;
  DwmSetWindowAttribute(hw, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof corner);
  COLORREF no_border = 0xFFFFFFFEu;
  DwmSetWindowAttribute(hw, 34 /* DWMWA_BORDER_COLOR */, &no_border, sizeof no_border);
  POINT p;
  GetCursorPos(&p);
  HMONITOR mon = MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi = {sizeof mi};
  GetMonitorInfoW(mon, &mi);
  UINT dx = monitor_dpi(mon);
  int ww = MulDiv(w, (int)dx, 96), wh = MulDiv(h, (int)dx, 96);
  RECT a = mi.rcWork;
  int x = p.x - ww / 2, y = p.y - MulDiv(4, (int)dx, 96);
  if (y + wh > a.bottom) y = p.y - wh + MulDiv(18, (int)dx, 96);
  if (x < a.left) x = a.left;
  if (x + ww > a.right) x = a.right - ww;
  if (y < a.top) y = a.top;
  if (y + wh > a.bottom) y = a.bottom - wh;
  SetWindowPos(hw, HWND_TOPMOST, x, y, ww, wh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

static void force_foreground(HWND hw) {
  SetForegroundWindow(hw);
  if (GetForegroundWindow() != hw) {
    HWND fg = GetForegroundWindow();
    DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, NULL) : 0;
    DWORD cur_tid = GetCurrentThreadId();
    if (fg_tid && fg_tid != cur_tid) {
      AttachThreadInput(cur_tid, fg_tid, TRUE);
      BringWindowToTop(hw);
      SetForegroundWindow(hw);
      SetFocus(hw);
      AttachThreadInput(cur_tid, fg_tid, FALSE);
      return;
    }
  }
  SetFocus(hw);
}

void ps_place(int32_t wid, int32_t x, int32_t y, int32_t w, int32_t h, int32_t show, int32_t focus) {
  HWND hw = own_window(wid);
  if (!hw) return;
  if (show) test_cloak(hw, wid);
  UINT f = SWP_NOACTIVATE | (show ? SWP_SHOWWINDOW : SWP_NOZORDER);
  HWND after = show && (GetWindowLongPtrW(hw, GWL_EXSTYLE) & WS_EX_TOPMOST) ? HWND_TOPMOST : (show ? HWND_TOP : NULL);
  SetWindowPos(hw, after, x, y, w, h, f);
  if (show && focus) {
    force_foreground(hw);
  }
}

void ps_center(int32_t wid, int32_t w, int32_t h) {
  HWND hw = own_window(wid);
  if (!hw) return;
  test_cloak(hw, wid);
  POINT p;
  GetCursorPos(&p);
  HMONITOR mon = MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi = {sizeof mi};
  GetMonitorInfoW(mon, &mi);
  UINT dx = monitor_dpi(mon);
  BOOL dark = TRUE;
  DwmSetWindowAttribute(hw, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof dark);
  RECT r = {0, 0, MulDiv(w, (int)dx, 96), MulDiv(h, (int)dx, 96)};
  AdjustWindowRectExForDpi(&r, (DWORD)GetWindowLongPtrW(hw, GWL_STYLE), FALSE, (DWORD)GetWindowLongPtrW(hw, GWL_EXSTYLE), dx);
  r.top = 0;
  int ww = r.right - r.left, wh = r.bottom - r.top;
  RECT a = mi.rcWork;
  if (wh > a.bottom - a.top - 24) wh = a.bottom - a.top - 24;
  int x = a.left + ((a.right - a.left) - ww) / 2, y = a.top + ((a.bottom - a.top) - wh) / 2;
  SetWindowPos(hw, NULL, x, y, ww, wh, SWP_NOZORDER | SWP_SHOWWINDOW);
  SetForegroundWindow(hw);
}

extern void mb_app_reveal_after_frame(int wid);
extern void mb_app_cancel_reveal(int wid);
extern void mb_host_window_show(void);

void ps_hide(int32_t wid) {
  if (wid == 0) mb_app_cancel_reveal(0);
  HWND h = own_window(wid);
  if (h) ShowWindow(h, SW_HIDE);
}

void ps_cloak(int32_t wid, int32_t on) {
  HWND h = own_window(wid);
  if (!h) return;
  if (wid == 0 && !on) {
    // Release Invar's startup window_hold() so uncloaking clears WS_EX_TRANSPARENT on the capture overlay.
    mb_host_window_show();
    mb_app_reveal_after_frame(0);
    return;
  }
  if (wid == 0) mb_app_cancel_reveal(0);
  BOOL b = on ? TRUE : FALSE;
  DwmSetWindowAttribute(h, DWMWA_CLOAK, &b, sizeof b);
  if (wid != 0) {
    mb_app_window_keep_cloaked(wid, on ? 1 : 0);
  }
}

// Whether window `wid` is on the screen: shown and uncloaked (Invar uncloaks a new window once the compositor has
// taken its first frame). A test run's windows stay cloaked: shown is enough there.
int32_t ps_win_revealed(int32_t wid) {
  HWND h = own_window(wid);
  if (!h || !IsWindowVisible(h)) return 0;
  const char *cl = getenv("PINSHOT_TEST_CLOAKED");
  if (cl && cl[0]) return 1;
  BOOL cloaked = FALSE;
  if (FAILED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked))) return 1;
  return cloaked ? 0 : 1;
}

void ps_topmost(int32_t wid, int32_t on, int32_t front) {
  HWND h = own_window(wid);
  if (!h) return;
  UINT flags = SWP_NOMOVE | SWP_NOSIZE | (front ? SWP_SHOWWINDOW : SWP_NOACTIVATE);
  SetWindowPos(h, on ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, flags);
  if (front) {
    if (!on) SetWindowPos(h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    force_foreground(h);
    SetPropW(h, L"PinShot.Frames", (HANDLE)(INT_PTR)30);
    SetTimer(h, 0x5053, 16, NULL);
  }
}

void ps_opacity(int32_t wid, int32_t alpha) {
  HWND h = own_window(wid);
  if (!h) return;
  LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
  if (alpha >= 255) {
    RemovePropW(h, L"PinShot.Opacity");
    if (GetPropW(h, L"PinShot.HitInset") && !ps_test_run()) {
      SetPropW(h, L"PinShot.HitLayered", (HANDLE)1);
      SetLayeredWindowAttributes(h, 0, 255, LWA_ALPHA);
    } else if (ex & WS_EX_LAYERED) {
      SetWindowLongPtrW(h, GWL_EXSTYLE, ex & ~(LONG_PTR)WS_EX_LAYERED);
    }
    return;
  }
  SetPropW(h, L"PinShot.Opacity", (HANDLE)1);
  if (!(ex & WS_EX_LAYERED)) SetWindowLongPtrW(h, GWL_EXSTYLE, ex | WS_EX_LAYERED);
  SetLayeredWindowAttributes(h, 0, (BYTE)(alpha < 20 ? 20 : alpha), LWA_ALPHA);
}

typedef struct {
  POINT at;
  DWORD self;
  HWND found;
} LabelFind;

static BOOL CALLBACK label_each(HWND h, LPARAM lp) {
  LabelFind *f = (LabelFind *)lp;
  if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
  DWORD pid = 0;
  GetWindowThreadProcessId(h, &pid);
  if (pid == f->self && (h == own_window(0) || GetPropW(h, L"PinShot.Own") != NULL)) return TRUE;
  BOOL cloaked = FALSE;
  if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked) return TRUE;
  if (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
  RECT r;
  if (!GetWindowRect(h, &r) || !PtInRect(&r, f->at)) return TRUE;
  f->found = h;
  return FALSE;
}

uint8_t *ps_window_label(int32_t x, int32_t y) {
  LabelFind f = {{x, y}, GetCurrentProcessId(), NULL};
  EnumWindows(label_each, (LPARAM)&f);
  if (!f.found) return ps_buf_empty();
  wchar_t title[256] = {0}, exe[MAX_PATH] = {0};
  GetWindowTextW(f.found, title, 255);
  DWORD pid = 0;
  GetWindowThreadProcessId(f.found, &pid);
  HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (p) {
    DWORD n = MAX_PATH;
    if (!QueryFullProcessImageNameW(p, 0, exe, &n)) exe[0] = 0;
    CloseHandle(p);
  }
  const wchar_t *base = wcsrchr(exe, L'\\');
  base = base ? base + 1 : exe;
  wchar_t both[400];
  _snwprintf(both, 399, L"%ls\t%ls", base, title);
  both[399] = 0;
  for (wchar_t *c = both; *c; c++)
    if (*c == L'\n' || *c == L'\r') *c = L' ';
  return ps_utf8_bytes(both);
}

uint8_t *ps_window_rect(int32_t wid) {
  HWND h = own_window(wid);
  RECT r = {0};
  if (!h || !GetWindowRect(h, &r)) return ps_buf_empty();
  char s[96];
  snprintf(s, sizeof s, "%ld,%ld,%ld,%ld,%u", r.left, r.top, r.right - r.left, r.bottom - r.top, GetDpiForWindow(h));
  return ps_text(s);
}

int32_t ps_shift_down(void) { return GetKeyState(VK_SHIFT) < 0; }
int32_t ps_alt_down(void) { return GetKeyState(VK_MENU) < 0; }

uint8_t *ps_pointer(void) {
  POINT p = {0, 0};
  GetCursorPos(&p);
  char s[48];
  snprintf(s, sizeof s, "%ld,%ld", p.x, p.y);
  return ps_text(s);
}

static void gpu_trim_now(int force_trim) {
  mb_render_trim();
  ID3D11DeviceContext *ctx = (ID3D11DeviceContext *)mb_render_context();
  if (ctx) {
    ID3D11DeviceContext_ClearState(ctx);
    ID3D11DeviceContext_Flush(ctx);
  }
  if (!keep_gpu_warm || force_trim) {
    ID3D11Device *dev = (ID3D11Device *)mb_render_device();
    IDXGIDevice3 *xd = NULL;
    if (dev && SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice3, (void **)&xd))) {
      IDXGIDevice3_Trim(xd);
      IDXGIDevice3_Release(xd);
    }
    if (!wgc_off) ps_wgc_trim();
    if (!keep_gpu_warm && !capture_open && !cap_busy) warm_helper_stop();
  }
}

void ps_gpu_flush(void) {
  if (tray_hwnd) SetTimer(tray_hwnd, PS_TRIM_SOON_TIMER, 300, NULL);
}

uint8_t *ps_memory(void) {
  PROCESS_MEMORY_COUNTERS_EX pm;
  memset(&pm, 0, sizeof pm);
  pm.cb = sizeof pm;
  typedef BOOL(WINAPI * GetPmi)(HANDLE, PROCESS_MEMORY_COUNTERS *, DWORD);
  static GetPmi get;
  if (!get) get = (GetPmi)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "K32GetProcessMemoryInfo");
  if (get) get(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pm, sizeof pm);
  char s[64];
  snprintf(s, sizeof s, "%llu,%llu", (unsigned long long)pm.WorkingSetSize, (unsigned long long)pm.PrivateUsage);
  return ps_text(s);
}

static const wchar_t *data_dir(void) {
  static wchar_t dir[MAX_PATH * 2];
  if (!dir[0]) {
    wchar_t *p = NULL;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_RoamingAppData, 0, NULL, &p))) {
      if (ps_test_run()) _snwprintf(dir, MAX_PATH * 2 - 1, L"%ls\\PinShot-test%ls", p, test_id());
      else _snwprintf(dir, MAX_PATH * 2 - 1, L"%ls\\PinShot", p);
      CoTaskMemFree(p);
    }
    if (dir[0]) CreateDirectoryW(dir, NULL);
  }
  return dir;
}

uint8_t *ps_data_dir(void) {
  return ps_utf8_bytes(data_dir());
}

static int valid_secret_slot(const uint8_t *slot, int64_t len, char out[65]) {
  if (!slot || len <= 0 || len > 64) return 0;
  for (int64_t i = 0; i < len; i++) {
    uint8_t c = slot[i];
    int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    if (!ok) return 0;
    out[i] = (char)c;
  }
  out[len] = 0;
  return 1;
}

typedef struct {
  char slot[65];
  uint8_t *val;
  size_t len;
} TestSecretSlot;

static TestSecretSlot test_secrets[32];

static int test_secret_disabled(void) {
  const char *v = getenv("PINSHOT_TEST_NO_SECRET_STORE");
  return v && v[0] && strcmp(v, "0") != 0;
}

static int secret_file_path(const char *slot, wchar_t out[MAX_PATH * 2], wchar_t dir_out[MAX_PATH * 2]) {
  const wchar_t *base = data_dir();
  if (!base || !base[0]) return 0;
  _snwprintf(dir_out, MAX_PATH * 2 - 1, L"%ls\\secrets", base);
  dir_out[MAX_PATH * 2 - 1] = 0;
  wchar_t wslot[65];
  for (int i = 0; slot[i] && i < 64; i++) wslot[i] = (wchar_t)(unsigned char)slot[i];
  wslot[strlen(slot)] = 0;
  _snwprintf(out, MAX_PATH * 2 - 1, L"%ls\\%ls.dpapi", dir_out, wslot);
  out[MAX_PATH * 2 - 1] = 0;
  return 1;
}

static int secret_dpapi_read(const wchar_t *path, uint8_t **out_buf, size_t *out_len) {
  *out_buf = NULL;
  *out_len = 0;
  HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (f == INVALID_HANDLE_VALUE) return 0;
  LARGE_INTEGER sz = {0};
  if (!GetFileSizeEx(f, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 65536) {
    CloseHandle(f);
    return 0;
  }
  uint8_t *enc = (uint8_t *)malloc((size_t)sz.QuadPart);
  if (!enc) {
    CloseHandle(f);
    return 0;
  }
  DWORD got = 0;
  BOOL rok = ReadFile(f, enc, (DWORD)sz.QuadPart, &got, NULL);
  CloseHandle(f);
  if (!rok || got != (DWORD)sz.QuadPart) {
    free(enc);
    return 0;
  }
  DATA_BLOB in_b = {got, enc};
  DATA_BLOB out_b = {0, NULL};
  BOOL dok = CryptUnprotectData(&in_b, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out_b);
  free(enc);
  if (!dok || !out_b.pbData) return 0;
  uint8_t *copy = (uint8_t *)malloc(out_b.cbData ? out_b.cbData : 1);
  if (copy && out_b.cbData) memcpy(copy, out_b.pbData, out_b.cbData);
  SecureZeroMemory(out_b.pbData, out_b.cbData);
  LocalFree(out_b.pbData);
  if (!copy) return 0;
  *out_buf = copy;
  *out_len = out_b.cbData;
  return 1;
}

int32_t ps_secret_set(const uint8_t *slot, int64_t slot_len, const uint8_t *val, int64_t val_len) {
  char name[65];
  if (!valid_secret_slot(slot, slot_len, name)) return 0;
  if (val_len < 0 || val_len > 32768) return 0;
  if (ps_test_run()) {
    if (test_secret_disabled()) return 0;
    int empty = -1;
    for (int i = 0; i < 32; i++) {
      if (test_secrets[i].slot[0] && strcmp(test_secrets[i].slot, name) == 0) {
        free(test_secrets[i].val);
        test_secrets[i].val = NULL;
        test_secrets[i].len = 0;
        if (val_len == 0) {
          test_secrets[i].slot[0] = 0;
          return 1;
        }
        test_secrets[i].val = (uint8_t *)malloc((size_t)val_len);
        if (!test_secrets[i].val) return 0;
        memcpy(test_secrets[i].val, val, (size_t)val_len);
        test_secrets[i].len = (size_t)val_len;
        return 1;
      }
      if (empty < 0 && !test_secrets[i].slot[0]) empty = i;
    }
    if (val_len == 0) return 1;
    if (empty < 0) return 0;
    strcpy(test_secrets[empty].slot, name);
    test_secrets[empty].val = (uint8_t *)malloc((size_t)val_len);
    if (!test_secrets[empty].val) {
      test_secrets[empty].slot[0] = 0;
      return 0;
    }
    memcpy(test_secrets[empty].val, val, (size_t)val_len);
    test_secrets[empty].len = (size_t)val_len;
    return 1;
  }
  wchar_t path[MAX_PATH * 2], sdir[MAX_PATH * 2], tmp[MAX_PATH * 2];
  if (!secret_file_path(name, path, sdir)) return 0;
  if (val_len == 0) {
    if (DeleteFileW(path)) return 1;
    DWORD err = GetLastError();
    return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? 1 : 0;
  }
  CreateDirectoryW(sdir, NULL);
  DATA_BLOB in_b = {(DWORD)val_len, (BYTE *)val};
  DATA_BLOB out_b = {0, NULL};
  if (!CryptProtectData(&in_b, L"PinShot", NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out_b)) return 0;
  _snwprintf(tmp, MAX_PATH * 2 - 1, L"%ls.tmp.%lu", path, (unsigned long)GetCurrentProcessId());
  tmp[MAX_PATH * 2 - 1] = 0;
  HANDLE f = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  DWORD put = 0;
  BOOL wok = (f != INVALID_HANDLE_VALUE) && WriteFile(f, out_b.pbData, out_b.cbData, &put, NULL) && put == out_b.cbData;
  if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
  LocalFree(out_b.pbData);
  if (!wok || !MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileW(tmp);
    return 0;
  }
  uint8_t *check = NULL;
  size_t check_len = 0;
  int verified = secret_dpapi_read(path, &check, &check_len) && check_len == (size_t)val_len &&
                 memcmp(check, val, (size_t)val_len) == 0;
  if (check) {
    SecureZeroMemory(check, check_len);
    free(check);
  }
  if (!verified) {
    DeleteFileW(path);
    return 0;
  }
  return 1;
}

uint8_t *ps_secret_get(const uint8_t *slot, int64_t slot_len) {
  char name[65];
  if (!valid_secret_slot(slot, slot_len, name)) return ps_buf_empty();
  if (ps_test_run()) {
    if (test_secret_disabled()) return ps_buf_empty();
    for (int i = 0; i < 32; i++) {
      if (test_secrets[i].slot[0] && strcmp(test_secrets[i].slot, name) == 0) {
        return ps_bytes(test_secrets[i].val, test_secrets[i].len);
      }
    }
    return ps_buf_empty();
  }
  wchar_t path[MAX_PATH * 2], sdir[MAX_PATH * 2];
  if (!secret_file_path(name, path, sdir)) return ps_buf_empty();
  uint8_t *plain = NULL;
  size_t len = 0;
  if (!secret_dpapi_read(path, &plain, &len)) return ps_buf_empty();
  uint8_t *res = ps_bytes(plain, len);
  SecureZeroMemory(plain, len);
  free(plain);
  return res;
}

uint8_t *ps_wallpaper(void) {
  wchar_t path[MAX_PATH * 2] = {0};
  if (!SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH * 2, path, 0) || !path[0] ||
      GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES)
    return ps_buf_empty();
  return ps_utf8_bytes(path);
}

uint8_t *ps_pictures_dir(void) {
  wchar_t *p = NULL;
  wchar_t dir[MAX_PATH * 2] = {0};
  if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Pictures, 0, NULL, &p))) {
    _snwprintf(dir, MAX_PATH * 2 - 1, L"%ls\\PinShot", p);
    CoTaskMemFree(p);
  }
  return ps_utf8_bytes(dir);
}

int32_t ps_rect_shown(int32_t x, int32_t y, int32_t w, int32_t h) {
  RECT r = {x, y, x + w, y + h};
  if (w <= 0 || h <= 0) return 0;
  HMONITOR m = MonitorFromRect(&r, MONITOR_DEFAULTTONULL);
  if (!m) return 0;
  MONITORINFO mi = {sizeof mi};
  if (!GetMonitorInfoW(m, &mi)) return 0;
  RECT in;
  // (enough of it on a screen to take hold of: a quarter of its width and its top 24 pixels)
  if (!IntersectRect(&in, &r, &mi.rcWork)) return 0;
  return (in.right - in.left) * 4 >= w && in.top <= y + 24 && in.bottom - in.top >= (h < 24 ? h : 24);
}

uint8_t *ps_save_dialog(int32_t wid, const uint8_t *dir, int64_t dir_len, const uint8_t *name, int64_t name_len) {
  IFileSaveDialog *d = NULL;
  uint8_t *out = NULL;
  if (FAILED(CoCreateInstance(&CLSID_FileSaveDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileSaveDialog, (void **)&d)))
    return ps_buf_empty();
  COMDLG_FILTERSPEC types[] = {{L"PNG (*.png)", L"*.png"}, {L"JPEG (*.jpg)", L"*.jpg;*.jpeg"}};
  IFileSaveDialog_SetFileTypes(d, 2, types);
  char *ns = ps_cstr_copy(name, name_len);
  size_t nl = ns ? strlen(ns) : 0;
  int is_jpg = nl >= 4 && _stricmp(ns + nl - 4, ".jpg") == 0;
  IFileSaveDialog_SetFileTypeIndex(d, is_jpg ? 2 : 1);
  IFileSaveDialog_SetDefaultExtension(d, is_jpg ? L"jpg" : L"png");
  wchar_t *wn = ps_wide(ns ? ns : "");
  free(ns);
  IFileSaveDialog_SetFileName(d, wn);
  free(wn);
  wchar_t *wd = ps_wide_slice(dir, dir_len);
  CreateDirectoryW(wd, NULL);
  IShellItem *folder = NULL;
  if (SUCCEEDED(SHCreateItemFromParsingName(wd, NULL, &IID_IShellItem, (void **)&folder))) {
    IFileSaveDialog_SetFolder(d, folder);
    IShellItem_Release(folder);
  }
  free(wd);
  HWND owner = wid >= 0 ? own_window(wid) : NULL;
  if (SUCCEEDED(IFileSaveDialog_Show(d, owner))) {
    IShellItem *item = NULL;
    if (SUCCEEDED(IFileSaveDialog_GetResult(d, &item))) {
      wchar_t *p = NULL;
      if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &p))) {
        out = ps_utf8_bytes(p);
        CoTaskMemFree(p);
      }
      IShellItem_Release(item);
    }
  }
  IFileSaveDialog_Release(d);
  return out ? out : ps_buf_empty();
}

uint8_t *ps_pick_folder(int32_t wid, const uint8_t *dir, int64_t dir_len) {
  IFileOpenDialog *d = NULL;
  uint8_t *out = NULL;
  if (FAILED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&d)))
    return ps_buf_empty();
  DWORD opts = 0;
  if (SUCCEEDED(IFileOpenDialog_GetOptions(d, &opts)))
    IFileOpenDialog_SetOptions(d, opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
  wchar_t *wd = ps_wide_slice(dir, dir_len);
  CreateDirectoryW(wd, NULL);
  IShellItem *folder = NULL;
  if (SUCCEEDED(SHCreateItemFromParsingName(wd, NULL, &IID_IShellItem, (void **)&folder))) {
    IFileOpenDialog_SetFolder(d, folder);
    IShellItem_Release(folder);
  }
  free(wd);
  HWND owner = wid >= 0 ? own_window(wid) : NULL;
  if (SUCCEEDED(IFileOpenDialog_Show(d, owner))) {
    IShellItem *item = NULL;
    if (SUCCEEDED(IFileOpenDialog_GetResult(d, &item))) {
      wchar_t *p = NULL;
      if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &p))) {
        out = ps_utf8_bytes(p);
        CoTaskMemFree(p);
      }
      IShellItem_Release(item);
    }
  }
  IFileOpenDialog_Release(d);
  return out ? out : ps_buf_empty();
}

// A folder opened in Explorer, made first when it is not there (a file is shown with hostapi::reveal_file).
void ps_open_folder(const uint8_t *path, int64_t path_len) {
  wchar_t *w = ps_wide_slice(path, path_len);
  if (!w || !w[0]) {
    free(w);
    return;
  }
  for (wchar_t *c = w; *c; c++)
    if (*c == L'/') *c = L'\\';
  SHCreateDirectoryExW(NULL, w, NULL);
  ShellExecuteW(NULL, L"open", w, NULL, NULL, SW_SHOWNORMAL);
  free(w);
}

static HANDLE log_file = INVALID_HANDLE_VALUE;

void ps_log(const uint8_t *line, int64_t line_len) {
  static wchar_t path[MAX_PATH * 2];
  if (!path[0]) {
    const wchar_t *dir = data_dir();
    if (!*dir) return;
    _snwprintf(path, MAX_PATH * 2 - 1, L"%ls\\pinshot.log", dir);
  }
  static LONGLONG size = -1;
  if (log_file != INVALID_HANDLE_VALUE && size > 1024 * 1024) {
    CloseHandle(log_file);
    log_file = INVALID_HANDLE_VALUE;
    DeleteFileW(path);
  }
  if (log_file == INVALID_HANDLE_VALUE) {
    log_file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS, 0,
                    NULL);
    if (log_file == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz;
    size = GetFileSizeEx(log_file, &sz) ? sz.QuadPart : 0;
    if (size > 1024 * 1024) {
      CloseHandle(log_file);
      log_file = INVALID_HANDLE_VALUE;
      DeleteFileW(path);
      log_file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS,
                      0, NULL);
      if (log_file == INVALID_HANDLE_VALUE) return;
      size = 0;
    }
  }
  SYSTEMTIME t;
  GetLocalTime(&t);
  size_t ll = ps_slice_cstr_len(line, line_len);
  char stack[512];
  char *buf = ll + 64 <= sizeof stack ? stack : (char *)malloc(ll + 64);
  if (!buf) return;
  int n = snprintf(buf, 48, "%02d-%02d %02d:%02d:%02d.%03d ", t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
                   t.wMilliseconds);
  if (ll > 0) memcpy(buf + n, line, ll);
  memcpy(buf + n + ll, "\r\n", 2);
  DWORD put = 0;
  WriteFile(log_file, buf, (DWORD)(n + ll + 2), &put, NULL);
  size += put;
  if (buf != stack) free(buf);
}

uint8_t *ps_stamp(void) {
  SYSTEMTIME t;
  GetLocalTime(&t);
  char s[32];
  snprintf(s, sizeof s, "%04d%02d%02d-%02d%02d%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
  return ps_text(s);
}

#define RUN_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"

void ps_wgc_wake(void) {
  if (tray_hwnd) PostMessageW(tray_hwnd, WM_DISPLAYCHANGE, 0, 0);
}

int ps_packaged(void);
int ps_startup_on(void);
int ps_startup_set(int on);

int32_t ps_autostart(void) {
  if (ps_test_run()) return 0;
  if (ps_packaged()) return ps_startup_on();
  HKEY k;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_READ, &k) != ERROR_SUCCESS) return 0;
  DWORD type = 0, size = 0;
  LONG r = RegQueryValueExW(k, L"PinShot", NULL, &type, NULL, &size);
  RegCloseKey(k);
  return r == ERROR_SUCCESS && size > 0;
}

int32_t ps_set_autostart(int32_t on) {
  if (ps_test_run()) return 0;
  if (ps_packaged()) return ps_startup_set(on);
  HKEY k;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return 0;
  LONG r;
  if (on) {
    wchar_t exe[MAX_PATH], v[MAX_PATH + 4];
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    _snwprintf(v, MAX_PATH + 3, L"\"%ls\"", exe);
    v[MAX_PATH + 3] = 0;
    r = RegSetValueExW(k, L"PinShot", 0, REG_SZ, (const BYTE *)v, (DWORD)((wcslen(v) + 1) * sizeof(wchar_t)));
  } else {
    r = RegDeleteValueW(k, L"PinShot");
    if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS;
  }
  RegCloseKey(k);
  return r == ERROR_SUCCESS;
}

uint8_t *ps_args(void) {
  int argc = 0;
  LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!argv) return ps_buf_empty();
  size_t total = 0;
  for (int i = 1; i < argc; i++) total += wcslen(argv[i]) * 3 + 1;
  char *out = (char *)malloc(total + 1);
  size_t len = 0;
  for (int i = 1; i < argc; i++) {
    int n = WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, out + len, (int)(total + 1 - len), NULL, NULL);
    if (n > 0) len += (size_t)n - 1;
    out[len++] = '\n';
  }
  LocalFree(argv);
  uint8_t *b = ps_bytes(out, len);
  free(out);
  return b;
}

uint8_t *ps_popup_menu(int32_t wid, const uint8_t *lines, int64_t lines_len) {
  HWND owner = own_window(wid);
  if (!owner) owner = tray_hwnd;
  HMENU m = CreatePopupMenu();
  char keys[32][32];
  int n = 0;
  int len = (lines && lines_len > 0 && lines_len <= 0x7FFFFFFF) ? (int)lines_len : 0;
  const char *s = (const char *)lines;
  int at = 0;
  while (at < len && n < 32) {
    int end = at;
    while (end < len && s[end] != '\n') end++;
    char line[512] = {0};
    int ll = end - at < 511 ? end - at : 511;
    memcpy(line, s + at, (size_t)ll);
    at = end + 1;
    if (!strcmp(line, "-")) {
      AppendMenuW(m, MF_SEPARATOR, 0, NULL);
      continue;
    }
    char *t1 = strchr(line, '\t');
    if (!t1) continue;
    *t1 = 0;
    char *t2 = strchr(t1 + 1, '\t');
    const char *flags = "";
    if (t2) {
      *t2 = 0;
      flags = t2 + 1;
    }
    lstrcpynA(keys[n], line, 32);
    wchar_t *w = ps_wide(t1 + 1);
    UINT f = MF_STRING;
    if (strchr(flags, 'c')) f |= MF_CHECKED;
    if (strchr(flags, 'g')) f |= MF_GRAYED;
    AppendMenuW(m, f, (UINT_PTR)(n + 1), w);
    free(w);
    n++;
  }
  POINT p;
  GetCursorPos(&p);
  SetForegroundWindow(owner);
  int chose = (int)TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, p.x, p.y, owner, NULL);
  PostMessageW(owner, WM_NULL, 0, 0);
  DestroyMenu(m);
  if (chose > 0 && chose <= n) return ps_text(keys[chose - 1]);
  return ps_buf_empty();
}

#pragma pack(push, 1)
typedef struct {
  uint16_t type;
  uint32_t size;
  uint32_t reserved;
  uint32_t offset;
} BmpFileHead;
#pragma pack(pop)

uint8_t *ps_clipboard_image(void) {
  uint8_t *out = NULL;
  if (!OpenClipboard(tray_hwnd)) return ps_buf_empty();
  UINT png = RegisterClipboardFormatW(L"PNG");
  HANDLE h = GetClipboardData(png);
  if (h) {
    void *p = GlobalLock(h);
    if (p) {
      out = ps_bytes(p, GlobalSize(h));
      GlobalUnlock(h);
    }
  } else if ((h = GetClipboardData(CF_DIB)) != NULL) {
    BITMAPINFOHEADER *bi = (BITMAPINFOHEADER *)GlobalLock(h);
    if (bi) {
      size_t n = GlobalSize(h);
      if (n >= sizeof(BITMAPINFOHEADER) && bi->biSize >= sizeof(BITMAPINFOHEADER) && bi->biSize <= n &&
          n <= 0x7FFFFFFFu - sizeof(BmpFileHead) && bi->biClrUsed <= 256 && bi->biBitCount <= 64) {
        size_t colors = bi->biClrUsed ? bi->biClrUsed : (bi->biBitCount <= 8 ? (size_t)1 << bi->biBitCount : 0);
        size_t masks = (bi->biCompression == BI_BITFIELDS && bi->biSize == sizeof(BITMAPINFOHEADER)) ? 12 : 0;
        size_t off = sizeof(BmpFileHead) + bi->biSize + masks + colors * 4;
        if (off <= sizeof(BmpFileHead) + n) {
          out = ps_buf_alloc(sizeof(BmpFileHead) + n);
          if (out) {
            BmpFileHead fh = {0x4D42, (uint32_t)(sizeof(BmpFileHead) + n), 0, (uint32_t)off};
            memcpy(out, &fh, sizeof fh);
            memcpy(out + sizeof fh, bi, n);
          }
        }
      }
      GlobalUnlock(h);
    }
  }
  CloseClipboard();
  return out ? out : ps_buf_empty();
}

void ps_run_handover(void) {
  warm_worker_shutdown();
  win_worker_shutdown();
  warm_helper_stop();
  tray_gone();
  tray_on = 0;
  for (int i = 1; i < HK_MOST; i++)
    if (hk_on[i]) {
      UnregisterHotKey(tray_hwnd, i);
      hk_on[i] = 0;
    }
  if (one_run) {
    ReleaseMutex(one_run);
    CloseHandle(one_run);
    one_run = NULL;
  }
  if (power_note) UnregisterPowerSettingNotification(power_note);
  power_note = NULL;
  if (wts_note && tray_hwnd) WTSUnRegisterSessionNotification(tray_hwnd);
  wts_note = 0;
  if (tray_hwnd) {
    DestroyWindow(tray_hwnd);
    tray_hwnd = NULL;
  }
}

void ps_rec_quit(void);
void ps_long_end(void);
void ps_quit(void) {
  warm_worker_shutdown();
  win_worker_shutdown();
  warm_helper_stop();
  tray_gone();
  ps_rec_quit();
  ps_long_end();
  if (log_file != INVALID_HANDLE_VALUE) FlushFileBuffers(log_file);
  fflush(NULL);
  TerminateProcess(GetCurrentProcess(), 0);
  ExitProcess(0);
}

void ps_shutter_prepare(int32_t on) { (void)on; }

void ps_shutter(void) {
  PlaySoundW(L"SHUTTER", GetModuleHandleW(NULL), SND_RESOURCE | SND_ASYNC | SND_NODEFAULT);
}


static inline float rf_clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static inline float rf_aa(float d, float r, float feather) {
  float t = rf_clampf((r + feather - d) / (2.0f * feather), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

static inline float ps_smooth_a(float t) {
  return 1.0000098f +
         t * (-0.00106380035f +
              t * (0.0390446602f +
                   t * (1.21491043f +
                        t * (-1.49650831f +
                             t * (1.90947795f + t * (-2.77580972f + t * (2.11536546f + t * -0.591224537f)))))));
}

static inline float ps_smooth_b(float t) {
  return 1.00001404f +
         t * (-0.00136262193f +
              t * (0.039570688f +
                   t * (0.648050719f +
                        t * (-0.725922772f +
                             t * (0.327888394f + t * (-0.914717465f + t * (1.13728689f + t * -0.403984265f)))))));
}

void ps_update_region_frame(HWND hwnd, int rx, int ry, int rw, int rh, COLORREF color, int dashed, int handles) {
  if (!hwnd || rw <= 0 || rh <= 0) return;
  UINT dpi = GetDpiForWindow(hwnd);
  if (dpi < 96) dpi = 96;
  float s = (float)dpi / 96.0f;
  int pad = (int)roundf((handles ? 12.0f : 10.0f) * s);
  if (pad < 8) pad = 8;

  RECT rc = {rx, ry, rx + rw, ry + rh};
  MONITORINFO mi = {sizeof mi};
  int have_mon = 0;
  HMONITOR mon = MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
  if (mon && GetMonitorInfoW(mon, &mi)) have_mon = 1;

  int wx = rx - pad, wy = ry - pad;
  int fw = rw + pad * 2, fh = rh + pad * 2;

  float outset = 2.0f * s;
  float fx0 = (float)rx - outset;
  float fy0 = (float)ry - outset;
  float fx1 = (float)(rx + rw) + outset;
  float fy1 = (float)(ry + rh) + outset;
  if (have_mon) {
    float inset = 2.0f * s;
    if (fx0 < (float)mi.rcMonitor.left + inset) fx0 = (float)mi.rcMonitor.left + inset;
    if (fy0 < (float)mi.rcMonitor.top + inset) fy0 = (float)mi.rcMonitor.top + inset;
    if (fx1 > (float)mi.rcMonitor.right - inset) fx1 = (float)mi.rcMonitor.right - inset;
    if (fy1 > (float)mi.rcMonitor.bottom - inset) fy1 = (float)mi.rcMonitor.bottom - inset;
  }
  float lx0 = fx0 - (float)wx, ly0 = fy0 - (float)wy;
  float lx1 = fx1 - (float)wx, ly1 = fy1 - (float)wy;
  float cx = (lx0 + lx1) * 0.5f, cy = (ly0 + ly1) * 0.5f;
  float hx = fmaxf(4.0f, (lx1 - lx0) * 0.5f);
  float hy = fmaxf(4.0f, (ly1 - ly0) * 0.5f);
  float room = fminf(hx, hy);
  float rad = fminf(6.0f * s, room * 0.35f);
  float rr = fminf(rad * 1.25f, room);
  float blen = fminf(fminf((float)rw, (float)rh) * 0.16f, 16.0f * s);
  blen = fmaxf(blen, rr + 3.0f * s);
  blen = fminf(blen, room * 0.45f);
  int show_ph = handles && (float)rw >= 54.0f * s;
  int show_pv = handles && (float)rh >= 54.0f * s;
  float plen = 7.0f * s;
  float pthk = 1.75f * s;

  float cr = (float)GetRValue(color) / 255.0f;
  float cg = (float)GetGValue(color) / 255.0f;
  float cb = (float)GetBValue(color) / 255.0f;
  float hr = fminf(1.0f, cr + 0.28f);
  float hg = fminf(1.0f, cg + 0.28f);
  float hb = fminf(1.0f, cb + 0.28f);

  BITMAPINFO bi;
  memset(&bi, 0, sizeof bi);
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = fw;
  bi.bmiHeader.biHeight = -fh;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;

  HDC scr = GetDC(NULL);
  HDC mem = CreateCompatibleDC(scr);
  void *bits = NULL;
  HBITMAP bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
  if (!bmp || !bits) {
    if (bmp) DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(NULL, scr);
    return;
  }
  HGDIOBJ old = SelectObject(mem, bmp);
  uint32_t *pix = (uint32_t *)bits;

  float sigma = 3.0f * s;
  float inv2s2 = 1.0f / (2.0f * sigma * sigma);
  float half_w = handles ? (0.95f * s) : (1.1f * s);
  float brk_hw = 1.65f * s;
  float hit_reach = 10.0f * s;
  float dash_per = 13.0f * s;
  float dash_len = 7.0f * s;

  float inner_pad = handles ? (hit_reach + 2.0f * s) : (brk_hw + 3.0f * s);
  int band_l = (int)ceilf(lx0 + inner_pad);
  int band_t = (int)ceilf(ly0 + inner_pad);
  int band_r = (int)floorf(lx1 - inner_pad);
  int band_b = (int)floorf(ly1 - inner_pad);
  if (band_l < 0) band_l = 0;
  if (band_t < 0) band_t = 0;
  if (band_r > fw) band_r = fw;
  if (band_b > fh) band_b = fh;

  for (int py = 0; py < fh; py++) {
    int in_y = (py >= band_t && py < band_b);
    float ay = fabsf((float)py + 0.5f - cy);
    uint32_t *row = pix + (size_t)py * (size_t)fw;
    for (int px = 0; px < fw; px++) {
      if (in_y && px == band_l && band_r > band_l) {
        if (handles) {
          for (int k = band_l; k < band_r; k++) row[k] = 0x01000000u;
        }
        px = band_r - 1;
        continue;
      }
      float ax = fabsf((float)px + 0.5f - cx);
      float qx = ax - (hx - rr);
      float qy = ay - (hy - rr);
      float ox = qx > 0.0f ? qx : 0.0f;
      float oy = qy > 0.0f ? qy : 0.0f;
      float sd;
      if (ox > 0.0f && oy > 0.0f) {
        float hi = ox > oy ? ox : oy;
        float lo = ox > oy ? oy : ox;
        float t = lo / hi;
        sd = hi * ps_smooth_a(t) - rr * ps_smooth_b(t);
      } else {
        float mq = qx > qy ? qx : qy;
        sd = sqrtf(ox * ox + oy * oy) + (mq < 0.0f ? mq : 0.0f) - rr;
      }
      float d = fabsf(sd);

      float d_brk = 1e6f;
      float d_pill = 1e6f;
      if (handles) {
        if (ax >= hx - blen && ay >= hy - blen) {
          d_brk = d;
        } else if (ax < hx - blen && ay >= hy - blen) {
          float ex = ax - (hx - blen);
          float ey = ay - hy;
          d_brk = sqrtf(ex * ex + ey * ey);
        } else if (ay < hy - blen && ax >= hx - blen) {
          float ex = ax - hx;
          float ey = ay - (hy - blen);
          d_brk = sqrtf(ex * ex + ey * ey);
        }
        if (show_ph) {
          float pex = fmaxf(0.0f, ax - (plen - pthk));
          float pey = ay - hy;
          float dh = sqrtf(pex * pex + pey * pey);
          if (dh < d_pill) d_pill = dh;
        }
        if (show_pv) {
          float pex = ax - hx;
          float pey = fmaxf(0.0f, ay - (plen - pthk));
          float dv = sqrtf(pex * pex + pey * pey);
          if (dv < d_pill) d_pill = dv;
        }
      }

      float out_r = 0.0f, out_g = 0.0f, out_b = 0.0f, out_a = 0.0f;
      if (sd >= -0.8f * s && d < 3.2f * sigma) {
        float ga = 0.28f * expf(-(d * d) * inv2s2);
        out_r = cr;
        out_g = cg;
        out_b = cb;
        out_a = ga;
      }

      float da = 0.32f * rf_aa(d, half_w + 1.35f * s, 0.7f);
      if (handles) {
        float da2 = 0.42f * rf_aa(d_brk, brk_hw + 1.35f * s, 0.7f);
        float da3 = 0.44f * rf_aa(d_pill, pthk + 1.3f * s, 0.7f);
        if (da2 > da) da = da2;
        if (da3 > da) da = da3;
      }
      if (da > 0.001f) {
        float na = da + out_a * (1.0f - da);
        if (na > 0.0001f) {
          float keep = out_a * (1.0f - da) / na;
          out_r *= keep;
          out_g *= keep;
          out_b *= keep;
        }
        out_a = na;
      }

      float sa = 0.90f * rf_aa(d, half_w, 0.65f);
      if (dashed && sa > 0.001f) {
        float coord = (qx < qy) ? ax : ay;
        float ph = fmodf(coord, dash_per);
        sa *= rf_aa(fabsf(ph - dash_len * 0.5f), dash_len * 0.5f, 0.7f);
      }
      if (sa > 0.001f) {
        float na = sa + out_a * (1.0f - sa);
        if (na > 0.0001f) {
          float inv = 1.0f / na;
          out_r = (cr * sa + out_r * out_a * (1.0f - sa)) * inv;
          out_g = (cg * sa + out_g * out_a * (1.0f - sa)) * inv;
          out_b = (cb * sa + out_b * out_a * (1.0f - sa)) * inv;
        }
        out_a = na;
      }

      if (handles) {
        float ba = rf_aa(d_brk, brk_hw, 0.65f);
        if (ba > 0.001f) {
          float na = ba + out_a * (1.0f - ba);
          if (na > 0.0001f) {
            float inv = 1.0f / na;
            out_r = (hr * ba + out_r * out_a * (1.0f - ba)) * inv;
            out_g = (hg * ba + out_g * out_a * (1.0f - ba)) * inv;
            out_b = (hb * ba + out_b * out_a * (1.0f - ba)) * inv;
          }
          out_a = na;
        }
        float pa = rf_aa(d_pill, pthk, 0.65f);
        if (pa > 0.001f) {
          float na = pa + out_a * (1.0f - pa);
          if (na > 0.0001f) {
            float inv = 1.0f / na;
            out_r = (1.0f * pa + out_r * out_a * (1.0f - pa)) * inv;
            out_g = (1.0f * pa + out_g * out_a * (1.0f - pa)) * inv;
            out_b = (1.0f * pa + out_b * out_a * (1.0f - pa)) * inv;
          }
          out_a = na;
        }
      }

      if (out_a > 0.001f) {
        uint32_t a8 = (uint32_t)(out_a * 255.0f + 0.5f);
        uint32_t r8 = (uint32_t)(out_r * out_a * 255.0f + 0.5f);
        uint32_t g8 = (uint32_t)(out_g * out_a * 255.0f + 0.5f);
        uint32_t b8 = (uint32_t)(out_b * out_a * 255.0f + 0.5f);
        if (a8 > 255) a8 = 255;
        if (r8 > a8) r8 = a8;
        if (g8 > a8) g8 = a8;
        if (b8 > a8) b8 = a8;
        row[px] = (a8 << 24) | (r8 << 16) | (g8 << 8) | b8;
      } else if (handles && (sd <= hit_reach || d_brk <= hit_reach || d_pill <= hit_reach)) {
        row[px] = 0x01000000u;
      }
    }
  }

  POINT ptDst = {wx, wy};
  SIZE sz = {fw, fh};
  POINT ptSrc = {0, 0};
  BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
  UpdateLayeredWindow(hwnd, scr, &ptDst, &sz, mem, &ptSrc, 0, &bf, ULW_ALPHA);

  SelectObject(mem, old);
  DeleteObject(bmp);
  DeleteDC(mem);
  ReleaseDC(NULL, scr);
}
