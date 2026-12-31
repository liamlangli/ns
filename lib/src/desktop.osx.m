#include "desktop.h"
#include "desktop_displays.h"
#include "gpu.h"
#import <Cocoa/Cocoa.h>
#import <MetalKit/MetalKit.h>
#import <QuartzCore/QuartzCore.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Carbon/Carbon.h>
#import <CoreMedia/CoreMedia.h>
#include <unistd.h>

// Services only: no camera, layout, launcher ordering, or rendering policy.
@interface NSDesktopCapture : NSObject <SCStreamOutput, SCStreamDelegate>
@property(nonatomic, strong) SCStream *stream;
@property(nonatomic) CVPixelBufferRef pixel;
@property(nonatomic) i32 state;
@property(nonatomic) u32 texture;
@property(nonatomic) BOOL stopped;
@property(nonatomic) BOOL paused;
@property(nonatomic) BOOL changing;
- (void)applyPause;
@end
static NSMutableDictionary<NSNumber *, NSDesktopCapture *> *captures;
static NSArray<NSDictionary *> *windows;
static NSArray<NSDictionary *> *apps;
static NSString *last_error = @"";
static i32 refresh_state = 1, generation;
static u64 next_handle = 1;
static BOOL refreshing;
static view *shortcut_view;
static i32 pending_action;
static EventHotKeyRef hotkeys[5];
static EventHandlerRef hotkey_handler;
static dispatch_queue_t capture_queue;
static void desktop_init(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        captures = [NSMutableDictionary dictionary];
        capture_queue = dispatch_queue_create("ns.desktop.frames", DISPATCH_QUEUE_SERIAL);
    });
}
@implementation NSDesktopCapture
- (void)applyPause {
    if (self.stopped || self.changing) return;
    self.changing = YES;
    BOOL desired = self.paused;
    void (^completion)(NSError *) = ^(NSError *error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            self.changing = NO;
            if (self.stopped) return;
            if (error) { @synchronized(self) { self.state = -2; } last_error = error.localizedDescription; return; }
            if (self.paused != desired) [self applyPause];
        });
    };
    if (desired) [self.stream stopCaptureWithCompletionHandler:completion];
    else [self.stream startCaptureWithCompletionHandler:completion];
}
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    (void)stream;
    @synchronized(self) { if (!self.stopped) self.state = -2; }
    dispatch_async(dispatch_get_main_queue(), ^{ last_error = error.localizedDescription ?: @"Window capture stopped"; });
}
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sample)) return;
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    if (!attachments || CFArrayGetCount(attachments) == 0) return;
    NSDictionary *info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(attachments, 0);
    if ([info[SCStreamFrameInfoStatus] integerValue] != SCFrameStatusComplete) return;
    CVPixelBufferRef pixel = CMSampleBufferGetImageBuffer(sample);
    if (!pixel || CVPixelBufferGetWidth(pixel) == 0 || CVPixelBufferGetHeight(pixel) == 0) return;
    @synchronized(self) {
        if (self.stopped) return;
        CVPixelBufferRetain(pixel);
        if (self.pixel) CVPixelBufferRelease(self.pixel);
        self.pixel = pixel;
        self.state = 1;
    }
}
- (void)dealloc { if (_pixel) CVPixelBufferRelease(_pixel); }
@end
@interface NSDesktopDragCard : NSView <NSDraggingSource>
@property(nonatomic, strong) NSURL *appURL;
@property(nonatomic) NSPoint dragOrigin;
@property(nonatomic) BOOL dragging;
@end

@implementation NSDesktopDragCard
- (BOOL)acceptsFirstMouse:(NSEvent *)event {
    (void)event;
    return YES;
}
- (NSView *)hitTest:(NSPoint)point {
    return [super hitTest:point] ? self : nil;
}
- (void)resetCursorRects {
    [self addCursorRect:self.bounds cursor:[NSCursor openHandCursor]];
}
- (void)mouseDown:(NSEvent *)event {
    self.dragOrigin = [self convertPoint:event.locationInWindow fromView:nil];
    self.dragging = NO;
}
- (void)mouseDragged:(NSEvent *)event {
    if (self.dragging || !self.appURL) return;
    NSPoint point = [self convertPoint:event.locationInWindow fromView:nil];
    CGFloat dx = point.x - self.dragOrigin.x;
    CGFloat dy = point.y - self.dragOrigin.y;
    if (dx * dx + dy * dy < 9.0) return;
    self.dragging = YES;
    NSDraggingItem *item = [[NSDraggingItem alloc] initWithPasteboardWriter:self.appURL];
    NSImage *icon = [[NSWorkspace sharedWorkspace] iconForFile:self.appURL.path];
    icon.size = NSMakeSize(64, 64);
    [item setDraggingFrame:NSMakeRect(point.x - 32.0, point.y - 32.0, 64.0, 64.0) contents:icon];
    [self beginDraggingSessionWithItems:@[item] event:event source:self];
}
- (void)mouseUp:(NSEvent *)event {
    (void)event;
    self.dragging = NO;
}
- (NSDragOperation)draggingSession:(NSDraggingSession *)session sourceOperationMaskForDraggingContext:(NSDraggingContext)context {
    (void)session;
    return context == NSDraggingContextOutsideApplication ? NSDragOperationEvery : NSDragOperationNone;
}
- (void)draggingSession:(NSDraggingSession *)session endedAtPoint:(NSPoint)screenPoint operation:(NSDragOperation)operation {
    (void)session;
    (void)screenPoint;
    (void)operation;
    self.dragging = NO;
}
@end

@interface NSDesktopPermissionHelper : NSObject <NSWindowDelegate>
@property(nonatomic, strong) NSPanel *panel;
@property(nonatomic, strong) NSTimer *timer;
@property(nonatomic, strong) NSURL *appURL;
@property(nonatomic, strong) NSURL *settingsURL;
@property(nonatomic) BOOL accessibility;
- (void)copyPath:(id)sender;
- (void)revealInFinder:(id)sender;
- (void)openSettings:(id)sender;
- (void)pollPermission:(NSTimer *)timer;
@end

static NSDesktopPermissionHelper *permission_helper;

@implementation NSDesktopPermissionHelper
- (void)copyPath:(id)sender {
    (void)sender;
    if (self.appURL.path.length) {
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        [pb setString:self.appURL.path forType:NSPasteboardTypeString];
    }
}
- (void)revealInFinder:(id)sender {
    (void)sender;
    if (self.appURL) {
        [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[self.appURL]];
    }
}
- (void)openSettings:(id)sender {
    (void)sender;
    if (self.settingsURL) {
        [[NSWorkspace sharedWorkspace] openURL:self.settingsURL];
    }
}
- (void)pollPermission:(NSTimer *)timer {
    (void)timer;
    BOOL granted = self.accessibility ? AXIsProcessTrusted() : CGPreflightScreenCaptureAccess();
    if (granted) {
        [self.panel close];
    }
}
- (void)windowWillClose:(NSNotification *)note {
    (void)note;
    [self.timer invalidate];
    self.timer = nil;
    if (permission_helper == self) {
        permission_helper = nil;
    }
}
@end

static NSURL *desktop_app_bundle_url(void) {
    NSURL *bundle = NSBundle.mainBundle.bundleURL;
    if ([bundle.pathExtension.lowercaseString isEqualToString:@"app"]) {
        return bundle;
    }
    NSString *exe = NSBundle.mainBundle.executablePath;
    if (exe.length) {
        NSURL *cur = [NSURL fileURLWithPath:exe];
        for (int i = 0; i < 4; ++i) {
            cur = [cur URLByDeletingLastPathComponent];
            if ([cur.pathExtension.lowercaseString isEqualToString:@"app"]) {
                return cur;
            }
        }
        return [NSURL fileURLWithPath:exe];
    }
    return bundle;
}

