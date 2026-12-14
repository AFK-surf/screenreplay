#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <pwd.h>
#include <sys/statvfs.h>
#include <sys/sysctl.h>
#include <atomic>

#include "replay_mac_common.h"

__asm__(".linker_option \"-framework\", \"Cocoa\"");
__asm__(".linker_option \"-framework\", \"Metal\"");
__asm__(".linker_option \"-framework\", \"ImageIO\"");
__asm__(".linker_option \"-framework\", \"CoreGraphics\"");
__asm__(".linker_option \"-framework\", \"Accelerate\"");

namespace {

static void rp_wake_host(void) {
  typedef void (*wake_fn)(void);
  static wake_fn fn = nullptr;
  static bool looked = false;
  if (!looked) {
    looked = true;
    fn = (wake_fn)dlsym(RTLD_DEFAULT, "mb_host_request_frame");
  }
  if (fn) {
    if ([NSThread isMainThread]) fn();
    else dispatch_async(dispatch_get_main_queue(), ^{ fn(); });
  }
}

static NSWindow *rp_main_win(void) {
  if (!NSApp) return nil;
  for (NSWindow *w in NSApp.windows) {
    if ([NSStringFromClass(w.class) isEqualToString:@"MBWindow"]) return w;
  }
  if (NSApp.mainWindow) return NSApp.mainWindow;
  if (NSApp.keyWindow) return NSApp.keyWindow;
  for (NSWindow *w in NSApp.windows) {
    if (w.contentView != nil && ![NSStringFromClass(w.class) hasPrefix:@"NSStatusBar"]) return w;
  }
  return nil;
}

static std::string rp_self_exe_path(void) {
  uint32_t sz = 0;
  _NSGetExecutablePath(nullptr, &sz);
  if (sz == 0) return {};
  std::vector<char> buf(sz + 1, 0);
  if (_NSGetExecutablePath(buf.data(), &sz) != 0) return {};
  char resolved[PATH_MAX];
  if (realpath(buf.data(), resolved)) return std::string(resolved);
  return std::string(buf.data());
}

static bool rp_mkdirs_str(const std::string &path) {
  if (path.empty()) return false;
  std::string p = path;
  for (size_t i = 1; i < p.size(); i++) {
    if (p[i] == '/') {
      p[i] = '\0';
      mkdir(p.c_str(), 0755);
      p[i] = '/';
    }
  }
  if (mkdir(p.c_str(), 0755) != 0 && errno != EEXIST) return false;
  struct stat st;
  return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static std::atomic<int32_t> rp_hides{0};
static std::atomic<int32_t> rp_shows{0};
static std::atomic<int> rp_priming{0};
static std::atomic<int> rp_show_asked{0};
static int rp_start_mode = 0;  // 0 normal, 1 hidden, 2 resident_hidden
static int32_t rp_bg_rgb_val = 0x1B1C1F;
static bool rp_swizzled_front = false;
static IMP rp_orig_make_key_front = nullptr;

static void rp_apply_bg_color(NSWindow *w) {
  if (!w) return;
  CGFloat r = ((rp_bg_rgb_val >> 16) & 0xFF) / 255.0;
  CGFloat g = ((rp_bg_rgb_val >> 8) & 0xFF) / 255.0;
  CGFloat b = (rp_bg_rgb_val & 0xFF) / 255.0;
  w.backgroundColor = [NSColor colorWithSRGBRed:r green:g blue:b alpha:1.0];
}

extern "C" void rp_resident_primed(void);

static void rp_swizzled_makeKeyAndOrderFront(id self, SEL _cmd, id sender) {
  NSWindow *w = (NSWindow *)self;
  if (rp_start_mode != 0 && [NSStringFromClass(w.class) isEqualToString:@"MBWindow"]) {
    int mode = rp_start_mode;
    rp_start_mode = 0;
    rp_apply_bg_color(w);
    if (mode == 2) {
      // Resident hidden priming: keep transparent & non-interactive while Metal draws frame 1, then orderOut.
      rp_priming.store(1);
      w.alphaValue = 0.0;
      w.ignoresMouseEvents = YES;
      [w orderBack:nil];
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (rp_priming.load()) {
          rp_resident_primed();
        }
      });
      return;
    } else {
      w.alphaValue = 0.0;
      w.ignoresMouseEvents = YES;
      [w orderOut:nil];
      return;
    }
  }
  if (rp_orig_make_key_front) {
    ((void (*)(id, SEL, id))rp_orig_make_key_front)(self, _cmd, sender);
  }
}

