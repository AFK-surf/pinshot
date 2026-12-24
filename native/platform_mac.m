#include "test_mode.h"
#import "mac_platform.h"
#import <AVFoundation/AVFoundation.h>
#import <Carbon/Carbon.h>
#import <Security/Security.h>
#import <ServiceManagement/ServiceManagement.h>
#import <sys/file.h>
#import <mach/mach.h>

extern void mb_post(const char *, const char *, size_t, const uint8_t *, size_t);
static NSStatusItem *statusItem;
static BOOL trayVisible = YES;
static NSString *trayMenuSpec;
static NSMutableDictionary<NSNumber *, NSValue *> *hitInsets;
static NSMutableSet<NSNumber *> *hitHeldWids;
static NSMutableSet<NSNumber *> *cloakedWids;
static NSTimer *hitInsetTimer;
static NSString *commandName(void) {
  return ps_test_run() ? @"org.motion-space.pinshot.test.command" : @"org.motion-space.pinshot.command";
}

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

uint8_t *ps_data(NSData *data) {
  if (!data || !data.length)
    return ps_buf_empty();
  return ps_buf_from_bytes(data.bytes, data.length);
}
uint8_t *ps_string(NSString *s) { return ps_data([s dataUsingEncoding:NSUTF8StringEncoding]); }
void ps_post(NSDictionary *event) {
  NSData *data = [NSJSONSerialization dataWithJSONObject:event options:0 error:nil];
  mb_post("ps", data.bytes, data.length, NULL, 0);
}
static NSURL *directory(NSSearchPathDirectory kind) {
  NSURL *base = [NSFileManager.defaultManager URLsForDirectory:kind inDomains:NSUserDomainMask].firstObject;
  return [base URLByAppendingPathComponent:@"PinShot" isDirectory:YES];
}
static NSURL *appData(void) {
  NSURL *dir = directory(NSApplicationSupportDirectory);
  if (ps_test_run()) {
    NSString *suffix = NSProcessInfo.processInfo.environment[@"PINSHOT_TEST_ID"] ?: @"";
    dir = [dir.URLByDeletingLastPathComponent URLByAppendingPathComponent:
        [@"PinShot-test" stringByAppendingString:[suffix stringByReplacingOccurrencesOfString:@"/" withString:@"_"]]];
  }
  [NSFileManager.defaultManager createDirectoryAtURL:dir
                         withIntermediateDirectories:YES
                                          attributes:nil
                                               error:nil];
  return dir;
}

static void ps_reopen(void);

@interface PSMenuActions : NSObject
@property(copy) NSString *chosen;
@end
@implementation PSMenuActions
- (void)item:(NSMenuItem *)sender {
  self.chosen = sender.representedObject;
}
- (void)command:(NSNotification *)note {
  if ([note.object isEqual:@"reopen"])
    ps_reopen();
  else if ([note.object isEqual:@"capture"])
    ps_capture_ask();
  else if ([note.object isEqual:@"settings"] || [note.object isEqual:@"quit"])
    ps_post(@{@"do" : @"menu", @"item" : note.object});
}
- (void)tray:(NSMenuItem *)sender {
  ps_post(@{@"do" : @"menu", @"item" : sender.representedObject});
}
- (void)click:(id)sender {
  if (NSApp.currentEvent.type == NSEventTypeRightMouseUp ||
      (NSApp.currentEvent.modifierFlags & NSEventModifierFlagControl)) {
    NSMenu *menu = [sender menu];
    [menu popUpMenuPositioningItem:nil atLocation:NSMakePoint(0, 0) inView:sender];
  } else
    ps_capture_ask();
}
@end
static PSMenuActions *actions;
static NSMenu *makeMenu(NSString *spec, BOOL tray) {
  NSMenu *menu = [NSMenu new];
  menu.autoenablesItems = NO;
  for (NSString *line in [spec componentsSeparatedByString:@"\n"]) {
    if ([line isEqual:@"-"]) {
      [menu addItem:NSMenuItem.separatorItem];
      continue;
    }
    NSArray<NSString *> *fields = [line componentsSeparatedByString:@"\t"];
    if (fields.count < 2)
      continue;
    NSString *title = [fields[1] stringByReplacingOccurrencesOfString:@"\b" withString:@"    "];
    NSMenuItem *item = [menu addItemWithTitle:title
                                       action:tray ? @selector(tray:) : @selector(item:)
                                keyEquivalent:@""];
    item.target = actions;
    item.representedObject = fields[0];
    if (fields.count > 2) {
      item.state = [fields[2] isEqual:@"c"] ? NSControlStateValueOn : NSControlStateValueOff;
      item.enabled = ![fields[2] isEqual:@"g"];
    }
  }
  return menu;
}
extern void mb_app_set_reopen(void (*fn)(void));
static void ps_reopen(void) {
  if (!trayVisible)
    ps_post(@{@"do" : @"menu", @"item" : @"settings"});
  else
    ps_capture_ask();
}

static void ensureStatusItem(void) {
  if (ps_test_run() || statusItem != nil)
    return;
  statusItem = [NSStatusBar.systemStatusBar statusItemWithLength:NSSquareStatusItemLength];
  statusItem.button.image = [NSImage imageWithSystemSymbolName:@"camera.viewfinder"
                                      accessibilityDescription:@"PinShot"];
  statusItem.button.toolTip = @"PinShot";
  statusItem.button.target = actions;
  statusItem.button.action = @selector(click:);
  [statusItem.button sendActionOn:NSEventMaskLeftMouseUp | NSEventMaskRightMouseUp];
  if (trayMenuSpec)
    statusItem.button.menu = makeMenu(trayMenuSpec, YES);
}