static void desktop_close_permission_helper(void) {
    NSDesktopPermissionHelper *helper = permission_helper;
    if (!helper) return;
    permission_helper = nil;
    [helper.timer invalidate];
    helper.timer = nil;
    [helper.panel close];
}

static void desktop_show_permission_helper(BOOL accessibility) {
    desktop_close_permission_helper();
    NSURL *appURL = desktop_app_bundle_url();
    if (!appURL) return;
    NSString *paneString = accessibility
        ? @"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"
        : @"x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture";
    NSURL *settingsURL = [NSURL URLWithString:paneString];

    NSDesktopPermissionHelper *helper = [NSDesktopPermissionHelper new];
    helper.appURL = appURL;
    helper.settingsURL = settingsURL;
    helper.accessibility = accessibility;

    const CGFloat width = 360.0;
    const CGFloat height = 256.0;
    NSPanel *panel = [[NSPanel alloc]
        initWithContentRect:NSMakeRect(0, 0, width, height)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskUtilityWindow | NSWindowStyleMaskNonactivatingPanel
        backing:NSBackingStoreBuffered
        defer:NO];
    panel.title = accessibility ? @"NS Vision — Accessibility" : @"NS Vision — Screen Recording";
    panel.floatingPanel = YES;
    panel.hidesOnDeactivate = NO;
    panel.level = NSModalPanelWindowLevel + 1;
    panel.becomesKeyOnlyIfNeeded = YES;
    panel.releasedWhenClosed = NO;
    panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
    panel.delegate = helper;

    NSView *content = panel.contentView;
    NSString *appName = appURL.lastPathComponent ?: @"ns_vision.app";
    NSTextField *hint = [NSTextField wrappingLabelWithString:
        [NSString stringWithFormat:@"In System Settings, click '+' then drag %@ below into the file picker and click Open.", appName]];
    hint.frame = NSMakeRect(20, 200, 320, 40);
    hint.font = [NSFont systemFontOfSize:13.0];
    [content addSubview:hint];

    NSDesktopDragCard *card = [[NSDesktopDragCard alloc] initWithFrame:NSMakeRect(20, 100, 320, 88)];
    card.appURL = appURL;
    card.wantsLayer = YES;
    card.layer.cornerRadius = 10.0;
    card.layer.borderWidth = 1.0;
    card.layer.borderColor = [NSColor separatorColor].CGColor;
    card.layer.backgroundColor = [NSColor controlBackgroundColor].CGColor;

    NSImageView *iconView = [[NSImageView alloc] initWithFrame:NSMakeRect(14, 12, 64, 64)];
    iconView.image = [[NSWorkspace sharedWorkspace] iconForFile:appURL.path];
    iconView.imageScaling = NSImageScaleProportionallyUpOrDown;
    [card addSubview:iconView];

    NSTextField *nameLabel = [NSTextField labelWithString:appName];
    nameLabel.frame = NSMakeRect(90, 46, 214, 22);
    nameLabel.font = [NSFont boldSystemFontOfSize:14.0];
    nameLabel.lineBreakMode = NSLineBreakByTruncatingMiddle;
    [card addSubview:nameLabel];

    NSTextField *subLabel = [NSTextField labelWithString:@"Drag into the '+' file picker \u2192"];
    subLabel.frame = NSMakeRect(90, 22, 214, 18);
    subLabel.font = [NSFont systemFontOfSize:12.0];
    subLabel.textColor = [NSColor secondaryLabelColor];
    [card addSubview:subLabel];
    [content addSubview:card];

    NSTextField *pathLabel = [NSTextField labelWithString:appURL.path ?: @""];
    pathLabel.frame = NSMakeRect(20, 64, 320, 24);
    pathLabel.selectable = YES;
    pathLabel.font = [NSFont monospacedSystemFontOfSize:10.5 weight:NSFontWeightRegular];
    pathLabel.textColor = [NSColor secondaryLabelColor];
    pathLabel.lineBreakMode = NSLineBreakByTruncatingMiddle;
    [content addSubview:pathLabel];

    NSButton *copy = [NSButton buttonWithTitle:@"Copy Path" target:helper action:@selector(copyPath:)];
    copy.frame = NSMakeRect(20, 16, 84, 32);
    copy.font = [NSFont systemFontOfSize:12.0];
    [content addSubview:copy];

    NSButton *reveal = [NSButton buttonWithTitle:@"Reveal in Finder" target:helper action:@selector(revealInFinder:)];
    reveal.frame = NSMakeRect(108, 16, 120, 32);
    reveal.font = [NSFont systemFontOfSize:12.0];
    [content addSubview:reveal];

    NSButton *open = [NSButton buttonWithTitle:@"Open Settings" target:helper action:@selector(openSettings:)];
    open.frame = NSMakeRect(232, 16, 108, 32);
    open.font = [NSFont systemFontOfSize:12.0];
    [content addSubview:open];

    NSScreen *screen = NSScreen.mainScreen;
    if (screen) {
        NSRect visible = screen.visibleFrame;
        CGFloat x = visible.origin.x + 80.0;
        CGFloat y = visible.origin.y + (visible.size.height - height) * 0.5;
        [panel setFrameOrigin:NSMakePoint(x, y)];
    }

    helper.panel = panel;
    helper.timer = [NSTimer scheduledTimerWithTimeInterval:0.5 target:helper selector:@selector(pollPermission:) userInfo:nil repeats:YES];
    permission_helper = helper;

    [panel orderFrontRegardless];
    dispatch_async(dispatch_get_main_queue(), ^{
        if (permission_helper == helper) {
            [helper.panel orderFrontRegardless];
        }
    });
}