static void rp_install_start_hidden_hook(int mode) {
  rp_start_mode = mode;
  if (!rp_swizzled_front) {
    rp_swizzled_front = true;
    Method m = class_getInstanceMethod([NSWindow class], @selector(makeKeyAndOrderFront:));
    if (m) {
      rp_orig_make_key_front = method_setImplementation(m, (IMP)rp_swizzled_makeKeyAndOrderFront);
    }
  }
}

}

@interface RPResidentDelegate : NSObject <NSWindowDelegate>
@property(nonatomic, strong) id<NSWindowDelegate> forwardDelegate;
@property(nonatomic) BOOL wasHidden;
@end

@implementation RPResidentDelegate
- (BOOL)respondsToSelector:(SEL)aSelector {
  return [super respondsToSelector:aSelector] || [self.forwardDelegate respondsToSelector:aSelector];
}
- (id)forwardingTargetForSelector:(SEL)aSelector {
  return self.forwardDelegate;
}
- (BOOL)windowShouldClose:(NSWindow *)w {
  [w orderOut:nil];
  self.wasHidden = YES;
  rp_hides.fetch_add(1);
  rp_play_release();
  rp_aac_release_all();
  rp_thumb_release();
  rp_frame_release();
  return NO;
}
- (void)windowDidBecomeKey:(NSNotification *)notification {
  NSWindow *w = notification.object;
  if (rp_priming.load()) {
    rp_show_asked.store(1);
    rp_priming.store(0);
    w.alphaValue = 1.0;
    w.ignoresMouseEvents = NO;
    rp_shows.fetch_add(1);
    rp_wake_host();
  } else if (self.wasHidden) {
    self.wasHidden = NO;
    w.alphaValue = 1.0;
    w.ignoresMouseEvents = NO;
    rp_shows.fetch_add(1);
    rp_wake_host();
  }
  if ([self.forwardDelegate respondsToSelector:@selector(windowDidBecomeKey:)]) {
    [self.forwardDelegate windowDidBecomeKey:notification];
  }
}
@end

static RPResidentDelegate *rp_res_delegate = nil;