int ps_start(int again) {
  mb_app_set_reopen(ps_reopen);
  [NSApplication sharedApplication];
  actions = [PSMenuActions new];
  NSURL *lock = [appData() URLByAppendingPathComponent:@"session.lock"];
  int fd = open(lock.fileSystemRepresentation, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0)
    return 0;
  NSDistributedNotificationCenter *center = NSDistributedNotificationCenter.defaultCenter;
  if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
    close(fd);
    if (again != 3) {
      [center postNotificationName:commandName()
                            object:again == 2   ? @"quit"
                                   : again == 1 ? @"settings"
                                                : @"reopen"
                          userInfo:nil
                deliverImmediately:YES];
    }
    return 0;
  }
  if (again == 2) {
    close(fd);
    return 0;
  }
  [center addObserver:actions
                selector:@selector(command:)
                    name:commandName()
                  object:nil
      suspensionBehavior:NSNotificationSuspensionBehaviorDeliverImmediately];
  return 1;
}
void ps_set_tray(int on) {
  trayVisible = on != 0;
  if (ps_test_run())
    return;
  if (trayVisible) {
    ensureStatusItem();
    statusItem.visible = YES;
  } else if (statusItem) {
    statusItem.visible = NO;
  }
}
int ps_tray_on(void) { return statusItem != nil && statusItem.visible ? 1 : 0; }
void ps_set_menu(const uint8_t *spec, int64_t spec_len) {
  trayMenuSpec = ps_nsstr(spec, spec_len);
  if (statusItem)
    statusItem.button.menu = makeMenu(trayMenuSpec, YES);
}
uint8_t *ps_popup_menu(int wid, const uint8_t *spec, int64_t spec_len) {
  (void)wid;
  actions.chosen = nil;
  [makeMenu(ps_nsstr(spec, spec_len), NO) popUpMenuPositioningItem:nil atLocation:NSEvent.mouseLocation inView:nil];
  return ps_string(actions.chosen);
}
void ps_tray_note(const uint8_t *title, int64_t title_len, const uint8_t *message, int64_t message_len) {
  NSAlert *alert = [NSAlert new];
  alert.messageText = ps_nsstr(title, title_len);
  alert.informativeText = ps_nsstr(message, message_len);
  [alert addButtonWithTitle:@"OK"];
  dispatch_async(dispatch_get_main_queue(), ^{
    [NSApp activateIgnoringOtherApps:YES];
    [alert runModal];
    ps_post(@{@"do" : @"menu", @"item" : @"settings"});
  });
}
uint8_t *ps_args(void) {
  NSArray *args = NSProcessInfo.processInfo.arguments;
  return ps_string([[args subarrayWithRange:NSMakeRange(1, args.count - 1)] componentsJoinedByString:@"\n"]);
}
void ps_quit(void) { [NSApp terminate:nil]; }

typedef struct {
  int vk;
  UInt32 mac;
  const char *name;
} PSKeyMap;

static const PSKeyMap psKeyMap[] = {
    {'A', kVK_ANSI_A, "A"},         {'B', kVK_ANSI_B, "B"},         {'C', kVK_ANSI_C, "C"},
    {'D', kVK_ANSI_D, "D"},         {'E', kVK_ANSI_E, "E"},         {'F', kVK_ANSI_F, "F"},
    {'G', kVK_ANSI_G, "G"},         {'H', kVK_ANSI_H, "H"},         {'I', kVK_ANSI_I, "I"},
    {'J', kVK_ANSI_J, "J"},         {'K', kVK_ANSI_K, "K"},         {'L', kVK_ANSI_L, "L"},
    {'M', kVK_ANSI_M, "M"},         {'N', kVK_ANSI_N, "N"},         {'O', kVK_ANSI_O, "O"},
    {'P', kVK_ANSI_P, "P"},         {'Q', kVK_ANSI_Q, "Q"},         {'R', kVK_ANSI_R, "R"},
    {'S', kVK_ANSI_S, "S"},         {'T', kVK_ANSI_T, "T"},         {'U', kVK_ANSI_U, "U"},
    {'V', kVK_ANSI_V, "V"},         {'W', kVK_ANSI_W, "W"},         {'X', kVK_ANSI_X, "X"},
    {'Y', kVK_ANSI_Y, "Y"},         {'Z', kVK_ANSI_Z, "Z"},         {'0', kVK_ANSI_0, "0"},
    {'1', kVK_ANSI_1, "1"},         {'2', kVK_ANSI_2, "2"},         {'3', kVK_ANSI_3, "3"},
    {'4', kVK_ANSI_4, "4"},         {'5', kVK_ANSI_5, "5"},         {'6', kVK_ANSI_6, "6"},
    {'7', kVK_ANSI_7, "7"},         {'8', kVK_ANSI_8, "8"},         {'9', kVK_ANSI_9, "9"},
    {0x70, kVK_F1, "F1"},           {0x71, kVK_F2, "F2"},           {0x72, kVK_F3, "F3"},
    {0x73, kVK_F4, "F4"},           {0x74, kVK_F5, "F5"},           {0x75, kVK_F6, "F6"},
    {0x76, kVK_F7, "F7"},           {0x77, kVK_F8, "F8"},           {0x78, kVK_F9, "F9"},
    {0x79, kVK_F10, "F10"},         {0x7A, kVK_F11, "F11"},         {0x7B, kVK_F12, "F12"},
    {0x7C, kVK_F13, "F13"},         {0x7D, kVK_F14, "F14"},         {0x7E, kVK_F15, "F15"},
    {0x7F, kVK_F16, "F16"},         {0x80, kVK_F17, "F17"},         {0x81, kVK_F18, "F18"},
    {0x82, kVK_F19, "F19"},         {0x83, kVK_F20, "F20"},         {0x20, kVK_Space, "Space"},
    {0x0D, kVK_Return, "Return"},   {0x09, kVK_Tab, "Tab"},         {0x21, kVK_PageUp, "PgUp"},
    {0x22, kVK_PageDown, "PgDn"},   {0x23, kVK_End, "End"},         {0x24, kVK_Home, "Home"},
    {0x25, kVK_LeftArrow, "←"},     {0x26, kVK_UpArrow, "↑"},       {0x27, kVK_RightArrow, "→"},
    {0x28, kVK_DownArrow, "↓"},     {0xBA, kVK_ANSI_Semicolon, ";"},{0xBB, kVK_ANSI_Equal, "="},
    {0xBC, kVK_ANSI_Comma, ","},    {0xBD, kVK_ANSI_Minus, "-"},    {0xBE, kVK_ANSI_Period, "."},
    {0xBF, kVK_ANSI_Slash, "/"},    {0xC0, kVK_ANSI_Grave, "`"},    {0xDB, kVK_ANSI_LeftBracket, "["},
    {0xDC, kVK_ANSI_Backslash, "\\"},{0xDD, kVK_ANSI_RightBracket, "]"},{0xDE, kVK_ANSI_Quote, "'"},
};