ns_bool desktop_supported(void) { if (@available(macOS 13.0, *)) return true; return false; }
ns_bool desktop_permission(void) { return CGPreflightScreenCaptureAccess(); }
// Registers the app with Screen Recording, then opens that Privacy pane so the
// user can switch it on. The system prompt appears only once per app.
ns_bool desktop_request_permission(void) {
    if (CGRequestScreenCaptureAccess()) return true;
    NSURL *pane = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"];
    [[NSWorkspace sharedWorkspace] openURL:pane];
    desktop_show_permission_helper(NO);
    return false;
}
ns_bool desktop_accessibility(ns_bool request) {
    if (AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)@{(__bridge NSString *)kAXTrustedCheckOptionPrompt: @(request)})) return true;
    if (request) {
        NSURL *pane = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"];
        [[NSWorkspace sharedWorkspace] openURL:pane];
        desktop_show_permission_helper(YES);
    }
    return false;
}
// System UI that presents as an application or overlay but is not one of the
// user's windows: System Settings (where NS Vision sends the user for
// permissions) and macOS system chrome never belong on the dome or in the
// background list.
static bool desktop_system_app(NSString *bundle) {
    if (!bundle) return false;
    static NSSet<NSString *> *system_bundles;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        system_bundles = [NSSet setWithObjects:
            @"com.apple.systempreferences",
            @"com.apple.dock",
            @"com.apple.WindowManager",
            @"com.apple.controlcenter",
            @"com.apple.notificationcenterui",
            @"com.apple.SystemUIServer",
            @"com.apple.Spotlight",
            @"com.apple.WallpaperAgent",
            @"com.apple.loginwindow",
            @"com.apple.campo",
            @"com.apple.Siri",
            @"com.apple.TextInputMenuAgent",
            @"com.apple.TextInputSwitcher",
            @"com.apple.UserNotificationCenter",
            @"com.apple.screencaptureui",
            @"com.apple.universalcontrol",
            @"com.apple.CoreLocationAgent",
            nil];
    });
    return [system_bundles containsObject:bundle];
}
static bool desktop_capture_policy(NSApplicationActivationPolicy policy) {
    return policy == NSApplicationActivationPolicyRegular ||
           policy == NSApplicationActivationPolicyAccessory;
}
static bool desktop_rect_intersects_any(CGRect frame, const CGRect *rects, size_t count) {
    if (count == 0) return true;
    for (size_t i = 0; i < count; ++i) {
        if (CGRectIntersectsRect(frame, rects[i])) return true;
    }
    return false;
}
static bool desktop_window_intersects_displays(CGRect frame, NSArray<SCDisplay *> *displays) {
    if (!displays || displays.count == 0) return true;
    CGRect stack_rects[8];
    CGRect *rects = stack_rects;
    size_t count = displays.count;
    if (count > 8) {
        rects = (CGRect *)malloc(sizeof(CGRect) * count);
        if (!rects) return true;
    }
    for (size_t i = 0; i < count; ++i) {
        rects[i] = displays[i].frame;
    }
    bool hit = desktop_rect_intersects_any(frame, rects, count);
    if (rects != stack_rects) free(rects);
    return hit;
}
static NSSet<NSNumber *> *desktop_on_screen_window_ids(void) {
    CFArrayRef raw = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    if (!raw) return nil;
    NSArray<NSDictionary *> *list = CFBridgingRelease(raw);
    NSMutableSet<NSNumber *> *ids = [NSMutableSet setWithCapacity:list.count];
    for (NSDictionary *entry in list) {
        NSNumber *num = entry[(__bridge NSString *)kCGWindowNumber];
        if (!num) continue;
        NSNumber *alpha = entry[(__bridge NSString *)kCGWindowAlpha];
        if (alpha && alpha.doubleValue <= 0.01) continue;
        NSNumber *sharing = entry[(__bridge NSString *)kCGWindowSharingState];
        if (sharing && sharing.intValue == kCGWindowSharingNone) continue;
        [ids addObject:num];
    }
    return ids;
}
static i32 desktop_classify_window(BOOL sc_on_screen, BOOL in_cg_on_screen, BOOL intersects_display, BOOL app_hidden, NSApplicationActivationPolicy policy, BOOL has_title) {
    if (sc_on_screen && in_cg_on_screen && intersects_display && !app_hidden && desktop_capture_policy(policy)) {
        return 1;
    }
    if (policy == NSApplicationActivationPolicyRegular && has_title) {
        return 2;
    }
    return 0;
}
void desktop_refresh(void) {
    desktop_init();
    if (refreshing) return;
    if (!desktop_supported()) { refresh_state = -1; return; }
    if (!desktop_permission()) { refresh_state = -2; last_error = @"Allow Screen Recording for NS Vision in System Settings, then refresh"; return; }
    refreshing = YES; refresh_state = 0;
    [SCShareableContent getShareableContentExcludingDesktopWindows:YES onScreenWindowsOnly:NO completionHandler:^(SCShareableContent *content, NSError *error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            refreshing = NO;
            if (!content) { refresh_state = -2; last_error = error.localizedDescription ?: @"Cannot enumerate desktop windows"; return; }
            NSSet<NSNumber *> *on_screen_ids = desktop_on_screen_window_ids();
            NSMutableArray *result = [NSMutableArray array];
            NSMutableSet *visible_pids = [NSMutableSet set];
            for (SCWindow *win in content.windows) {
                SCRunningApplication *owner = win.owningApplication;
                if (!owner || owner.processID == getpid() || win.windowLayer < 0 || win.windowLayer >= kCGDockWindowLevel || win.frame.size.width < 160 || win.frame.size.height < 44) continue;
                NSRunningApplication *running = [NSRunningApplication runningApplicationWithProcessIdentifier:owner.processID];
                if (!running || !desktop_capture_policy(running.activationPolicy) || desktop_system_app(owner.bundleIdentifier)) continue;
                BOOL has_title = win.title.length > 0;
                BOOL in_cg_on_screen = !on_screen_ids || [on_screen_ids containsObject:@(win.windowID)];
                BOOL intersects = desktop_window_intersects_displays(win.frame, content.displays);
                i32 flags = desktop_classify_window(win.isOnScreen, in_cg_on_screen, intersects, running.hidden, running.activationPolicy, has_title);
                if (flags == 0) continue;
                NSString *path = running.bundleURL.path ?: @"";
                NSString *title = has_title ? win.title : owner.applicationName;
                if (flags == 1) {
                    [visible_pids addObject:@(owner.processID)];
                    [result addObject:@{@"id": @(win.windowID), @"pid": @(owner.processID), @"width": @((int)win.frame.size.width), @"height": @((int)win.frame.size.height), @"flags": @1, @"title": title ?: @"Window", @"path": path, @"key": [NSString stringWithFormat:@"%@\t%@", owner.bundleIdentifier ?: path, title ?: @""], @"window": win}];
                } else {
                    [result addObject:@{@"id": @(win.windowID), @"pid": @(owner.processID), @"width": @((int)win.frame.size.width), @"height": @((int)win.frame.size.height), @"flags": @2, @"title": title ?: @"Window", @"path": path, @"key": [NSString stringWithFormat:@"%@\t%@", owner.bundleIdentifier ?: path, title ?: @""]}];
                }
            }
            // Apps with no remaining window can still be activated without
            // launching a second instance (the macOS equivalent of tray apps).
            NSMutableSet *background_pids = [NSMutableSet set];
            NSMutableArray *filtered = [NSMutableArray array];
            for (NSDictionary *row in result) {
                if ([row[@"flags"] intValue] == 1) { [filtered addObject:row]; continue; }
                NSNumber *pid = row[@"pid"];
                if ([visible_pids containsObject:pid] || [background_pids containsObject:pid]) continue;
                [background_pids addObject:pid]; [filtered addObject:row];
            }
            for (NSRunningApplication *running in NSWorkspace.sharedWorkspace.runningApplications) {
                NSNumber *pid = @(running.processIdentifier);
                if (running.processIdentifier == getpid() || running.activationPolicy != NSApplicationActivationPolicyRegular || desktop_system_app(running.bundleIdentifier) || [visible_pids containsObject:pid] || [background_pids containsObject:pid]) continue;
                NSString *path = running.bundleURL.path ?: @"";
                [filtered addObject:@{@"id": @0, @"pid": pid, @"width": @0, @"height": @0, @"flags": @2, @"title": running.localizedName ?: @"Application", @"path": path, @"key": running.bundleIdentifier ?: path}];
            }
            windows = [filtered copy]; generation++; refresh_state = 1; last_error = @"";
        });
    }];
}
i32 desktop_status(void) { return refresh_state; }
i32 desktop_generation(void) { return generation; }
i32 desktop_window_count(void) { return (i32)windows.count; }
static NSDictionary *window_at(i32 index) { return index >= 0 && (NSUInteger)index < windows.count ? windows[index] : @{}; }
desktop_window *desktop_window_at(i32 index) {
    static desktop_window info;
    NSDictionary *w = window_at(index);
    info = (desktop_window){[w[@"id"] unsignedLongLongValue], [w[@"pid"] intValue], [w[@"width"] intValue], [w[@"height"] intValue], [w[@"flags"] intValue]};
    return &info;
}
const char *desktop_window_title(i32 index) { return [window_at(index)[@"title"] UTF8String] ?: ""; }
const char *desktop_window_key(i32 index) { return [window_at(index)[@"key"] UTF8String] ?: ""; }
const char *desktop_window_path(i32 index) { return [window_at(index)[@"path"] UTF8String] ?: ""; }
u64 desktop_capture_open(u64 window, i32 max_width, i32 fps) {
    desktop_init();
    if (!desktop_permission() || captures.count >= 64) return 0;
    SCWindow *target = nil;
    for (NSDictionary *w in windows) if ([w[@"flags"] intValue] == 1 && [w[@"id"] unsignedLongLongValue] == window) { target = w[@"window"]; break; }
    if (!target) return 0;
    NSDesktopCapture *cap = [NSDesktopCapture new];
    SCContentFilter *filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:target];
    SCStreamConfiguration *config = [SCStreamConfiguration new];
    max_width = MAX(320, MIN(4096, max_width));
    double ratio = MIN(2.0, (double)max_width / MAX(1.0, target.frame.size.width));
    config.width = MAX(1, (size_t)(target.frame.size.width * ratio));
    config.height = MAX(1, (size_t)(target.frame.size.height * ratio));
    config.pixelFormat = kCVPixelFormatType_32BGRA;
    config.minimumFrameInterval = CMTimeMake(1, fps == 15 ? 15 : 30);
    config.queueDepth = 3; config.showsCursor = NO; config.capturesAudio = NO;
    if (@available(macOS 14.0, *)) { config.ignoreShadowsSingleWindow = YES; }
    cap.stream = [[SCStream alloc] initWithFilter:filter configuration:config delegate:cap];
    NSError *error = nil;
    if (![cap.stream addStreamOutput:cap type:SCStreamOutputTypeScreen sampleHandlerQueue:capture_queue error:&error]) { last_error = error.localizedDescription; return 0; }
    u64 handle = next_handle++;
    captures[@(handle)] = cap;
    [cap.stream startCaptureWithCompletionHandler:^(NSError *start_error) {
        if (start_error) {
            @synchronized(cap) { if (!cap.stopped) cap.state = -2; }
            dispatch_async(dispatch_get_main_queue(), ^{ last_error = start_error.localizedDescription; });
        }
    }];
    return handle;
}
i32 desktop_capture_status(u64 handle) { NSDesktopCapture *cap = captures[@(handle)]; if (!cap) return -1; @synchronized(cap) { return cap.state; } }
u32 desktop_capture_texture(u64 handle) {
    NSDesktopCapture *cap = captures[@(handle)];
    if (!cap) return 0;
    CVPixelBufferRef pixel = nil;
    @synchronized(cap) { if (cap.pixel) pixel = CVPixelBufferRetain(cap.pixel); }
    if (!pixel) return 0;
    if (!cap.texture) cap.texture = gpu_texture_create(1, 1, 1, PIXELFORMAT_BGRA8, TEXTURE_USAGE_READ, 1, TEXTURE_2D, "desktop captured window");
    BOOL ok = cap.texture && gpu_metal_import_pixel_buffer(cap.texture, pixel, "desktop captured window");
    CVPixelBufferRelease(pixel);
    return ok ? cap.texture : 0;
}
void desktop_capture_close(u64 handle) {
    NSDesktopCapture *cap = captures[@(handle)];
    if (!cap) return;
    @synchronized(cap) { cap.stopped = YES; cap.state = -1; }
    // Break the stream/output ownership cycle after stop completes.
    SCStream *stream = cap.stream;
    [stream stopCaptureWithCompletionHandler:^(NSError *error) {
        (void)error; NSError *remove_error = nil;
        [stream removeStreamOutput:cap type:SCStreamOutputTypeScreen error:&remove_error];
        cap.stream = nil;
    }];
    if (cap.texture) { gpu_texture_destroy(cap.texture); cap.texture = 0; }
    [captures removeObjectForKey:@(handle)];
}
void desktop_capture_pause(u64 handle, ns_bool paused) {
    NSDesktopCapture *cap = captures[@(handle)];
    if (!cap || cap.stopped || cap.paused == paused) return;
    cap.paused = paused; [cap applyPause];
}
static AXUIElementRef find_ax_window(u64 window, i32 pid) {
    if (!AXIsProcessTrusted()) return NULL;
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    CFArrayRef list = NULL;
    AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, (CFTypeRef *)&list);
    CFRelease(app);
    if (!list) return NULL;
    // Match the WindowServer id when available; title fallback stays confined
    // to this exact process and fails safely when the window is ambiguous.
    extern AXError _AXUIElementGetWindow(AXUIElementRef, CGWindowID *);
    AXUIElementRef found = NULL;
    for (CFIndex i = 0; i < CFArrayGetCount(list); ++i) {
        AXUIElementRef candidate = (AXUIElementRef)CFArrayGetValueAtIndex(list, i);
        CGWindowID wid = 0;
        if (_AXUIElementGetWindow(candidate, &wid) == kAXErrorSuccess && wid == window) { found = (AXUIElementRef)CFRetain(candidate); break; }
    }
    CFRelease(list); return found;
}
ns_bool desktop_window_raise(u64 window, i32 pid) {
    NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
    if (!app || app.terminated) return false;
    AXUIElementRef win = find_ax_window(window, pid);
    if (win) {
        AXUIElementSetAttributeValue(win, kAXMinimizedAttribute, kCFBooleanFalse);
        AXUIElementPerformAction(win, kAXRaiseAction);
        CFRelease(win);
        return true;
    }
    [app unhide];
    return false;
}
ns_bool desktop_window_activate(u64 window, i32 pid) {
    NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
    if (!app || app.terminated) return false;
    AXUIElementRef win = find_ax_window(window, pid);
    if (win) { AXUIElementSetAttributeValue(win, kAXMinimizedAttribute, kCFBooleanFalse); AXUIElementPerformAction(win, kAXRaiseAction); CFRelease(win); }
    [app unhide];
    BOOL activated = [app activateWithOptions:NSApplicationActivateIgnoringOtherApps];
    if (!win && app.bundleURL) {
        NSWorkspaceOpenConfiguration *config = [NSWorkspaceOpenConfiguration configuration];
        config.activates = YES;
        [NSWorkspace.sharedWorkspace openApplicationAtURL:app.bundleURL configuration:config completionHandler:nil];
        activated = YES;
    }
    return activated;
}
ns_bool desktop_window_close(u64 window, i32 pid) {
    AXUIElementRef win = find_ax_window(window, pid);
    if (!win) { last_error = @"Enable Accessibility for NS Vision to close or raise a specific window"; return false; }
    AXUIElementRef button = NULL;
    AXError error = AXUIElementCopyAttributeValue(win, kAXCloseButtonAttribute, (CFTypeRef *)&button);
    if (error == kAXErrorSuccess && button) { error = AXUIElementPerformAction(button, kAXPressAction); CFRelease(button); }
    CFRelease(win); return error == kAXErrorSuccess;
}
i32 desktop_apps_refresh(void) {
    NSMutableDictionary<NSString *, NSDictionary *> *catalog = [NSMutableDictionary dictionary];
    for (NSString *root in @[@"/Applications", @"/System/Applications", [NSHomeDirectory() stringByAppendingPathComponent:@"Applications"]]) {
        NSDirectoryEnumerator *files = [NSFileManager.defaultManager enumeratorAtURL:[NSURL fileURLWithPath:root] includingPropertiesForKeys:nil options:NSDirectoryEnumerationSkipsHiddenFiles errorHandler:nil];
        for (NSURL *url in files) {
            if (![url.pathExtension.lowercaseString isEqualToString:@"app"]) continue;
            [files skipDescendants];
            NSBundle *bundle = [NSBundle bundleWithURL:url];
            NSString *key = bundle.bundleIdentifier ?: url.path;
            if (catalog[key]) continue;
            NSString *name = [bundle objectForInfoDictionaryKey:@"CFBundleDisplayName"] ?: [bundle objectForInfoDictionaryKey:@"CFBundleName"] ?: url.lastPathComponent.stringByDeletingPathExtension;
            catalog[key] = @{@"name": name, @"path": url.path};
        }
    }
    apps = [catalog.allValues sortedArrayUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) { return [a[@"name"] localizedCaseInsensitiveCompare:b[@"name"]]; }];
    return (i32)apps.count;
}
const char *desktop_app_name(i32 index) { return index >= 0 && (NSUInteger)index < apps.count ? [apps[index][@"name"] UTF8String] : ""; }
const char *desktop_app_path(i32 index) { return index >= 0 && (NSUInteger)index < apps.count ? [apps[index][@"path"] UTF8String] : ""; }
ns_bool desktop_app_launch(const char *path) {
    NSString *name = path ? [NSString stringWithUTF8String:path] : nil;
    if (!name.length || ![NSFileManager.defaultManager fileExistsAtPath:name]) return false;
    NSWorkspaceOpenConfiguration *config = [NSWorkspaceOpenConfiguration configuration]; config.activates = YES;
    [NSWorkspace.sharedWorkspace openApplicationAtURL:[NSURL fileURLWithPath:name] configuration:config completionHandler:^(NSRunningApplication *app, NSError *error) { (void)app; if (error) dispatch_async(dispatch_get_main_queue(), ^{ last_error = error.localizedDescription; }); }];
    return true;
}
u32 desktop_app_icon(const char *path, i32 size) {
    if (!path || !*path || size < 16 || size > 512) return 0;
    NSImage *image = [NSWorkspace.sharedWorkspace iconForFile:[NSString stringWithUTF8String:path]];
    if (!image) return 0;
    NSMutableData *data = [NSMutableData dataWithLength:(NSUInteger)size * size * 4];
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef context = CGBitmapContextCreate(data.mutableBytes, size, size, 8, size * 4, space, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(space); if (!context) return 0;
    NSGraphicsContext *previous = NSGraphicsContext.currentContext;
    NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithCGContext:context flipped:NO];
    [image drawInRect:NSMakeRect(0, 0, size, size) fromRect:NSZeroRect operation:NSCompositingOperationCopy fraction:1.0 respectFlipped:YES hints:nil];
    NSGraphicsContext.currentContext = previous; CGContextRelease(context);
    // A bitmap context stores its rows top-down in memory even though its
    // drawing origin is bottom-left, so the bytes already match texture rows.
    u8 *bytes = data.mutableBytes;
    // GPU_BLEND_ALPHA expects straight alpha.
    for (size_t i = 0; i < data.length; i += 4) if (bytes[i + 3]) for (int c = 0; c < 3; ++c) bytes[i + c] = (u8)MIN(255, (int)bytes[i + c] * 255 / bytes[i + 3]);
    u32 texture = gpu_texture_create(size, size, 1, PIXELFORMAT_RGBA8, TEXTURE_USAGE_READ, 1, TEXTURE_2D, "desktop application icon");
    if (texture) gpu_texture_upload(texture, 0, 0, bytes, data.length);
    return texture;
}
const char *desktop_pick_application(void) {
    NSOpenPanel *panel = [NSOpenPanel openPanel]; panel.title = @"Add an application";
    panel.canChooseFiles = YES; panel.canChooseDirectories = NO; panel.treatsFilePackagesAsDirectories = NO;
    panel.directoryURL = [NSURL fileURLWithPath:@"/Applications"];
    if ([panel runModal] != NSModalResponseOK) return "";
    static NSString *selected; selected = panel.URL.path;
    if (![selected.pathExtension.lowercaseString isEqualToString:@"app"]) { last_error = @"Choose an .app application bundle"; return ""; }
    return selected.UTF8String;
}
static desktop_display *overlay_displays;
static i32 overlay_count;
static NSArray<MTKView *> *overlay_mirrors;
static NSArray<NSWindow *> *overlay_windows;
static id overlay_display_observer;
static BOOL overlay_framebuffer_only;
static NSRect overlay_canvas;
static CGFloat overlay_canvas_scale;
static NSArray<NSScreen *> *overlay_screens;