extern "C" {

int64_t rp_buf_len(const uint8_t *p) {
  return p ? (int64_t)(*(const size_t *)(p - 16)) : 0;
}

void rp_buf_free(uint8_t *p) {
  if (p) free(p - 16);
}

int32_t rp_is_mac(void) { return 1; }

int32_t rp_square_window(void) { return 0; }

int32_t rp_launch(const uint8_t *path, int64_t path_len) {
  @autoreleasepool {
    std::string s = rp_str(path, path_len);
    if (s.empty()) return 0;
    if (rp_env_set("REPLAY_NO_LAUNCH")) return 1;
    NSString *ns = [NSString stringWithUTF8String:s.c_str()];
    if (!ns || ns.length == 0) return 0;
    if ([ns hasPrefix:@"http://"] || [ns hasPrefix:@"https://"] || [ns hasPrefix:@"mailto:"] ||
        ([ns rangeOfString:@"://"].location != NSNotFound && ![ns hasPrefix:@"/"])) {
      NSURL *u = [NSURL URLWithString:ns];
      if (!u) return 0;
      return [[NSWorkspace sharedWorkspace] openURL:u] ? 1 : 0;
    }
    if (![[NSFileManager defaultManager] fileExistsAtPath:ns]) return 0;
    NSURL *u = [NSURL fileURLWithPath:ns];
    return u && [[NSWorkspace sharedWorkspace] openURL:u] ? 1 : 0;
  }
}

// Returns 0 on success, non-zero error code on failure (matching replay_win.c SHFileOperationW).
int32_t rp_recycle(const uint8_t *path, int64_t path_len) {
  @autoreleasepool {
    std::string s = rp_str(path, path_len);
    if (s.empty()) return 2;
    NSString *ns = [NSString stringWithUTF8String:s.c_str()];
    if (!ns) return 2;
    NSError *err = nil;
    BOOL ok = [[NSFileManager defaultManager] trashItemAtURL:[NSURL fileURLWithPath:ns]
                                            resultingItemURL:nil
                                                       error:&err];
    if (ok) return 0;
    int32_t code = err ? (int32_t)err.code : 1;
    return code != 0 ? code : 1;
  }
}

rp_buf_t rp_read(const uint8_t *path, int64_t path_len, double offset, int32_t length) {
  if (length <= 0) return rp_buf_empty();
  std::string s = rp_str(path, path_len);
  if (s.empty()) return rp_buf_empty();
  int fd = open(s.c_str(), O_RDONLY);
  if (fd < 0) return rp_buf_empty();
  struct stat st;
  if (fstat(fd, &st) != 0 || S_ISDIR(st.st_mode)) {
    close(fd);
    return rp_buf_empty();
  }
  int64_t off = (int64_t)offset;
  if (off < 0) off = 0;
  int64_t rem = (int64_t)st.st_size - off;
  if (rem <= 0) {
    close(fd);
    return rp_buf_empty();
  }
  if ((int64_t)length > rem) length = (int32_t)rem;
  rp_buf_t b = rp_buf_alloc((size_t)length);
  if (!b) {
    close(fd);
    return NULL;
  }
  int32_t total = 0;
  while (total < length) {
    ssize_t got = pread(fd, b + total, (size_t)(length - total), (off_t)(off + total));
    if (got < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (got == 0) break;
    total += (int32_t)got;
  }
  close(fd);
  if (total != length) rp_buf_set_len(b, (size_t)total);
  return b;
}

rp_buf_t rp_exe_dir(void) {
  std::string exe = rp_self_exe_path();
  size_t slash = exe.find_last_of('/');
  if (slash != std::string::npos) exe.resize(slash);
  return rp_bytes_str(exe);
}

double rp_disk_free(const uint8_t *dir, int64_t dir_len) {
  std::string p = rp_str(dir, dir_len);
  while (!p.empty()) {
    struct statvfs vfs;
    if (statvfs(p.c_str(), &vfs) == 0) {
      return (double)vfs.f_bavail * (double)vfs.f_frsize;
    }
    size_t slash = p.find_last_of('/');
    if (slash == std::string::npos) break;
    if (slash == 0) {
      struct statvfs root_vfs;
      if (statvfs("/", &root_vfs) == 0) return (double)root_vfs.f_bavail * (double)root_vfs.f_frsize;
      break;
    }
    p.resize(slash);
  }
  return -1.0;
}

int32_t rp_local_offset(void) {
  @autoreleasepool {
    return (int32_t)([[NSTimeZone localTimeZone] secondsFromGMTForDate:[NSDate date]] / 60);
  }
}

int32_t rp_copy_file(const uint8_t *path, int64_t path_len) {
  std::string s = rp_str(path, path_len);
  if (s.empty()) return 0;
  const char *test_out = getenv("REPLAY_TEST_COPY_FILE");
  if (test_out && test_out[0]) {
    return rp_write_file_raw(test_out, s.data(), s.size()) ? 1 : 0;
  }
  if (rp_env_set("REPLAY_NO_CLIPBOARD")) return 0;
  @autoreleasepool {
    NSString *ns = [NSString stringWithUTF8String:s.c_str()];
    if (!ns) return 0;
    NSURL *u = [NSURL fileURLWithPath:ns];
    if (!u) return 0;
    __block BOOL ok = NO;
    void (^work)(void) = ^{
      NSPasteboard *pb = [NSPasteboard generalPasteboard];
      [pb clearContents];
      ok = [pb writeObjects:@[u]];
    };
    if ([NSThread isMainThread]) work();
    else dispatch_sync(dispatch_get_main_queue(), work);
    return ok ? 1 : 0;
  }
}

rp_buf_t rp_pick_folder(void) {
  const char *canned = getenv("REPLAY_TEST_PICK_FOLDER");
  if (canned) return rp_bytes_str(std::string(canned));
  if (rp_env_set("REPLAY_NO_CLIPBOARD") || getenv("MBUI_SCRIPT")) return rp_buf_empty();
  @autoreleasepool {
    if (!NSApp) return rp_buf_empty();
    __block std::string chosen;
    void (^work)(void) = ^{
      NSOpenPanel *panel = [NSOpenPanel openPanel];
      panel.canChooseDirectories = YES;
      panel.canChooseFiles = NO;
      panel.canCreateDirectories = YES;
      panel.allowsMultipleSelection = NO;
      if ([panel runModal] == NSModalResponseOK && panel.URL.path) {
        chosen = panel.URL.path.UTF8String ?: "";
      }
    };
    if ([NSThread isMainThread]) work();
    else dispatch_sync(dispatch_get_main_queue(), work);
    return rp_bytes_str(chosen);
  }
}

int32_t rp_launch_recorder(void) {
  const char *no_rec = getenv("REPLAY_NO_RECORDER");
  if (no_rec && no_rec[0]) return 0;
  @autoreleasepool {
    std::string exe = rp_self_exe_path();
    size_t slash = exe.find_last_of('/');
    if (slash == std::string::npos) return 0;
    std::string dir = exe.substr(0, slash);
    NSFileManager *fm = [NSFileManager defaultManager];

    NSString *binPath = [NSString stringWithUTF8String:(dir + "/ScreenReplay").c_str()];
    if (binPath && [fm isExecutableFileAtPath:binPath]) {
      NSTask *task = [[NSTask alloc] init];
      task.executableURL = [NSURL fileURLWithPath:binPath];
      task.arguments = @[@"--background"];
      NSError *err = nil;
      return [task launchAndReturnError:&err] ? 1 : 0;
    }

    NSArray<NSString *> *bundleCandidates = @[
      [NSString stringWithUTF8String:(dir + "/ScreenReplay.app").c_str()],
      [NSString stringWithUTF8String:(dir + "/../../../ScreenReplay.app").c_str()],
      [NSString stringWithUTF8String:(dir + "/../../../../ScreenReplay.app").c_str()],
    ];
    for (NSString *cand in bundleCandidates) {
      NSString *stdPath = cand.stringByStandardizingPath;
      BOOL isDir = NO;
      if (stdPath && [fm fileExistsAtPath:stdPath isDirectory:&isDir] && isDir) {
        NSTask *task = [[NSTask alloc] init];
        task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/open"];
        task.arguments = @[@"-g", @"-a", stdPath, @"--args", @"--background"];
        NSError *err = nil;
        return [task launchAndReturnError:&err] ? 1 : 0;
      }
    }
    return 0;
  }
}

rp_buf_t rp_windows_version(void) {
  char ver[64] = {0};
  char build[64] = {0};
  size_t ver_len = sizeof(ver) - 1;
  size_t build_len = sizeof(build) - 1;
  bool got_ver = sysctlbyname("kern.osproductversion", ver, &ver_len, nullptr, 0) == 0 && ver[0] != '\0';
  bool got_build = sysctlbyname("kern.osversion", build, &build_len, nullptr, 0) == 0 && build[0] != '\0';
  if (got_ver && got_build) {
    char combined[160];
    snprintf(combined, sizeof(combined), "macOS %s (Build %s)", ver, build);
    return rp_bytes_str(combined);
  }
  @autoreleasepool {
    NSString *os = NSProcessInfo.processInfo.operatingSystemVersionString ?: @"?";
    return rp_bytes_str(os.UTF8String ?: "?");
  }
}

rp_buf_t rp_gpu(void) {
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (dev && dev.name.length > 0) {
      return rp_bytes_str(dev.name.UTF8String ?: "?");
    }
    return rp_bytes_str("?");
  }
}

int32_t rp_packaged(void) { return 0; }

int32_t rp_install_kind(void) {
  const char *test = getenv("REPLAY_TEST_UPDATE");
  if (test && test[0]) return 1;
  std::string exe = rp_self_exe_path();
  if (exe.rfind("/Applications/ScreenReplay.app/", 0) == 0) return 1;
  const char *home = getenv("HOME");
  if (home && home[0]) {
    std::string user_apps = std::string(home) + "/Applications/ScreenReplay.app/";
    if (exe.rfind(user_apps, 0) == 0) return 1;
  }
  return 0;
}

int32_t rp_system_light(void) {
  @autoreleasepool {
    if (NSApp) {
      NSAppearanceName match = [NSApp.effectiveAppearance bestMatchFromAppearancesWithNames:@[
        NSAppearanceNameAqua, NSAppearanceNameDarkAqua
      ]];
      if (match) return [match isEqualToString:NSAppearanceNameAqua] ? 1 : 0;
    }
    NSString *style = [[NSUserDefaults standardUserDefaults] stringForKey:@"AppleInterfaceStyle"];
    return (style && [style caseInsensitiveCompare:@"Dark"] == NSOrderedSame) ? 0 : 1;
  }
}

int32_t rp_system_chinese(void) {
  @autoreleasepool {
    NSString *first = [NSLocale preferredLanguages].firstObject;
    return (first && [first hasPrefix:@"zh"]) ? 1 : 0;
  }
}

int32_t rp_animations_off(void) {
  @autoreleasepool {
    return [[NSWorkspace sharedWorkspace] accessibilityDisplayShouldReduceMotion] ? 1 : 0;
  }
}

int32_t rp_fullscreen(int32_t on) {
  @autoreleasepool {
    NSWindow *w = rp_main_win();
    bool full = w && ((w.styleMask & NSWindowStyleMaskFullScreen) != 0);
    if (on < 0) return full ? 1 : 0;
    if (!w) return 0;
    if ((on != 0) != full) {
      [w toggleFullScreen:nil];
      full = !full;
    }
    return full ? 1 : 0;
  }
}

void rp_window_dark(int32_t on) {
  @autoreleasepool {
    NSWindow *w = rp_main_win();
    if (!w) return;
    w.appearance = [NSAppearance appearanceNamed:on ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua];
  }
}

void rp_hide_from_capture(int32_t on) {
  @autoreleasepool {
    if (!NSApp) return;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    NSWindowSharingType want = on ? NSWindowSharingNone : NSWindowSharingReadOnly;
#pragma clang diagnostic pop
    for (NSWindow *w in NSApp.windows) {
      if (w.sharingType != want) w.sharingType = want;
    }
  }
}

void rp_hide_cursor(void) {
  @autoreleasepool {
    if (!NSApp) return;
    [NSCursor setHiddenUntilMouseMoves:YES];
  }
}

void rp_system_menu(double x, double y) {
  (void)x;
  (void)y;
}

int32_t rp_window_state(void) {
  @autoreleasepool {
    NSWindow *w = rp_main_win();
    if (!w) return 0;
    int32_t st = 0;
    if (NSApp.isActive && w.isKeyWindow) st |= 1;
    if (w.isMiniaturized) st |= 2;
    if (w.isVisible && !rp_priming.load() && w.alphaValue > 0.01) st |= 4;
    return st;
  }
}

int32_t rp_window_shown(void) {
  @autoreleasepool {
    NSWindow *w = rp_main_win();
    return (w && w.isVisible && !rp_priming.load() && w.alphaValue > 0.01) ? 1 : 0;
  }
}

void rp_set_bg_rgb(int32_t rgb) {
  rp_bg_rgb_val = rgb;
  @autoreleasepool {
    NSWindow *w = rp_main_win();
    if (w) rp_apply_bg_color(w);
  }
}

void rp_start_hidden(void) {
  rp_install_start_hidden_hook(1);
}

void rp_start_resident_hidden(void) {
  rp_install_start_hidden_hook(2);
}

void rp_resident_primed(void) {
  @autoreleasepool {
    if (!rp_priming.exchange(0)) return;
    NSWindow *w = rp_main_win();
    if (!w) return;
    if (rp_show_asked.load()) {
      w.alphaValue = 1.0;
      w.ignoresMouseEvents = NO;
      [w makeKeyAndOrderFront:nil];
      rp_shows.fetch_add(1);
      rp_wake_host();
      return;
    }
    [w orderOut:nil];
    w.alphaValue = 1.0;
    w.ignoresMouseEvents = NO;
    if (rp_res_delegate) rp_res_delegate.wasHidden = YES;
  }
}

void rp_resident_hidden(void) {}

int32_t rp_stay_resident(void) {
  @autoreleasepool {
    NSWindow *w = rp_main_win();
    if (!w) return 0;
    if (rp_res_delegate) return 1;
    rp_res_delegate = [[RPResidentDelegate alloc] init];
    rp_res_delegate.forwardDelegate = w.delegate;
    rp_res_delegate.wasHidden = !w.isVisible || rp_priming.load() != 0;
    w.delegate = rp_res_delegate;

    [[NSDistributedNotificationCenter defaultCenter]
        addObserverForName:@"dev.pengx17.screenreplay.openViewer"
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(__unused NSNotification *note) {
                  NSWindow *win = rp_main_win();
                  if (!win) return;
                  rp_priming.store(0);
                  win.alphaValue = 1.0;
                  win.ignoresMouseEvents = NO;
                  if (win.isMiniaturized) [win deminiaturize:nil];
                  BOOL wasOut = !win.isVisible || (rp_res_delegate && rp_res_delegate.wasHidden);
                  if (rp_res_delegate) rp_res_delegate.wasHidden = NO;
                  [win makeKeyAndOrderFront:nil];
                  [NSApp activate];
                  if (wasOut) {
                    rp_shows.fetch_add(1);
                    rp_wake_host();
                  }
                }];
    return 1;
  }
}

int32_t rp_alt_arrows(void) { return 1; }

// Shortcut field (settings): while it listens, the next key goes to it as "Ctrl+Alt+R" (the names the host's
// HotkeySpec reads) and the page sees none of it.
static std::atomic<bool> rp_hk_listening{false};
static std::string rp_hk_said;
static id rp_hk_monitor;

static const char *rp_hk_key_name(unsigned short code) {
  static const struct { unsigned short code; const char *name; } names[] = {
    {0x00, "A"}, {0x0B, "B"}, {0x08, "C"}, {0x02, "D"}, {0x0E, "E"}, {0x03, "F"}, {0x05, "G"}, {0x04, "H"},
    {0x22, "I"}, {0x26, "J"}, {0x28, "K"}, {0x25, "L"}, {0x2E, "M"}, {0x2D, "N"}, {0x1F, "O"}, {0x23, "P"},
    {0x0C, "Q"}, {0x0F, "R"}, {0x01, "S"}, {0x11, "T"}, {0x20, "U"}, {0x09, "V"}, {0x0D, "W"}, {0x07, "X"},
    {0x10, "Y"}, {0x06, "Z"}, {0x1D, "0"}, {0x12, "1"}, {0x13, "2"}, {0x14, "3"}, {0x15, "4"}, {0x17, "5"},
    {0x16, "6"}, {0x1A, "7"}, {0x1C, "8"}, {0x19, "9"}, {0x31, "Space"}, {0x73, "Home"}, {0x77, "End"},
    {0x74, "PageUp"}, {0x79, "PageDown"}, {0x7B, "Left"}, {0x7C, "Right"}, {0x7D, "Down"}, {0x7E, "Up"},
    {0x7A, "F1"}, {0x78, "F2"}, {0x63, "F3"}, {0x76, "F4"}, {0x60, "F5"}, {0x61, "F6"}, {0x62, "F7"},
    {0x64, "F8"}, {0x65, "F9"}, {0x6D, "F10"}, {0x67, "F11"}, {0x6F, "F12"}, {0x69, "F13"}, {0x6B, "F14"},
    {0x71, "F15"}, {0x6A, "F16"}, {0x40, "F17"}, {0x4F, "F18"}, {0x50, "F19"}, {0x5A, "F20"},
  };
  for (const auto &n : names) {
    if (n.code == code) return n.name;
  }
  return nullptr;
}

void rp_hotkey_listen(int32_t on) {
  rp_hk_said.clear();
  rp_hk_listening.store(on != 0);
  if (!on || rp_hk_monitor) return;
  rp_hk_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown handler:^NSEvent *(NSEvent *e) {
    if (!rp_hk_listening.load()) return e;
    NSEventModifierFlags f = e.modifierFlags;
    bool ctrl = f & NSEventModifierFlagControl, alt = f & NSEventModifierFlagOption;
    bool shift = f & NSEventModifierFlagShift, cmd = f & NSEventModifierFlagCommand;
    unsigned short code = e.keyCode;
    const char *name = rp_hk_key_name(code);
    std::string said;
    if (!ctrl && !alt && !shift && !cmd && code == 0x35) {
      said = "esc";
    } else if (!ctrl && !alt && !shift && !cmd && (code == 0x33 || code == 0x75)) {
      said = "clear";
    } else if (!name) {
      said = "bad";
    } else if (!ctrl && !alt && !cmd) {
      said = "mod";
    } else {
      said = std::string(ctrl ? "Ctrl+" : "") + (alt ? "Alt+" : "") + (shift ? "Shift+" : "") + (cmd ? "Cmd+" : "") + name;
    }
    rp_hk_said = said;
    rp_hk_listening.store(false);
    rp_wake_host();
    return nil;
  }];
}