static BOOL macCodeForVk(int vk, UInt32 *out) {
  for (size_t i = 0; i < sizeof(psKeyMap) / sizeof(psKeyMap[0]); i++) {
    if (psKeyMap[i].vk == vk) {
      *out = psKeyMap[i].mac;
      return YES;
    }
  }
  return NO;
}

static int vkForMacCode(unsigned short code) {
  if (code == kVK_Escape) return 0x1B;
  if (code == kVK_Delete) return 0x08;
  if (code == kVK_ForwardDelete) return 0x2E;
  if (code == kVK_ANSI_KeypadEnter) return 0x0D;
  for (size_t i = 0; i < sizeof(psKeyMap) / sizeof(psKeyMap[0]); i++) {
    if (psKeyMap[i].mac == code) return psKeyMap[i].vk;
  }
  return 0;
}

static OSStatus hitKey(EventHandlerCallRef next, EventRef event, void *user) {
  EventHotKeyID key;
  if (GetEventParameter(event, kEventParamDirectObject, typeEventHotKeyID, NULL, sizeof(key), NULL, &key) !=
      noErr)
    return eventNotHandledErr;
  if (key.signature != 'PnSh')
    return eventNotHandledErr;
  if (key.id == 1) {
    double delay = (GetCurrentEventTime() - GetEventTime(event)) * 1000.0;
    if (delay > 30) NSLog(@"PinShot capture hotkey queued %.1f ms", delay);
    ps_capture_ask();
  } else
    ps_post(@{
      @"do" : key.id == 2   ? @"pin-clipboard"
              : key.id == 4 ? @"pin-restore"
              : key.id == 5 ? @"capture-translate"
              : key.id == 6 ? @"capture-record"
                            : @"pins"
    });
  return noErr;
}
int ps_hotkey(int which, int mods, int vk) {
  if (ps_test_run())
    return 1;
  static EventHotKeyRef keys[7];
  static EventHandlerRef handler;
  if (which < 1 || which > 6)
    return 0;
  if (keys[which]) {
    UnregisterEventHotKey(keys[which]);
    keys[which] = NULL;
  }
  if (!vk)
    return 1;
  if (!handler) {
    EventTypeSpec spec = {kEventClassKeyboard, kEventHotKeyPressed};
    if (InstallApplicationEventHandler(hitKey, 1, &spec, NULL, &handler) != noErr)
      return 0;
  }
  UInt32 code = 0;
  if (!macCodeForVk(vk, &code))
    return 0;
  UInt32 flags = (mods & 1 ? optionKey : 0) | (mods & 2 ? controlKey : 0) | (mods & 4 ? shiftKey : 0) |
                 (mods & 8 ? cmdKey : 0);
  EventHotKeyID id = {'PnSh', (UInt32)which};
  return RegisterEventHotKey(code, flags, id, GetApplicationEventTarget(), 0, &keys[which]) == noErr;
}

static id keyRecMonitor;
static id keyRecResignObs;

static void keyRecordStop(void) {
  if (keyRecMonitor) {
    [NSEvent removeMonitor:keyRecMonitor];
    keyRecMonitor = nil;
  }
  if (keyRecResignObs) {
    [NSNotificationCenter.defaultCenter removeObserver:keyRecResignObs];
    keyRecResignObs = nil;
  }
}

static void keyRecordEnd(NSString *how, int mods, int vk) {
  keyRecordStop();
  ps_post(@{@"do" : @"key-pressed", @"how" : how, @"mods" : @(mods), @"vk" : @(vk)});
}

int ps_key_record(int on) {
  if (!on) {
    keyRecordStop();
    return 1;
  }
  if (keyRecMonitor)
    return 1;
  keyRecMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown
                                                        handler:^NSEvent *(NSEvent *e) {
                                                          int vk = vkForMacCode(e.keyCode);
                                                          NSEventModifierFlags f = e.modifierFlags;
                                                          int mods = ((f & NSEventModifierFlagOption) ? 1 : 0) |
                                                                     ((f & NSEventModifierFlagControl) ? 2 : 0) |
                                                                     ((f & NSEventModifierFlagShift) ? 4 : 0) |
                                                                     ((f & NSEventModifierFlagCommand) ? 8 : 0);
                                                          if (vk == 0x1B && mods == 0) {
                                                            keyRecordEnd(@"cancel", 0, 0);
                                                            return nil;
                                                          }
                                                          if ((vk == 0x08 || vk == 0x2E) && mods == 0) {
                                                            keyRecordEnd(@"clear", 0, 0);
                                                            return nil;
                                                          }
                                                          if (vk != 0) {
                                                            keyRecordEnd(@"key", mods, vk);
                                                            return nil;
                                                          }
                                                          return nil;
                                                        }];
  keyRecResignObs = [NSNotificationCenter.defaultCenter
      addObserverForName:NSApplicationDidResignActiveNotification
                  object:nil
                   queue:nil
              usingBlock:^(NSNotification *n) {
                (void)n;
                if (keyRecMonitor)
                  keyRecordEnd(@"cancel", 0, 0);
              }];
  return keyRecMonitor != nil ? 1 : 0;
}