static OSStatus hotkey_event(EventHandlerCallRef next, EventRef event, void *user) {
    (void)next; (void)user; EventHotKeyID key;
    if (GetEventParameter(event, kEventParamDirectObject, typeEventHotKeyID, NULL, sizeof(key), NULL, &key) != noErr) return eventNotHandledErr;
    pending_action = key.id;
    // MTKView does not draw an ordered-out window. Show it to deliver the
    // pending event; application code owns the actual hide/restore state.
    if (shortcut_view) {
        BOOL hidden = overlay_count ? !overlay_displays[0].visible
                                    : !(shortcut_view->native_window && [(__bridge NSWindow *)shortcut_view->native_window isVisible]);
        if (hidden) {
            desktop_overlay_alpha(shortcut_view, 0, 0.004f);
            desktop_overlay_set_display(shortcut_view, 0, true);
        }
        view_request_frame(shortcut_view, 1);
    }
    return noErr;
}
static void desktop_shortcuts_clear(void) {
    for (int i = 0; i < 5; ++i) if (hotkeys[i]) { UnregisterEventHotKey(hotkeys[i]); hotkeys[i] = NULL; }
    if (hotkey_handler) { RemoveEventHandler(hotkey_handler); hotkey_handler = NULL; }
    shortcut_view = NULL; pending_action = 0;
}
ns_bool desktop_shortcuts_start(view *v) {
    desktop_shortcuts_clear(); shortcut_view = v;
    EventTypeSpec type = {kEventClassKeyboard, kEventHotKeyPressed};
    if (InstallApplicationEventHandler(hotkey_event, 1, &type, NULL, &hotkey_handler) != noErr) return false;
    UInt32 keys[5] = {kVK_ANSI_W, kVK_ANSI_E, kVK_ANSI_B, kVK_ANSI_Q, kVK_F1};
    BOOL ok = YES;
    for (int i = 0; i < 5; ++i) {
        EventHotKeyID id = {'nsvs', (UInt32)(i == 4 ? 1 : i + 1)};
        if (RegisterEventHotKey(keys[i], optionKey | (i == 4 ? controlKey : 0), id, GetApplicationEventTarget(), 0, &hotkeys[i]) != noErr) ok = NO;
    }
    return ok;
}
void desktop_shortcuts_stop(void) {
    desktop_close_permission_helper();
    desktop_shortcuts_clear();
}
i32 desktop_take_action(void) { i32 result = pending_action; pending_action = 0; return result; }
static bool overlay_fullscreen = false;
static BOOL overlay_pending_activate = NO;
// While the fullscreen overlay is showing, the menu bar and Dock step aside so
// the window can cover the whole display; macOS otherwise keeps a titled
// window below the menu bar. Hiding the overlay gives them back.
static void overlay_cover(NSWindow *window) {
    NSApp.presentationOptions = NSApplicationPresentationHideDock | NSApplicationPresentationHideMenuBar;
    NSRect frame = (window.screen ?: NSScreen.mainScreen).frame;
    if (!NSEqualRects(window.frame, frame)) [window setFrame:frame display:NO];
}
void desktop_overlay_visible(view *v, ns_bool visible) {
    if (!v || !v->native_window) return;
    NSWindow *window = (__bridge NSWindow *)v->native_window;
    if (visible) {
        desktop_close_permission_helper();
        if (window.alphaValue < 0.999) {
            overlay_pending_activate = YES;
            if (NSApp.isHidden) [NSApp unhideWithoutActivation];
            if (overlay_fullscreen) {
                NSRect frame = (window.screen ?: NSScreen.mainScreen).frame;
                if (!NSEqualRects(window.frame, frame)) [window setFrame:frame display:NO];
            }
            if (!window.isVisible) [window orderFrontRegardless];
        } else {
            overlay_pending_activate = NO;
            [NSApp unhide:nil]; [NSApp activateIgnoringOtherApps:YES]; [window makeKeyAndOrderFront:nil];
            if (overlay_fullscreen) overlay_cover(window);
        }
    } else {
        overlay_pending_activate = NO;
        if (overlay_fullscreen) NSApp.presentationOptions = NSApplicationPresentationDefault;
        [window orderOut:nil];
        window.alphaValue = 1.0;
    }
}
const char *desktop_last_error(void) { return last_error.UTF8String ?: ""; }
void desktop_overlay_fullscreen(view *v, ns_bool fullscreen) {
    if (!v || !v->native_window) return;
    NSWindow *window = (__bridge NSWindow *)v->native_window;
    if (fullscreen) {
        // Borderless: square display corners and no shadow. The view window
        // class keeps keyboard focus without a title bar.
        window.styleMask = NSWindowStyleMaskBorderless;
        window.hasShadow = NO;
        window.backgroundColor = [NSColor colorWithSRGBRed:0.012 green:0.012 blue:0.012 alpha:1.0];
        window.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
        window.level = NSMainMenuWindowLevel + 1;
        overlay_fullscreen = true;
        overlay_cover(window);
    }
}

