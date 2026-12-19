#import <Cocoa/Cocoa.h>
#import "ps_buf.h"
#import "rec_math.h"

NSWindow *mb_app_window_of(int wid);
void mb_app_window_clear(int wid);
void ps_post(NSDictionary *event);
uint8_t *ps_data(NSData *data);
uint8_t *ps_string(NSString *string);
int64_t pion_clock_monotonic_us(void);
static inline double ps_now_ms(void) { return (double)pion_clock_monotonic_us() / 1000.0; }
static inline NSString *ps_nsstr(const uint8_t *p, int64_t len) {
  size_t n = ps_slice_cstr_len(p, len);
  if (n == 0) return @"";
  return [[NSString alloc] initWithBytes:p length:n encoding:NSUTF8StringEncoding] ?: @"";
}
NSURL *ps_app_data(void);
NSScreen *ps_capture_screen(void);
NSScreen *ps_mouse_screen(void);
CGDirectDisplayID ps_display_id(NSScreen *screen);
NSScreen *ps_screen_at_pixel(NSPoint p);
NSRect ps_screen_pixels(NSScreen *screen, NSRect frame);
NSRect ps_screen_points(NSScreen *screen, NSRect pixels);
void ps_capture_ask(void);
BOOL ps_is_pin_window_number(NSInteger num);
BOOL ps_is_own_selectable_window_number(NSInteger num);
BOOL ps_window_hit_solid(int wid, NSPoint screenPt);
void ps_hit_inset_sync_now(void);
void ps_rec_bar_level(NSWindow *bar);