uint8_t *ps_key_name(int vk) {
  for (size_t i = 0; i < sizeof(psKeyMap) / sizeof(psKeyMap[0]); i++) {
    if (psKeyMap[i].vk == vk)
      return ps_string(@(psKeyMap[i].name));
  }
  return ps_string([NSString stringWithFormat:@"Key %d", vk]);
}

extern void mb_app_manage_window(int wid);
extern void mb_host_window_drag(void);
static NSRunningApplication *previousApp;
static NSMapTable<NSWindow *, NSScreen *> *windowScreens;
static NSMapTable<NSWindow *, NSNumber *> *windowIDs;
static NSHashTable<NSWindow *> *pinWindows;
static NSHashTable<NSWindow *> *ownOverlayWindows;
BOOL ps_is_pin_window_number(NSInteger num) {
  for (NSWindow *w in pinWindows) {
    if (w.visible && w.alphaValue > 0.01 && w.windowNumber == num)
      return YES;
  }
  return NO;
}
BOOL ps_is_own_selectable_window_number(NSInteger num) {
  if (ps_is_pin_window_number(num))
    return YES;
  for (NSWindow *w in NSApp.windows) {
    if (w.windowNumber != num)
      continue;
    if (!w.visible || w.alphaValue <= 0.01)
      return NO;
    if (ownOverlayWindows && [ownOverlayWindows containsObject:w])
      return NO;
    return (w.styleMask & NSWindowStyleMaskTitled) != 0;
  }
  return NO;
}
static NSView *mbViewOf(NSWindow *w) {
  for (NSView *sub in w.contentView.subviews) {
    if (sub.acceptsFirstResponder)
      return sub;
  }
  return w.contentView;
}
static void watchWindows(void) {
  windowIDs = [NSMapTable weakToStrongObjectsMapTable];
  NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
  for (NSString *name in @[ NSWindowDidBecomeKeyNotification, NSWindowDidResignKeyNotification ]) {
    [center addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification *n) {
      NSNumber *wid = [windowIDs objectForKey:n.object];
      if (!wid) return;
      BOOL on = [n.name isEqual:NSWindowDidBecomeKeyNotification];
      // AppKit publishes the new key window after the outgoing one resigns.
      dispatch_async(dispatch_get_main_queue(), ^{
        NSWindow *key = NSApp.keyWindow;
        NSNumber *other = key ? [windowIDs objectForKey:key] : nil;
        ps_post(@{@"do" : @"active", @"wid" : wid, @"on" : @(on),
                  @"other" : !on && other && ![other isEqual:wid] ? other : @0});
      });
    }];
  }
  [center addObserverForName:NSWindowWillCloseNotification object:nil queue:nil usingBlock:^(NSNotification *n) {
    NSNumber *wid = [windowIDs objectForKey:n.object];
    if (!wid) return;
    [windowIDs removeObjectForKey:n.object];
    [hitInsets removeObjectForKey:wid];
    [hitHeldWids removeObject:wid];
    [cloakedWids removeObject:wid];
    if (!hitInsets.count && hitInsetTimer) {
      [hitInsetTimer invalidate];
      hitInsetTimer = nil;
    }
  }];
}

int ps_own(int wid, int top) {
  NSWindow *w = mb_app_window_of(wid);
  if (!w)
    return 0;
  mb_app_manage_window(wid);
  if (wid) {
    w.alphaValue = 1;
    w.ignoresMouseEvents = NO;
  }
  if (!windowScreens)
    windowScreens = [NSMapTable weakToStrongObjectsMapTable];
  [windowScreens setObject:(ps_capture_screen() ?: ps_mouse_screen()) forKey:w];
  if (!ownOverlayWindows)
    ownOverlayWindows = [NSHashTable weakObjectsHashTable];
  [ownOverlayWindows addObject:w];
  w.styleMask = NSWindowStyleMaskBorderless;
  // Changing styleMask resets firstResponder back to NSWindow, dropping keyboard events (like Esc) until clicked.
  [w makeFirstResponder:mbViewOf(w)];
  w.minSize = NSMakeSize(1, 1);
  w.hasShadow = NO;
  w.level = top ? (wid ? NSFloatingWindowLevel : NSScreenSaverWindowLevel) : NSNormalWindowLevel;
  w.collectionBehavior =
      NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
  if (wid) {
    if (!windowIDs) watchWindows();
    [windowIDs setObject:@(wid) forKey:w];
  }
  return 1;
}
void ps_shadow(int wid) {
  NSWindow *w = mb_app_window_of(wid);
  if (!w) return;
  w.hasShadow = YES;
  if (!pinWindows) pinWindows = [NSHashTable weakObjectsHashTable];
  [pinWindows addObject:w];
}
void ps_place(int wid, int x, int y, int width, int height, int show, int focus) {
  NSWindow *w = mb_app_window_of(wid);
  // A capture can precede the first frame. Removing the title bar after setFrame shrinks the overlay.
  if (!wid && show && (w.styleMask & NSWindowStyleMaskTitled)) ps_own(0, 1);
  NSScreen *s = ps_screen_at_pixel(NSMakePoint(x + width / 2, y + height / 2));
  if (!s) s = wid ? [windowScreens objectForKey:w] : ps_capture_screen();
  [w setFrame:ps_screen_points(s ?: ps_mouse_screen(), NSMakeRect(x, y, width, height)) display:YES];
  if (show && focus) {
    if (!wid && !NSApp.active)
      previousApp = NSWorkspace.sharedWorkspace.frontmostApplication;
    else if (wid)
      previousApp = nil;
    [NSApp activateIgnoringOtherApps:YES];
    [w makeKeyAndOrderFront:nil];
    [w makeFirstResponder:mbViewOf(w)];
  } else if (show)
    [w orderFrontRegardless];
}
void ps_center(int wid, int width, int height) {
  NSScreen *s = ps_mouse_screen();
  NSRect f = s.visibleFrame;
  NSWindow *w = mb_app_window_of(wid);
  w.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
  NSRect frame = [w frameRectForContentRect:NSMakeRect(0, 0, width, height)];
  height = MIN(NSHeight(frame), NSHeight(f));
  width = MIN(NSWidth(frame), NSWidth(f));
  [w setFrame:NSMakeRect(NSMidX(f) - width / 2, NSMidY(f) - height / 2, width, height) display:YES];
  [NSApp activateIgnoringOtherApps:YES];
  [w makeKeyAndOrderFront:nil];
  [w makeFirstResponder:mbViewOf(w)];
}
void ps_move_window(int wid) { mb_host_window_drag(); }
static __weak NSWindow *handoffBar;