static uintptr_t overlay_screen_id(NSScreen *screen) {
    return [screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
}

static i32 overlay_pointer_display(void) {
    NSPoint pointer = NSEvent.mouseLocation;
    for (NSScreen *screen in overlay_screens) {
        if (!NSPointInRect(pointer, screen.frame)) continue;
        i32 index = desktop_display_index(overlay_displays, overlay_count, overlay_screen_id(screen));
        if (index >= 0) return index;
    }
    return 0;
}

// WindowServer bounds and CGDisplayBounds share a top-left origin. A window
// spanning displays belongs to the display containing its largest area.
static i32 overlay_window_display(u64 window) {
    if (!window || overlay_count < 2) return overlay_pointer_display();
    NSArray *info = CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, (CGWindowID)window));
    NSDictionary *bounds = info.firstObject[(__bridge NSString *)kCGWindowBounds];
    CGRect frame;
    if (!bounds || !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)bounds, &frame))
        return overlay_pointer_display();
    CGFloat largest = 0;
    i32 target = -1;
    for (i32 i = 0; i < overlay_count; ++i) {
        CGRect overlap = CGRectIntersection(frame, CGDisplayBounds((CGDirectDisplayID)overlay_displays[i].id));
        CGFloat area = overlap.size.width * overlap.size.height;
        if (area > largest) { largest = area; target = i; }
    }
    return target < 0 ? overlay_pointer_display() : target;
}