rp_buf_t rp_hotkey_take(void) {
  std::string out = rp_hk_said;
  rp_hk_said.clear();
  return rp_bytes_str(out);
}

int32_t rp_window_turns(void) {
  int32_t h = rp_hides.load() & 0x7FFF;
  int32_t s = rp_shows.load() & 0xFFFF;
  return (h << 16) | s;
}

int32_t rp_tray_window(double w_pt, double h_pt) {
  @autoreleasepool {
    NSWindow *w = rp_main_win();
    if (!w) return 0;
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    w.styleMask = NSWindowStyleMaskBorderless | NSWindowStyleMaskFullSizeContentView;
    w.level = NSPopUpMenuWindowLevel;
    w.hasShadow = YES;
    w.hidesOnDeactivate = YES;
    [w setContentSize:NSMakeSize(w_pt, h_pt)];
    return 1;
  }
}

void rp_tray_primed(void) {
  @autoreleasepool {
    NSWindow *w = rp_main_win();
    if (!w) return;
    if (!NSApp.isActive) [w orderOut:nil];
    w.alphaValue = 1.0;
    w.ignoresMouseEvents = NO;
  }
}

void rp_tray_hide(void) {
  @autoreleasepool {
    NSWindow *w = rp_main_win();
    if (w) [w orderOut:nil];
  }
}