void ps_rec_bar_level(NSWindow *bar) {
  NSWindow *overlay = mb_app_window_of(0);
  // A fully occluded bar cannot draw the first frame that releases the overlay.
  if (overlay.visible && overlay.level > NSFloatingWindowLevel + 1 && !handoffBar) {
    handoffBar = bar;
    bar.level = overlay.level + 1;
  } else {
    bar.level = NSFloatingWindowLevel + 1;
  }
}

void ps_hide(int wid) {
  NSWindow *w = mb_app_window_of(wid);
  BOOL restore = !wid && w.keyWindow;
  [w orderOut:nil];
  if (!wid) {
    handoffBar.level = NSFloatingWindowLevel + 1;
    handoffBar = nil;
    if (restore && previousApp)
      [previousApp activateWithOptions:0];
    previousApp = nil;
  }
}
int32_t ps_win_revealed(int32_t wid) {
  (void)wid;
  return 1;
}

static void psHitInsetSync(void) {
  if (!hitInsets.count) {
    if (hitInsetTimer) {
      [hitInsetTimer invalidate];
      hitInsetTimer = nil;
    }
    return;
  }
  NSPoint p = NSEvent.mouseLocation;
  BOOL down = NSEvent.pressedMouseButtons != 0;
  for (NSNumber *key in [hitInsets.allKeys copy]) {
    int wid = key.intValue;
    NSWindow *w = mb_app_window_of(wid);
    if (!w) {
      [hitInsets removeObjectForKey:key];
      [hitHeldWids removeObject:key];
      [cloakedWids removeObject:key];
      continue;
    }
    if ([cloakedWids containsObject:key]) {
      if (!w.ignoresMouseEvents) w.ignoresMouseEvents = YES;
      continue;
    }
    if (!w.visible) continue;
    NSEdgeInsets ins = [hitInsets[key] edgeInsetsValue];
    CGFloat s = w.backingScaleFactor > 0 ? w.backingScaleFactor : 1.0;
    NSRect f = w.frame;
    CGFloat x0 = NSMinX(f) + ins.left / s;
    CGFloat y0 = NSMinY(f) + ins.bottom / s;
    CGFloat rw = MAX(0.0, NSWidth(f) - (ins.left + ins.right) / s);
    CGFloat rh = MAX(0.0, NSHeight(f) - (ins.top + ins.bottom) / s);
    BOOL inside = NSPointInRect(p, NSMakeRect(x0, y0, rw, rh));
    if (!down) {
      [hitHeldWids removeObject:key];
    } else if (inside && !w.ignoresMouseEvents) {
      if (!hitHeldWids) hitHeldWids = [NSMutableSet set];
      [hitHeldWids addObject:key];
    }
    BOOL wantIgnore = !(inside || (down && [hitHeldWids containsObject:key]));
    if (w.ignoresMouseEvents != wantIgnore) w.ignoresMouseEvents = wantIgnore;
  }
  if (!hitInsets.count && hitInsetTimer) {
    [hitInsetTimer invalidate];
    hitInsetTimer = nil;
  }
}

BOOL ps_window_hit_solid(int wid, NSPoint screenPt) {
  NSWindow *w = mb_app_window_of(wid);
  if (!w || !w.visible) return NO;
  NSNumber *key = @(wid);
  if ([cloakedWids containsObject:key]) return NO;
  NSRect f = w.frame;
  NSValue *insVal = hitInsets[key];
  if (insVal) {
    NSEdgeInsets ins = [insVal edgeInsetsValue];
    CGFloat s = w.backingScaleFactor > 0 ? w.backingScaleFactor : 1.0;
    CGFloat x0 = NSMinX(f) + ins.left / s;
    CGFloat y0 = NSMinY(f) + ins.bottom / s;
    CGFloat rw = MAX(0.0, NSWidth(f) - (ins.left + ins.right) / s);
    CGFloat rh = MAX(0.0, NSHeight(f) - (ins.top + ins.bottom) / s);
    f = NSMakeRect(x0, y0, rw, rh);
  }
  return NSPointInRect(screenPt, f);
}

void ps_hit_inset_sync_now(void) {
  psHitInsetSync();
}

void ps_cloak(int wid, int on) {
  NSWindow *w = mb_app_window_of(wid);
  if (!cloakedWids) cloakedWids = [NSMutableSet set];
  if (on)
    [cloakedWids addObject:@(wid)];
  else
    [cloakedWids removeObject:@(wid)];
  w.alphaValue = on ? 0 : 1;
  w.ignoresMouseEvents = on;
  if (!on && !wid && w.visible) {
    [NSApp activateIgnoringOtherApps:YES];
    [w makeKeyAndOrderFront:nil];
    [w makeFirstResponder:mbViewOf(w)];
  }
  if (!on && hitInsets[@(wid)]) psHitInsetSync();
}
void ps_topmost(int wid, int on, int front) {
  NSWindow *w = mb_app_window_of(wid);
  if (!w) return;
  w.level = on ? NSFloatingWindowLevel : NSNormalWindowLevel;
  if (front) {
    [NSApp activateIgnoringOtherApps:YES];
    [w makeKeyAndOrderFront:nil];
    [w makeFirstResponder:mbViewOf(w)];
  }
}
void ps_toast_place(int wid, int width, int height) {
  NSWindow *w = mb_app_window_of(wid);
  NSPoint p = NSEvent.mouseLocation;
  NSRect f = ps_mouse_screen().visibleFrame;
  mb_app_window_clear(wid);
  w.hasShadow = NO;
  [w setFrame:NSMakeRect(MIN(MAX(NSMinX(f), p.x - width / 2), NSMaxX(f) - width),
                         MIN(MAX(NSMinY(f), p.y - height + 4), NSMaxY(f) - height), width, height)
      display:YES];
  w.ignoresMouseEvents = YES;
  [w orderFrontRegardless];
}
void ps_opacity(int wid, int alpha) { mb_app_window_of(wid).alphaValue = alpha / 255.0; }
void ps_let_close(int wid) {}
void ps_pin_frames(int32_t wid, int32_t n) {
  (void)wid, (void)n;
}
void ps_hit_inset(int32_t wid, int32_t l, int32_t t, int32_t r, int32_t b);