static NSScreen *overlay_screen(i32 slot) {
    for (NSScreen *screen in overlay_screens) {
        if (overlay_screen_id(screen) == overlay_displays[slot].id) return screen;
    }
    return NSScreen.mainScreen;
}

// AppKit lays out screens in points with Y increasing upwards. Transform
// differences from the same desktop edges before rounding to backing pixels.
static desktop_viewport overlay_pixel_rect(NSRect canvas, NSRect screen, NSPoint mouse, CGFloat scale) {
    return (desktop_viewport){
        (i32)llround((NSMinX(screen) - NSMinX(canvas)) * scale),
        (i32)llround((NSMaxY(canvas) - NSMaxY(screen)) * scale),
        (i32)llround(NSWidth(screen) * scale), (i32)llround(NSHeight(screen) * scale),
        (i32)floor((mouse.x - NSMinX(screen)) * scale),
        (i32)floor((NSMaxY(screen) - mouse.y) * scale)
    };
}

static void overlay_place_windows(NSWindow *driver) {
    NSScreen *primary = overlay_screen(0);
    NSRect frame = primary.frame;
    if (!NSEqualRects(driver.frame, frame)) [driver setFrame:frame display:NO];
    for (i32 i = 1; i < overlay_count; ++i) {
        NSWindow *window = overlay_windows[i - 1];
        if (!overlay_displays[i].visible) {
            [window orderOut:nil];
            window.alphaValue = 1.0;
            continue;
        }
        NSScreen *screen = overlay_screen(i);
        [window setFrame:screen.frame display:NO];
        MTKView *mirror = overlay_mirrors[i - 1];
        mirror.frame = window.contentView.bounds;
        CGFloat scale = screen.backingScaleFactor;
        // Paused views never enter MTKView's draw callback to apply a pending
        // drawableSize. The renderer acquires drawables directly from the layer.
        CGSize size = CGSizeMake(round(NSWidth(screen.frame) * scale), round(NSHeight(screen.frame) * scale));
        mirror.drawableSize = size;
        ((CAMetalLayer *)mirror.layer).drawableSize = size;
        [window makeFirstResponder:mirror];
        if (!window.isVisible) [window orderFrontRegardless];
    }
}

static void overlay_rebuild(NSWindow *driver) {
    NSArray<NSScreen *> *screens = NSScreen.screens;
    if (!screens.count) return;
    desktop_display *next = calloc(screens.count, sizeof(*next));
    if (!next) return;
    // Include hidden screens. Promoting another window to drive presentation
    // must not move the scene or change the canvas resolution.
    overlay_screens = screens;
    overlay_canvas = screens.firstObject.frame;
    overlay_canvas_scale = 1;
    for (NSUInteger i = 0; i < screens.count; ++i) {
        next[i].id = overlay_screen_id(screens[i]);
        overlay_canvas = NSUnionRect(overlay_canvas, screens[i].frame);
        overlay_canvas_scale = MAX(overlay_canvas_scale, screens[i].backingScaleFactor);
    }
    desktop_display_restore(next, (i32)screens.count, overlay_screen_id(driver.screen), overlay_displays, overlay_count);
    free(overlay_displays);
    overlay_displays = next;
    overlay_count = (i32)screens.count;
    for (NSWindow *window in overlay_windows) [window orderOut:nil];
    NSMutableArray *outputs = [NSMutableArray array];
    NSMutableArray *views = [NSMutableArray array];
    MTKView *source = (MTKView *)driver.contentView;
    source.framebufferOnly = overlay_count == 1 && overlay_framebuffer_only;
    for (i32 i = 1; i < overlay_count; ++i) {
        NSWindow *window = [[[driver class] alloc] initWithContentRect:overlay_screen(i).frame
                     styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        window.releasedWhenClosed = NO;
        window.hasShadow = NO;
        window.backgroundColor = NSColor.blackColor;
        window.collectionBehavior = driver.collectionBehavior;
        window.level = driver.level;
        window.acceptsMouseMovedEvents = YES;
        // Reuse the host's input responder without installing a second frame callback.
        MTKView *mirror = [[[source class] alloc] initWithFrame:window.contentView.bounds device:source.device];
        mirror.paused = YES;
        mirror.autoResizeDrawable = NO;
        mirror.framebufferOnly = NO;
        mirror.colorPixelFormat = source.colorPixelFormat;
        mirror.allowedTouchTypes = source.allowedTouchTypes;
        ((CAMetalLayer *)mirror.layer).displaySyncEnabled = NO;
        [window.contentView addSubview:mirror];
        [outputs addObject:window];
        [views addObject:mirror];
    }
    overlay_windows = outputs;
    overlay_mirrors = views;
    gpu_metal_set_mirrors(views.count ? (__bridge void *)views : NULL);
    overlay_place_windows(driver);
}

void desktop_overlay_displays(view *v, ns_bool enabled) {
    if (!v || !v->native_window) return;
    NSWindow *driver = (__bridge NSWindow *)v->native_window;
    MTKView *source = (MTKView *)driver.contentView;
    if (enabled) {
        if (overlay_display_observer || ![source isKindOfClass:MTKView.class]) return;
        overlay_framebuffer_only = source.framebufferOnly;
        overlay_rebuild(driver);
        overlay_display_observer = [NSNotificationCenter.defaultCenter
            addObserverForName:NSApplicationDidChangeScreenParametersNotification object:nil
            queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
                (void)note;
                if (overlay_display_observer) overlay_rebuild(driver);
            }];
    } else if (overlay_display_observer) {
        [NSNotificationCenter.defaultCenter removeObserver:overlay_display_observer];
        overlay_display_observer = nil;
        gpu_metal_set_mirrors(NULL);
        source.framebufferOnly = overlay_framebuffer_only;
        for (NSWindow *window in overlay_windows) [window orderOut:nil];
        overlay_windows = nil;
        overlay_mirrors = nil;
        overlay_screens = nil;
        free(overlay_displays);
        overlay_displays = NULL;
        overlay_count = 0;
    }
}