int32_t rp_tray_tell(int32_t command) {
  @autoreleasepool {
    const char *root_env = getenv("REPLAY_ROOT");
    std::string root;
    if (root_env && root_env[0]) {
      root = root_env;
    } else {
      NSString *appSup = NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES).firstObject;
      if (appSup) root = std::string(appSup.UTF8String) + "/ScreenReplay";
    }
    bool wrote = false;
    if (!root.empty()) {
      rp_mkdirs_str(root);
      char buf[32];
      int n = snprintf(buf, sizeof(buf), "%d\n", (int)command);
      wrote = rp_write_file_raw((root + "/tray.command").c_str(), buf, (size_t)n);
    }
    [[NSDistributedNotificationCenter defaultCenter]
        postNotificationName:@"dev.pengx17.screenreplay.trayCommand"
                      object:nil
                    userInfo:@{@"command" : @(command)}
          deliverImmediately:YES];
    return wrote ? 1 : 0;
  }
}

int32_t rp_note_window(double w_pt, double h_pt, int32_t cloaked) {
  @autoreleasepool {
    NSWindow *w = rp_main_win();
    if (!w) return 0;
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    w.styleMask = NSWindowStyleMaskBorderless | NSWindowStyleMaskFullSizeContentView;
    w.level = NSStatusWindowLevel;
    w.hasShadow = YES;
    w.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
    if (cloaked || rp_env_set("REPLAY_NOTE_UNSEEN")) {
      w.alphaValue = 0.0;
      w.ignoresMouseEvents = YES;
    }
    NSScreen *scr = w.screen ?: NSScreen.mainScreen;
    NSRect vis = scr ? scr.visibleFrame : NSMakeRect(0, 0, 1440, 900);
    CGFloat margin = 12.0;
    NSRect frame = NSMakeRect(NSMaxX(vis) - w_pt - margin, NSMinY(vis) + margin, w_pt, h_pt);
    [w setFrame:frame display:YES];
    [w orderFrontRegardless];
    return 1;
  }
}

void rp_note_hide(void) {
  @autoreleasepool {
    NSWindow *w = rp_main_win();
    if (w) [w orderOut:nil];
  }
}

void rp_note_reveal(void) {
  @autoreleasepool {
    if (rp_env_set("REPLAY_NOTE_UNSEEN")) return;
    NSWindow *w = rp_main_win();
    if (!w) return;
    w.alphaValue = 1.0;
    w.ignoresMouseEvents = NO;
  }
}

int32_t rp_tray_req_seq_get(void) { return 0; }
int32_t rp_tray_req_x_get(void) { return 0; }
int32_t rp_tray_req_y_get(void) { return 0; }
int32_t rp_note_req_seq_get(void) { return 0; }
void rp_prepare_popup(int32_t kind) { (void)kind; }
int32_t rp_style_tray_win(int32_t wid, double w_pt, double h_pt, int32_t px, int32_t py) {
  (void)wid; (void)w_pt; (void)h_pt; (void)px; (void)py;
  return 0;
}
int32_t rp_style_note_win(int32_t wid, double w_pt, double h_pt) {
  (void)wid; (void)w_pt; (void)h_pt;
  return 0;
}

}