void ps_follow(int32_t child_wid, int32_t parent_wid, int32_t w, int32_t h, int32_t halo) {
  NSWindow *c = mb_app_window_of(child_wid);
  if (!c) return;
  mb_app_window_clear(child_wid);
  c.opaque = NO;
  c.backgroundColor = [NSColor clearColor];
  c.hasShadow = NO;
  if (c.parentWindow) [c.parentWindow removeChildWindow:c];
  NSWindow *p = parent_wid > 0 ? mb_app_window_of(parent_wid) : nil;
  if (!p) return;
  NSRect pf = p.frame;
  NSRect a = (p.screen ?: NSScreen.mainScreen).visibleFrame;
  CGFloat x = MAX(NSMinX(a), MIN(NSMaxX(pf) - w, NSMaxX(a) - w));
  CGFloat y = NSMinY(pf) - 2 - h;
  if (y < NSMinY(a)) y = NSMaxY(pf) + 2;
  if (y + h > NSMaxY(a)) y = NSMinY(pf);
  [c setFrame:NSInsetRect(NSMakeRect(x, y, w, h), -halo, -halo) display:YES];
  int pad = (int)round(halo * c.backingScaleFactor);
  ps_hit_inset(child_wid, pad, pad, pad, pad);
  // (a child window: moved with the pin, above it)
  [p addChildWindow:c ordered:NSWindowAbove];
}
uint8_t *ps_window_label(int32_t x, int32_t y) {
  NSScreen *s = ps_screen_at_pixel(NSMakePoint(x, y));
  if (!s) return ps_string(nil);
  NSRect frame = ps_screen_pixels(s, s.frame);
  CGPoint origin = CGDisplayBounds(ps_display_id(s)).origin;
  CGPoint point = CGPointMake(origin.x + (x - NSMinX(frame)) / s.backingScaleFactor,
                              origin.y + (y - NSMinY(frame)) / s.backingScaleFactor);
  CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
                                               kCGNullWindowID);
  NSString *out = nil;
  pid_t self = getpid();
  for (NSDictionary *w in (__bridge NSArray *)list) {
    if ([w[(id)kCGWindowLayer] intValue] != 0) continue;
    NSNumber *alpha = w[(id)kCGWindowAlpha];
    NSDictionary *bounds = w[(id)kCGWindowBounds];
    CGRect rect;
    if ((alpha && alpha.doubleValue <= 0.01) || !bounds ||
        !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)bounds, &rect) ||
        !CGRectContainsPoint(rect, point)) continue;
    if ([w[(id)kCGWindowOwnerPID] intValue] == self) {
      NSNumber *num = w[(id)kCGWindowNumber];
      if (!num || !ps_is_own_selectable_window_number(num.integerValue)) continue;
    }
    NSString *owner = w[(id)kCGWindowOwnerName] ?: @"";
    NSString *name = w[(id)kCGWindowName] ?: @"";
    out = [NSString stringWithFormat:@"%@\t%@", owner, name];
    break;
  }
  if (list) CFRelease(list);
  return ps_string(out);
}
uint8_t *ps_window_rect(int wid) {
  NSWindow *w = mb_app_window_of(wid);
  NSScreen *s = w.screen ?: ps_mouse_screen();
  if (!w)
    return ps_string(nil);
  [windowScreens setObject:s forKey:w];
  NSRect r = ps_screen_pixels(s, w.frame);
  return ps_string([NSString stringWithFormat:@"%.0f,%.0f,%.0f,%.0f,%.0f", NSMinX(r), NSMinY(r), NSWidth(r),
                                              NSHeight(r), 96 * s.backingScaleFactor]);
}
int ps_shift_down(void) { return (NSEvent.modifierFlags & NSEventModifierFlagShift) != 0; }
int ps_alt_down(void) { return (NSEvent.modifierFlags & NSEventModifierFlagOption) != 0; }
uint8_t *ps_pointer(void) {
  NSPoint p = NSEvent.mouseLocation;
  NSRect r = ps_screen_pixels(ps_capture_screen() ?: ps_mouse_screen(), NSMakeRect(p.x, p.y, 0, 0));
  return ps_string([NSString stringWithFormat:@"%.0f,%.0f", NSMinX(r), NSMinY(r)]);
}
void ps_gpu_flush(void) {}
uint8_t *ps_memory(void) {
  task_vm_info_data_t info = {};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count);
  return ps_string([NSString stringWithFormat:@"%llu,%llu", info.resident_size, info.phys_footprint]);
}
uint8_t *ps_data_dir(void) { return ps_string(appData().path); }
NSURL *ps_app_data(void) { return appData(); }

static NSMutableDictionary<NSString *, NSData *> *testSecrets;

static BOOL validSecretSlot(const uint8_t *slot, int64_t len, NSString **out) {
  if (!slot || len <= 0 || len > 64) return NO;
  for (int64_t i = 0; i < len; i++) {
    uint8_t c = slot[i];
    BOOL ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    if (!ok) return NO;
  }
  *out = [[NSString alloc] initWithBytes:slot length:(NSUInteger)len encoding:NSASCIIStringEncoding];
  return *out != nil;
}