i32 desktop_overlay_display_count(void) { return overlay_count; }
desktop_viewport *desktop_overlay_viewport(i32 slot) {
    static desktop_viewport result;
    result = (desktop_viewport){0};
    if (!overlay_count) return &result;
    if (slot == -1) slot = overlay_pointer_display();
    NSPoint mouse = NSEvent.mouseLocation;
    if (slot == -2) {
        result = overlay_pixel_rect(overlay_canvas, overlay_canvas, mouse, overlay_canvas_scale);
    } else if (slot >= 0 && slot < overlay_count) {
        NSScreen *screen = overlay_screen(slot);
        result = overlay_pixel_rect(overlay_canvas, screen.frame, mouse, screen.backingScaleFactor);
    }
    return &result;
}
f32 desktop_overlay_canvas_scale(i32 slot) {
    if (slot < 0 || slot >= overlay_count) return 1.0f;
    return (f32)(overlay_screen(slot).backingScaleFactor / overlay_canvas_scale);
}
void desktop_overlay_begin_display(i32 slot) {
    if (desktop_display_id(overlay_displays, overlay_count, slot)) gpu_metal_begin_display(slot);
}
u64 desktop_overlay_display_id(i32 slot) {
    if (slot == -1) slot = overlay_pointer_display();
    return desktop_display_id(overlay_displays, overlay_count, slot);
}
void desktop_overlay_present_display(i32 slot) {
    if (slot > 0 && desktop_overlay_display_id(slot)) gpu_metal_present_mirror(slot - 1);
}

ns_bool desktop_overlay_display_visible(view *v) {
    if (overlay_count) return overlay_displays[overlay_pointer_display()].visible;
    return v && v->native_window && [(__bridge NSWindow *)v->native_window isVisible];
}

void desktop_overlay_alpha(view *v, u64 window, f32 alpha) {
    if (!v || !v->native_window) return;
    NSWindow *driver = (__bridge NSWindow *)v->native_window;
    f32 a = alpha < 0.0f ? 0.0f : (alpha > 1.0f ? 1.0f : alpha);
    if (a >= 0.999f || !overlay_count) {
        driver.alphaValue = a >= 0.999f ? 1.0 : a;
        if (a >= 0.999f) {
            for (NSWindow *w in overlay_windows) w.alphaValue = 1.0;
            if (overlay_pending_activate) {
                overlay_pending_activate = NO;
                if (driver.isVisible) {
                    [NSApp activateIgnoringOtherApps:YES];
                    [driver makeKeyAndOrderFront:nil];
                    if (overlay_fullscreen) overlay_cover(driver);
                }
            }
        }
        return;
    }
    if (!window) {
        driver.alphaValue = a;
        for (i32 i = 1; i < overlay_count; ++i) {
            if (overlay_displays[i].visible) overlay_windows[i - 1].alphaValue = a;
        }
        return;
    }
    i32 target = overlay_window_display(window);
    if (target == 0) {
        driver.alphaValue = a;
    } else if (target > 0 && target < overlay_count) {
        overlay_windows[target - 1].alphaValue = a;
    }
}

ns_bool desktop_overlay_set_display(view *v, u64 window, ns_bool visible) {
    if (!overlay_count) {
        desktop_overlay_visible(v, visible);
        return visible;
    }
    NSWindow *driver = (__bridge NSWindow *)v->native_window;
    i32 target = overlay_window_display(window);
    uintptr_t display = overlay_displays[target].id;
    desktop_display_set(overlay_displays, overlay_count, target, visible);
    overlay_place_windows(driver);
    if (!overlay_displays[0].visible || (visible && overlay_displays[0].id == display)) {
        desktop_overlay_visible(v, visible);
    } else if (visible) {
        desktop_close_permission_helper();
        [NSApp unhide:nil];
        [NSApp activateIgnoringOtherApps:YES];
        [overlay_windows[target - 1] makeKeyAndOrderFront:nil];
    }
    if (!visible && overlay_displays[0].visible) {
        driver.alphaValue = 1.0;
    }
    return overlay_displays[0].visible;
}

static BOOL overlay_transparent_active = NO;
static __weak NSWindow *overlay_transparent_window = nil;
static id overlay_screen_observer = nil;
static BOOL has_saved_window = NO;
static NSRect saved_frame;
static NSWindowStyleMask saved_style;
static NSWindowCollectionBehavior saved_behavior;
static NSSize saved_min_size;
static NSColor *saved_bg = nil;
static MTLClearColor saved_clear;

static void overlay_fit_screen(NSWindow *window) {
    if (!window) return;
    NSScreen *screen = window.screen ?: NSScreen.mainScreen ?: NSScreen.screens.firstObject;
    if (!screen) return;
    NSRect visible = screen.visibleFrame;
    if (!NSEqualRects(window.frame, visible)) {
        [window setFrame:visible display:YES];
    }
}