static BOOL testSecretDisabled(void) {
  const char *v = getenv("PINSHOT_TEST_NO_SECRET_STORE");
  return v && v[0] && strcmp(v, "0") != 0;
}

static NSData *keychainRead(NSString *account) {
  NSDictionary *q = @{
    (id)kSecClass : (id)kSecClassGenericPassword,
    (id)kSecAttrService : @"org.motion-space.pinshot",
    (id)kSecAttrAccount : account,
    (id)kSecReturnData : @YES,
    (id)kSecMatchLimit : (id)kSecMatchLimitOne,
  };
  CFTypeRef res = NULL;
  OSStatus st = SecItemCopyMatching((__bridge CFDictionaryRef)q, &res);
  if (st != errSecSuccess || !res) return nil;
  return (__bridge_transfer NSData *)res;
}

int32_t ps_secret_set(const uint8_t *slot, int64_t slot_len, const uint8_t *val, int64_t val_len) {
  @autoreleasepool {
    NSString *account = nil;
    if (!validSecretSlot(slot, slot_len, &account) || val_len < 0 || val_len > 32768) return 0;
    if (ps_test_run()) {
      if (testSecretDisabled()) return 0;
      if (!testSecrets) testSecrets = [NSMutableDictionary dictionary];
      if (val_len == 0) {
        [testSecrets removeObjectForKey:account];
        return 1;
      }
      testSecrets[account] = [NSData dataWithBytes:val length:(NSUInteger)val_len];
      return 1;
    }
    NSDictionary *base = @{
      (id)kSecClass : (id)kSecClassGenericPassword,
      (id)kSecAttrService : @"org.motion-space.pinshot",
      (id)kSecAttrAccount : account,
    };
    if (val_len == 0) {
      OSStatus st = SecItemDelete((__bridge CFDictionaryRef)base);
      return (st == errSecSuccess || st == errSecItemNotFound) ? 1 : 0;
    }
    NSData *want = [NSData dataWithBytes:val length:(NSUInteger)val_len];
    OSStatus st = SecItemUpdate((__bridge CFDictionaryRef)base, (__bridge CFDictionaryRef) @{(id)kSecValueData : want});
    if (st == errSecItemNotFound) {
      NSMutableDictionary *add = [base mutableCopy];
      add[(id)kSecValueData] = want;
      add[(id)kSecAttrAccessible] = (id)kSecAttrAccessibleAfterFirstUnlock;
      st = SecItemAdd((__bridge CFDictionaryRef)add, NULL);
    }
    if (st != errSecSuccess) return 0;
    NSData *back = keychainRead(account);
    return (back && [back isEqualToData:want]) ? 1 : 0;
  }
}

uint8_t *ps_secret_get(const uint8_t *slot, int64_t slot_len) {
  @autoreleasepool {
    NSString *account = nil;
    if (!validSecretSlot(slot, slot_len, &account)) return ps_buf_empty();
    if (ps_test_run()) {
      if (testSecretDisabled()) return ps_buf_empty();
      return ps_data(testSecrets[account]);
    }
    return ps_data(keychainRead(account));
  }
}
uint8_t *ps_pictures_dir(void) { return ps_string(directory(NSPicturesDirectory).path); }
uint8_t *ps_wallpaper(void) {
  NSScreen *s = ps_capture_screen() ?: ps_mouse_screen();
  NSURL *url = [NSWorkspace.sharedWorkspace desktopImageURLForScreen:s ?: NSScreen.mainScreen];
  return ps_string(url.path ?: @"");
}
int32_t ps_rect_shown(int32_t x, int32_t y, int32_t w, int32_t h) {
  if (w <= 0 || h <= 0) return 0;
  NSRect rect = NSMakeRect(x, y, w, h);
  for (NSScreen *s in NSScreen.screens) {
    NSRect part = NSIntersectionRect(rect, ps_screen_pixels(s, s.visibleFrame));
    if (NSWidth(part) * 4 >= w && NSMinY(part) <= y + 24 && NSHeight(part) >= MIN(h, 24)) return 1;
  }
  return 0;
}
uint8_t *ps_save_dialog(int wid, const uint8_t *dir, int64_t dir_len, const uint8_t *name, int64_t name_len) {
  (void)wid;
  NSSavePanel *panel = [NSSavePanel savePanel];
  panel.directoryURL = [NSURL fileURLWithPath:ps_nsstr(dir, dir_len) isDirectory:YES];
  panel.nameFieldStringValue = ps_nsstr(name, name_len);
  panel.level = NSModalPanelWindowLevel;
  [NSApp activateIgnoringOtherApps:YES];
  return ps_string([panel runModal] == NSModalResponseOK ? panel.URL.path : nil);
}
uint8_t *ps_pick_folder(int wid, const uint8_t *dir, int64_t dir_len) {
  (void)wid;
  NSOpenPanel *panel = [NSOpenPanel openPanel];
  panel.canChooseFiles = NO;
  panel.canChooseDirectories = YES;
  panel.allowsMultipleSelection = NO;
  panel.canCreateDirectories = YES;
  panel.directoryURL = [NSURL fileURLWithPath:ps_nsstr(dir, dir_len) isDirectory:YES];
  panel.level = NSModalPanelWindowLevel;
  [NSApp activateIgnoringOtherApps:YES];
  return ps_string([panel runModal] == NSModalResponseOK ? panel.URL.path : nil);
}
// A folder opened in the Finder, made first when it is not there (a file is shown with hostapi::reveal_file).
void ps_open_folder(const uint8_t *path, int64_t path_len) {
  NSURL *url = [NSURL fileURLWithPath:ps_nsstr(path, path_len) isDirectory:YES];
  [NSFileManager.defaultManager createDirectoryAtURL:url withIntermediateDirectories:YES attributes:nil error:nil];
  [NSWorkspace.sharedWorkspace openURL:url];
}
uint8_t *ps_stamp(void) {
  NSDateFormatter *fmt = [NSDateFormatter new];
  fmt.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
  fmt.dateFormat = @"yyyyMMdd-HHmmss";
  return ps_string([fmt stringFromDate:NSDate.date]);
}
void ps_log(const uint8_t *line, int64_t line_len) {
  FILE *f = fopen([appData() URLByAppendingPathComponent:@"pinshot.log"].fileSystemRepresentation, "a");
  if (f) {
    size_t n = ps_slice_cstr_len(line, line_len);
    fprintf(f, "%s %.*s\n", NSDate.date.description.UTF8String, (int)n, line ? (const char *)line : "");
    fclose(f);
  }
}
int ps_autostart(void) { return SMAppService.mainAppService.status == SMAppServiceStatusEnabled; }
int ps_set_autostart(int on) {
  if (ps_test_run()) return 0;
  SMAppService *service = SMAppService.mainAppService;
  BOOL changed = on ? [service registerAndReturnError:nil] : [service unregisterAndReturnError:nil];
  if (on && service.status == SMAppServiceStatusRequiresApproval)
    [SMAppService openSystemSettingsLoginItems];
  return changed && (ps_autostart() == on);
}
uint8_t *ps_clipboard_image(void) {
  NSPasteboard *board = NSPasteboard.generalPasteboard;
  NSData *png = [board dataForType:NSPasteboardTypePNG];
  if (!png) {
    NSData *tiff = [board dataForType:NSPasteboardTypeTIFF];
    if (!tiff)
      return ps_data(nil);
    NSBitmapImageRep *rep = [NSBitmapImageRep imageRepWithData:tiff];
    png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
  }
  return ps_data(png);
}
static dispatch_queue_t shutterQueue(void) {
  static dispatch_queue_t queue;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    queue = dispatch_queue_create("pinshot.shutter", DISPATCH_QUEUE_SERIAL);
  });
  return queue;
}

@interface PSShutter : NSObject
@property(nonatomic, strong) AVAudioEngine *engine;
@property(nonatomic, strong) AVAudioPlayerNode *node;
@property(nonatomic, strong) AVAudioPCMBuffer *buffer;
@end

@implementation PSShutter
- (instancetype)init {
  if (!(self = [super init])) return nil;
  NSURL *url = [NSBundle.mainBundle URLForResource:@"shutter" withExtension:@"wav"];
  if (!url) return nil;
  AVAudioFile *file = [[AVAudioFile alloc] initForReading:url error:nil];
  if (!file || file.length <= 0) return nil;
  _buffer = [[AVAudioPCMBuffer alloc] initWithPCMFormat:file.processingFormat frameCapacity:(AVAudioFrameCount)file.length];
  if (!_buffer || ![file readIntoBuffer:_buffer error:nil]) return nil;
  _engine = [AVAudioEngine new];
  _node = [AVAudioPlayerNode new];
  [_engine attachNode:_node];
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
  if (@available(macOS 27.0, *)) {
    if (![_engine connect:_node to:_engine.mainMixerNode format:_buffer.format error:nil]) return nil;
  } else
#endif
  {
    [_engine connect:_node to:_engine.mainMixerNode format:_buffer.format];
  }
  if (![_engine startAndReturnError:nil]) return nil;
  return self;
}
@end

static PSShutter *preparedShutter;

void ps_shutter_prepare(int32_t on) {
  dispatch_async(shutterQueue(), ^{
    if (!on) {
      [preparedShutter.engine stop];
      preparedShutter = nil;
    } else if (!preparedShutter) {
      preparedShutter = [PSShutter new];
    }
  });
}

void ps_shutter(void) {
  dispatch_async(shutterQueue(), ^{
    static PSShutter *playing;
    [playing.engine stop];
    playing = preparedShutter.engine.running ? preparedShutter : [PSShutter new];
    preparedShutter = nil;
    if (!playing) return;
    __weak PSShutter *shot = playing;
    [playing.node scheduleBuffer:playing.buffer completionCallbackType:AVAudioPlayerNodeCompletionDataPlayedBack
        completionHandler:^(AVAudioPlayerNodeCompletionCallbackType type) {
      dispatch_async(shutterQueue(), ^{
        if (playing != shot) return;
        [playing.engine stop];
        playing = nil;
      });
    }];
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
    if (@available(macOS 27.0, *)) {
      if (![playing.node playAndReturnError:nil]) {
        [playing.engine stop];
        playing = nil;
      }
      return;
    }
#endif
    [playing.node play];
  });
}
void ps_set_capture_keep(int32_t keep) { (void)keep; }
void ps_hit_inset(int32_t wid, int32_t l, int32_t t, int32_t r, int32_t b) {
  NSWindow *w = mb_app_window_of(wid);
  if (!w) return;
  NSNumber *key = @(wid);
  if (l <= 0 && t <= 0 && r <= 0 && b <= 0) {
    [hitInsets removeObjectForKey:key];
    [hitHeldWids removeObject:key];
    w.ignoresMouseEvents = [cloakedWids containsObject:key];
    if (!hitInsets.count && hitInsetTimer) {
      [hitInsetTimer invalidate];
      hitInsetTimer = nil;
    }
    return;
  }
  if (!hitInsets) hitInsets = [NSMutableDictionary dictionary];
  hitInsets[key] = [NSValue valueWithEdgeInsets:NSEdgeInsetsMake(t, l, b, r)];
  if (!ps_test_run()) {
    psHitInsetSync();
    if (!hitInsetTimer) {
      hitInsetTimer = [NSTimer timerWithTimeInterval:1.0 / 60.0
                                             repeats:YES
                                               block:^(NSTimer *timer) {
                                                 (void)timer;
                                                 psHitInsetSync();
                                               }];
      [[NSRunLoop mainRunLoop] addTimer:hitInsetTimer forMode:NSRunLoopCommonModes];
    }
  }
}
int32_t ps_install_cli(const uint8_t *version, int64_t version_len) { (void)version; (void)version_len; return 0; }
void ps_install_sync_meta(const uint8_t *version, int64_t version_len) { (void)version; (void)version_len; }