void desktop_overlay_transparent(view *v, ns_bool enabled) {
    if (!v || !v->native_window) return;
    NSWindow *window = (__bridge NSWindow *)v->native_window;
    MTKView *surface = [window.contentView isKindOfClass:MTKView.class] ? (MTKView *)window.contentView : nil;
    if (!has_saved_window) {
        saved_frame = window.frame;
        saved_style = window.styleMask;
        saved_behavior = window.collectionBehavior;
        saved_min_size = window.contentMinSize;
        saved_bg = window.backgroundColor;
        saved_clear = surface ? surface.clearColor : MTLClearColorMake(0.012, 0.012, 0.012, 1.0);
        has_saved_window = YES;
    }
    if (enabled) {
        if (!overlay_transparent_active) {
            saved_frame = window.frame;
        }
        overlay_transparent_active = YES;
        overlay_transparent_window = window;
        if (!overlay_screen_observer) {
            overlay_screen_observer = [NSNotificationCenter.defaultCenter
                addObserverForName:NSApplicationDidChangeScreenParametersNotification
                            object:nil
                             queue:NSOperationQueue.mainQueue
                        usingBlock:^(NSNotification *note) {
                            (void)note;
                            if (overlay_transparent_active && overlay_transparent_window) {
                                overlay_fit_screen(overlay_transparent_window);
                            }
                        }];
        }
        if (window.keyWindow) [window resignKeyWindow];
        window.ignoresMouseEvents = YES;
        window.styleMask = NSWindowStyleMaskBorderless;
        window.contentMinSize = NSMakeSize(1, 1);
        window.level = NSFloatingWindowLevel;
        window.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorTransient | NSWindowCollectionBehaviorIgnoresCycle;
        window.opaque = NO;
        window.hasShadow = NO;
        window.backgroundColor = NSColor.clearColor;
        if (surface) {
            surface.clearColor = MTLClearColorMake(0, 0, 0, 0);
            surface.layer.opaque = NO;
        }
        overlay_fit_screen(window);
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [window orderFrontRegardless];
    } else {
        overlay_transparent_active = NO;
        overlay_transparent_window = nil;
        window.ignoresMouseEvents = NO;
        window.styleMask = saved_style;
        if (saved_style & NSWindowStyleMaskFullSizeContentView) {
            window.titlebarAppearsTransparent = YES;
            window.titleVisibility = NSWindowTitleHidden;
        }
        window.contentMinSize = (saved_min_size.width > 1 && saved_min_size.height > 1) ? saved_min_size : NSMakeSize(830, 610);
        window.level = NSNormalWindowLevel;
        window.collectionBehavior = saved_behavior;
        window.opaque = YES;
        window.hasShadow = YES;
        window.backgroundColor = saved_bg ?: [NSColor colorWithSRGBRed:0.012 green:0.012 blue:0.012 alpha:1.0];
        if (surface) {
            surface.clearColor = saved_clear;
            surface.layer.opaque = YES;
        }
        if (!NSIsEmptyRect(saved_frame)) {
            [window setFrame:saved_frame display:YES];
        }
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        [NSApp activateIgnoringOtherApps:YES];
        [window makeKeyAndOrderFront:nil];
        [window makeMainWindow];
        if (surface) [window makeFirstResponder:surface];
    }
}

void desktop_overlay_passthrough(view *v, ns_bool passthrough) {
    if (!v || !v->native_window) return;
    NSWindow *window = (__bridge NSWindow *)v->native_window;
    BOOL ignore = passthrough ? YES : NO;
    if (window.ignoresMouseEvents != ignore) {
        window.ignoresMouseEvents = ignore;
    }
}

f64 desktop_pointer_x(view *v) {
    if (!v || !v->native_window) return v ? v->mouse_x : 0.0;
    NSWindow *window = (__bridge NSWindow *)v->native_window;
    NSPoint p = NSEvent.mouseLocation;
    NSRect cr = [window contentRectForFrameRect:window.frame];
    return (f64)(p.x - cr.origin.x);
}

f64 desktop_pointer_y(view *v) {
    if (!v || !v->native_window) return v ? v->mouse_y : 0.0;
    NSWindow *window = (__bridge NSWindow *)v->native_window;
    NSPoint p = NSEvent.mouseLocation;
    NSRect cr = [window contentRectForFrameRect:window.frame];
    return (f64)(cr.size.height - (p.y - cr.origin.y));
}

static BOOL close_intercept_enabled = NO;
static BOOL close_requested = NO;

@interface NSDesktopCloseProxy : NSObject <NSWindowDelegate>
@property(nonatomic, weak) id<NSWindowDelegate> innerDelegate;
@end

@implementation NSDesktopCloseProxy
- (BOOL)windowShouldClose:(NSWindow *)sender {
    if (close_intercept_enabled) {
        close_requested = YES;
        return NO;
    }
    if ([self.innerDelegate respondsToSelector:@selector(windowShouldClose:)]) {
        return [self.innerDelegate windowShouldClose:sender];
    }
    return YES;
}
- (BOOL)respondsToSelector:(SEL)selector {
    return [super respondsToSelector:selector] || [self.innerDelegate respondsToSelector:selector];
}
- (id)forwardingTargetForSelector:(SEL)selector {
    if ([self.innerDelegate respondsToSelector:selector]) return self.innerDelegate;
    return [super forwardingTargetForSelector:selector];
}
@end

static NSDesktopCloseProxy *close_proxy = nil;

void desktop_window_close_intercept(view *v, ns_bool enabled) {
    close_intercept_enabled = enabled ? YES : NO;
    if (!v || !v->native_window) return;
    NSWindow *window = (__bridge NSWindow *)v->native_window;
    if (![window.delegate isKindOfClass:NSDesktopCloseProxy.class]) {
        close_proxy = [NSDesktopCloseProxy new];
        close_proxy.innerDelegate = window.delegate;
        window.delegate = close_proxy;
    }
}

ns_bool desktop_take_close_request(void) {
    ns_bool requested = close_requested ? true : false;
    close_requested = NO;
    return requested;
}

static NSStatusItem *status_item = nil;
static NSString *last_status_items = nil;
static i32 status_picked = -1;

@interface NSDesktopStatusTarget : NSObject
- (void)picked:(NSMenuItem *)sender;
@end

@implementation NSDesktopStatusTarget
- (void)picked:(NSMenuItem *)sender {
    status_picked = (i32)sender.tag;
}
@end

static NSDesktopStatusTarget *status_target = nil;

void desktop_status_menu(const char *title, const char *items) {
    if (!title || !title[0]) {
        if (status_item) {
            [NSStatusBar.systemStatusBar removeStatusItem:status_item];
            status_item = nil;
        }
        last_status_items = nil;
        return;
    }
    if (!status_target) status_target = [NSDesktopStatusTarget new];
    if (!status_item) {
        status_item = [NSStatusBar.systemStatusBar statusItemWithLength:NSVariableStatusItemLength];
    }
    NSString *titleStr = [NSString stringWithUTF8String:title] ?: @"";
    if (![status_item.button.title isEqualToString:titleStr]) {
        status_item.button.title = titleStr;
    }
    NSString *itemsStr = items ? ([NSString stringWithUTF8String:items] ?: @"") : @"";
    if (!status_item.menu || ![last_status_items isEqualToString:itemsStr]) {
        last_status_items = [itemsStr copy];
        NSMenu *menu = [NSMenu new];
        menu.autoenablesItems = NO;
        NSArray<NSString *> *lines = [itemsStr componentsSeparatedByString:@"\n"];
        for (NSUInteger idx = 0; idx < lines.count; idx++) {
            NSString *line = lines[idx];
            if ([line isEqualToString:@"-"]) {
                [menu addItem:NSMenuItem.separatorItem];
                continue;
            }
            BOOL checked = NO;
            BOOL disabled = NO;
            while (line.length > 0) {
                unichar ch = [line characterAtIndex:0];
                if (ch == '*') { checked = YES; line = [line substringFromIndex:1]; }
                else if (ch == '~') { disabled = YES; line = [line substringFromIndex:1]; }
                else break;
            }
            if (!line.length) continue;
            NSMenuItem *item = [menu addItemWithTitle:line action:@selector(picked:) keyEquivalent:@""];
            item.target = status_target;
            item.tag = (NSInteger)idx;
            item.state = checked ? NSControlStateValueOn : NSControlStateValueOff;
            item.enabled = !disabled;
        }
        status_item.menu = menu;
    }
}

i32 desktop_take_status_menu(void) {
    i32 picked = status_picked;
    status_picked = -1;
    return picked;
}

ns_bool desktop_reduce_motion(void) {
    return NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion ? true : false;
}
