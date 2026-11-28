#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>
#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudio/CoreAudio.h>
#import <CoreMedia/CoreMedia.h>
#import <VideoToolbox/VideoToolbox.h>
#import <CoreVideo/CoreVideo.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreGraphics/CoreGraphics.h>

#include "platform.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <thread>
#include <unistd.h>


// ---------- window capture (ScreenCaptureKit) ----------
// Objective-C class kept outside `namespace plat` (ObjC declarations cannot live inside a C++ namespace).
API_AVAILABLE(macos(13.0))
@interface VSWinCap : NSObject <SCStreamOutput, SCStreamDelegate> {
  @public
    SCStream* stream;
    std::function<void(FramePtr)> cb;
    AudioRing* ring;
    std::atomic<bool> running;
    std::atomic<bool> stopped;
    dispatch_queue_t vq, aq;
}
@end

@implementation VSWinCap
- (void)stream:(SCStream*)s didOutputSampleBuffer:(CMSampleBufferRef)sb ofType:(SCStreamOutputType)type {
    if (stopped || !CMSampleBufferIsValid(sb)) return;
    if (type == SCStreamOutputTypeScreen) {
        CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sb, false);
        if (atts && CFArrayGetCount(atts)) {
            NSDictionary* d = (__bridge NSDictionary*)CFArrayGetValueAtIndex(atts, 0);
            NSNumber* st = d[SCStreamFrameInfoStatus];
            if (st && st.integerValue != SCFrameStatusComplete) return;  // idle / blank / suspended frames carry no new pixels
        }
        CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
        if (!pb) return;
        CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        const int w = int(CVPixelBufferGetWidth(pb)), h = int(CVPixelBufferGetHeight(pb));
        const uint8_t* base = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(pb));
        const size_t stride = CVPixelBufferGetBytesPerRow(pb);
        constexpr int W = 1920, H = 1080;
        auto f = std::make_shared<Frame>(W, H);
        uint32_t* dst = reinterpret_cast<uint32_t*>(f->px.data());
        std::fill(dst, dst + size_t(W) * H, 0xFF000000u);                    // opaque black letterbox
        const int cw = std::min(w, W), ch = std::min(h, H), ox = (W - cw) / 2, oy = (H - ch) / 2;
        for (int y = 0; y < ch; y++) {
            const uint32_t* s32 = reinterpret_cast<const uint32_t*>(base + size_t(y) * stride);
            uint32_t* d32 = dst + size_t(oy + y) * W + ox;
            for (int x = 0; x < cw; x++) d32[x] = s32[x] | 0xFF000000u;       // window pixels, forced opaque
        }
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        if (cb) cb(std::move(f));
    } else if (type == SCStreamOutputTypeAudio) {
        CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
        const AudioStreamBasicDescription* asbd = fd ? CMAudioFormatDescriptionGetStreamBasicDescription(fd) : nullptr;
        if (!asbd || !(asbd->mFormatFlags & kAudioFormatFlagIsFloat) || asbd->mSampleRate <= 0) return;
        size_t sz = 0;
        CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(sb, &sz, nullptr, 0, nullptr, nullptr, 0, nullptr);
        if (!sz) return;
        std::vector<uint8_t> raw(sz);
        auto* abl = reinterpret_cast<AudioBufferList*>(raw.data());
        CMBlockBufferRef bb = nullptr;
        if (CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(sb, nullptr, abl, sz, nullptr, nullptr, kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &bb) != noErr) return;
        const int frames = int(CMSampleBufferGetNumSamples(sb));
        const bool planar = asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved;
        const float *c0 = nullptr, *c1 = nullptr; int step = 1;
        if (planar && abl->mNumberBuffers >= 1) { c0 = static_cast<const float*>(abl->mBuffers[0].mData); c1 = abl->mNumberBuffers > 1 ? static_cast<const float*>(abl->mBuffers[1].mData) : c0; }
        else if (!planar && abl->mNumberBuffers >= 1) { const int ch = std::max<int>(1, abl->mBuffers[0].mNumberChannels); c0 = static_cast<const float*>(abl->mBuffers[0].mData); c1 = ch > 1 ? c0 + 1 : c0; step = ch; }
        if (c0 && c1 && ring && frames > 0) {
            const int outN = int(int64_t(frames) * kRate / int64_t(asbd->mSampleRate));
            std::lock_guard<std::mutex> g(ring->m);
            for (int i = 0; i < outN; i++) {
                const int j = std::min(frames - 1, int(int64_t(i) * int64_t(asbd->mSampleRate) / kRate));
                ring->push(c0[size_t(j) * step], c1[size_t(j) * step]);
            }
        }
        if (bb) CFRelease(bb);
    }
}
- (void)stream:(SCStream*)s didStopWithError:(NSError*)error {
    running = false;
    NSLog(@"Vectis window capture stopped: %@", error.localizedDescription);
}
@end

namespace plat {

// ---------- main loop ----------
void runMainLoop() {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        // Keep timers/rendering at full speed even though we have no visible UI (no App Nap).
        [[NSProcessInfo processInfo] beginActivityWithOptions:(NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical)
                                                       reason:@"Vectis Studio live video"];
        [NSApp run];
    }
}

}  // namespace plat

@interface VectisApp : NSObject <NSApplicationDelegate, NSWindowDelegate, WKUIDelegate, WKNavigationDelegate>
@property (strong) NSWindow* window;
@property (strong) WKWebView* web;
@property (copy) NSString* url;
@property (copy) NSString* projects;
@property BOOL windowMode;
@end
static std::function<std::string()> g_quitWarning;
@implementation VectisApp
- (void)buildWindow {
    NSRect vis = NSScreen.mainScreen.visibleFrame;
    NSRect r = NSMakeRect(0, 0, MIN(1560, vis.size.width - 40), MIN(1040, vis.size.height - 40));
    self.window = [[NSWindow alloc] initWithContentRect:r
        styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable)
        backing:NSBackingStoreBuffered defer:NO];
    self.window.title = @"Vectis Studio";
    self.window.releasedWhenClosed = NO;
    self.window.delegate = self;
    self.window.minSize = NSMakeSize(960, 600);
    self.window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    self.window.backgroundColor = [NSColor colorWithRed:0.043 green:0.043 blue:0.051 alpha:1];
    WKWebViewConfiguration* cfg = [WKWebViewConfiguration new];
    self.web = [[WKWebView alloc] initWithFrame:r configuration:cfg];
    self.web.UIDelegate = self; self.web.navigationDelegate = self;
    self.web.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [self.web setValue:@NO forKey:@"drawsBackground"];
    self.window.contentView = self.web;
    // Fit the whole control surface on smaller screens unless the user chose a zoom
    NSNumber* z = [[NSUserDefaults standardUserDefaults] objectForKey:@"pageZoom"];
    double zoom = z ? z.doubleValue : MAX(0.6, MIN(1.0, floor((vis.size.height - 60) / 1290.0 * 20) / 20));
    self.web.pageZoom = zoom;
    if (![self.window setFrameUsingName:@"Vectis Studio Main"]) [self.window center];
    [self.window setFrameAutosaveName:@"Vectis Studio Main"];
    [self.web loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:self.url]]];
}
- (void)showWindow:(id)s {
    if (!self.window) [self buildWindow];
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}
- (void)openUI:(id)s { if (self.windowMode) [self showWindow:nil]; else [self openBrowser:nil]; }
- (void)openBrowser:(id)s { [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:self.url]]; }
- (void)showProjects:(id)s {
    [[NSFileManager defaultManager] createDirectoryAtPath:self.projects withIntermediateDirectories:YES attributes:nil error:nil];
    [[NSWorkspace sharedWorkspace] openURL:[NSURL fileURLWithPath:self.projects isDirectory:YES]];
}
- (void)reloadPage:(id)s { [self.web reloadFromOrigin]; }
- (void)setZoom:(double)z { z = MAX(0.5, MIN(2.0, z)); self.web.pageZoom = z; [[NSUserDefaults standardUserDefaults] setDouble:z forKey:@"pageZoom"]; }
- (void)zoomIn:(id)s { [self setZoom:self.web.pageZoom + 0.1]; }
- (void)zoomOut:(id)s { [self setZoom:self.web.pageZoom - 0.1]; }
- (void)zoomReset:(id)s { [self setZoom:1.0]; }
- (void)quit:(id)s { [NSApp terminate:nil]; }
// Closing the window keeps the engine (and the NDI output) running; Dock click or the menu-bar item brings it back.
- (BOOL)applicationShouldHandleReopen:(NSApplication*)app hasVisibleWindows:(BOOL)f { if (self.windowMode) [self showWindow:nil]; return YES; }
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)a { return NO; }
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)a {
    std::string warn = g_quitWarning ? g_quitWarning() : "";
    if (!warn.empty()) {
        NSAlert* al = [NSAlert new];
        al.messageText = @"Quit Vectis Studio?";
        al.informativeText = [NSString stringWithUTF8String:warn.c_str()];
        [al addButtonWithTitle:@"Keep Running"]; [al addButtonWithTitle:@"Quit"];
        if ([al runModal] == NSAlertFirstButtonReturn) return NSTerminateCancel;
    }
    _exit(0);  // engine threads are detached; skip static teardown
}
// JavaScript dialogs used by the control surface (prompt / confirm / alert)
- (void)webView:(WKWebView*)w runJavaScriptAlertPanelWithMessage:(NSString*)m initiatedByFrame:(WKFrameInfo*)f completionHandler:(void (^)(void))done {
    NSAlert* a = [NSAlert new]; a.messageText = m; [a runModal]; done();
}
- (void)webView:(WKWebView*)w runJavaScriptConfirmPanelWithMessage:(NSString*)m initiatedByFrame:(WKFrameInfo*)f completionHandler:(void (^)(BOOL))done {
    NSAlert* a = [NSAlert new]; a.messageText = m; [a addButtonWithTitle:@"OK"]; [a addButtonWithTitle:@"Cancel"]; done([a runModal] == NSAlertFirstButtonReturn);
}
- (void)webView:(WKWebView*)w runJavaScriptTextInputPanelWithPrompt:(NSString*)p defaultText:(NSString*)d initiatedByFrame:(WKFrameInfo*)f completionHandler:(void (^)(NSString*))done {
    NSAlert* a = [NSAlert new]; a.messageText = p; [a addButtonWithTitle:@"OK"]; [a addButtonWithTitle:@"Cancel"];
    NSTextField* tf = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 360, 24)]; tf.stringValue = d ?: @""; a.accessoryView = tf;
    a.window.initialFirstResponder = tf;
    done([a runModal] == NSAlertFirstButtonReturn ? tf.stringValue : nil);
}
// The engine may still be starting when the window opens: retry until the page loads
- (void)webView:(WKWebView*)w didFailProvisionalNavigation:(WKNavigation*)n withError:(NSError*)e {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self.web loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:self.url]]]; });
}
@end

namespace plat {

static VectisApp* g_app = nil;
static NSStatusItem* g_statusItem = nil;
static void ensureApp(int port, const std::string& projectsDir) {
    if (g_app) return;
    g_app = [VectisApp new];
    g_app.url = [NSString stringWithFormat:@"http://127.0.0.1:%d/", port];
    g_app.projects = [NSString stringWithUTF8String:projectsDir.c_str()];
    [NSApp setDelegate:g_app];
}
static NSMenuItem* item(NSMenu* m, NSString* t, SEL a, NSString* k, id target = nil, NSEventModifierFlags mod = NSEventModifierFlagCommand) {
    NSMenuItem* i = [m addItemWithTitle:t action:a keyEquivalent:k]; i.keyEquivalentModifierMask = mod; if (target) i.target = target; return i;
}
void setQuitWarningProvider(std::function<std::string()> f) { g_quitWarning = std::move(f); }
void openURL(const std::string& url) {
    NSString* u = [NSString stringWithUTF8String:url.c_str()];
    dispatch_async(dispatch_get_main_queue(), ^{ [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:u]]; });
}

void installStatusItem(int port, const std::string& projectsDir) {
    std::string pd = projectsDir;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            ensureApp(port, pd);
            g_statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
            NSImage* img = [NSImage imageWithSystemSymbolName:@"video.circle.fill" accessibilityDescription:@"Vectis Studio"];
            NSString* tp = [[NSBundle mainBundle] pathForResource:@"StatusIcon" ofType:@"png"];   // the logo's "V" as a template image
            NSImage* tpl = tp ? [[NSImage alloc] initWithContentsOfFile:tp] : nil;
            if (tpl) { tpl.size = NSMakeSize(18, 18); [tpl setTemplate:YES]; img = tpl; }
            if (img) g_statusItem.button.image = img; else g_statusItem.button.title = @"Vectis";
            NSMenu* m = [NSMenu new];
            NSMenuItem* head = [m addItemWithTitle:@"Vectis Studio is running" action:nil keyEquivalent:@""]; head.enabled = NO;
            [m addItem:[NSMenuItem separatorItem]];
            item(m, @"Show Window", @selector(openUI:), @"", g_app, 0);
            item(m, @"Open in Browser", @selector(openBrowser:), @"", g_app, 0);
            item(m, @"Show Projects Folder", @selector(showProjects:), @"", g_app, 0);
            [m addItem:[NSMenuItem separatorItem]];
            item(m, @"Quit Vectis Studio", @selector(quit:), @"", g_app, 0);
            g_statusItem.menu = m;
        }
    });
}

void showMainWindow(const std::string& url) {
    (void)url;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            if (!g_app) return;
            g_app.windowMode = YES;
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];   // Dock icon + menu bar
            // ---- menus ----
            NSMenu* bar = [NSMenu new]; NSApp.mainMenu = bar;
            NSMenu* appM = [NSMenu new]; [bar addItemWithTitle:@"" action:nil keyEquivalent:@""].submenu = appM;
            item(appM, @"About Vectis Studio", @selector(orderFrontStandardAboutPanel:), @"");
            [appM addItem:[NSMenuItem separatorItem]];
            item(appM, @"Hide Vectis Studio", @selector(hide:), @"h");
            item(appM, @"Hide Others", @selector(hideOtherApplications:), @"h", nil, NSEventModifierFlagCommand | NSEventModifierFlagOption);
            [appM addItem:[NSMenuItem separatorItem]];
            item(appM, @"Quit Vectis Studio", @selector(quit:), @"q", g_app);
            NSMenu* edit = [[NSMenu alloc] initWithTitle:@"Edit"]; [bar addItemWithTitle:@"Edit" action:nil keyEquivalent:@""].submenu = edit;
            item(edit, @"Undo", @selector(undo:), @"z"); item(edit, @"Redo", @selector(redo:), @"Z");
            [edit addItem:[NSMenuItem separatorItem]];
            item(edit, @"Cut", @selector(cut:), @"x"); item(edit, @"Copy", @selector(copy:), @"c");
            item(edit, @"Paste", @selector(paste:), @"v"); item(edit, @"Select All", @selector(selectAll:), @"a");
            NSMenu* view = [[NSMenu alloc] initWithTitle:@"View"]; [bar addItemWithTitle:@"View" action:nil keyEquivalent:@""].submenu = view;
            item(view, @"Zoom In", @selector(zoomIn:), @"=", g_app); item(view, @"Zoom Out", @selector(zoomOut:), @"-", g_app);
            item(view, @"Actual Size", @selector(zoomReset:), @"0", g_app);
            [view addItem:[NSMenuItem separatorItem]];
            item(view, @"Reload Control Surface", @selector(reloadPage:), @"r", g_app);
            item(view, @"Open in Browser", @selector(openBrowser:), @"", g_app, 0);
            item(view, @"Show Projects Folder", @selector(showProjects:), @"", g_app, 0);
            [view addItem:[NSMenuItem separatorItem]];
            item(view, @"Enter Full Screen", @selector(toggleFullScreen:), @"f", nil, NSEventModifierFlagCommand | NSEventModifierFlagControl);
            NSMenu* win = [[NSMenu alloc] initWithTitle:@"Window"]; [bar addItemWithTitle:@"Window" action:nil keyEquivalent:@""].submenu = win;
            item(win, @"Minimize", @selector(performMiniaturize:), @"m"); item(win, @"Zoom", @selector(performZoom:), @"");
            item(win, @"Show Vectis Studio", @selector(showWindow:), @"1", g_app);
            NSApp.windowsMenu = win;
            [g_app showWindow:nil];
        }
    });
}

// ---------- file dialog ----------
std::vector<std::string> pickFiles(const std::string& kind, bool multiple) {
    __block std::vector<std::string> out;
    std::string k = kind;
    dispatch_sync(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            [NSApp activateIgnoringOtherApps:YES];
            NSOpenPanel* p = [NSOpenPanel openPanel];
            p.allowsMultipleSelection = multiple;
            p.canChooseDirectories = NO;
            if (k == "video") p.allowedContentTypes = @[UTTypeMovie, UTTypeAudio, UTTypeMPEG4Movie, UTTypeQuickTimeMovie];
            else if (k == "audio") p.allowedContentTypes = @[UTTypeAudio];
            else if (k == "image") p.allowedContentTypes = @[UTTypeImage];
            else if (k == "html") p.allowedContentTypes = @[UTTypeHTML];
            else if (k == "project") {
                p.allowedContentTypes = @[[UTType typeWithFilenameExtension:@"vectis"], [UTType typeWithFilenameExtension:@"ndivs"]];   // .ndivs = projects from before the rename
                NSString* d = [NSHomeDirectory() stringByAppendingPathComponent:@"Documents/Vectis Studio Projects"];
                p.directoryURL = [NSURL fileURLWithPath:d isDirectory:YES];
            }
            if ([p runModal] == NSModalResponseOK)
                for (NSURL* u in p.URLs) out.push_back(u.path.UTF8String);
        }
    });
    return out;
}

std::string saveFile(const std::string& suggestedName, const std::string& ext, const std::string& dir) {
    __block std::string out;
    std::string n = suggestedName, e = ext, d = dir;
    dispatch_sync(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            [NSApp activateIgnoringOtherApps:YES];
            NSSavePanel* p = [NSSavePanel savePanel];
            p.nameFieldStringValue = [NSString stringWithUTF8String:n.c_str()];
            p.directoryURL = [NSURL fileURLWithPath:[NSString stringWithUTF8String:d.c_str()] isDirectory:YES];
            p.allowedContentTypes = @[[UTType typeWithFilenameExtension:[NSString stringWithUTF8String:e.c_str()]]];
            p.canCreateDirectories = YES;
            if ([p runModal] == NSModalResponseOK) out = p.URL.path.UTF8String;
        }
    });
    return out;
}

HttpResult httpGet(const std::string& url, const std::string& user, const std::string& pass, int timeoutSec) {
    __block HttpResult out;
    @autoreleasepool {
        NSURL* u = [NSURL URLWithString:[NSString stringWithUTF8String:url.c_str()]];
        if (!u) { out.err = "bad URL"; return out; }
        NSMutableURLRequest* r = [NSMutableURLRequest requestWithURL:u cachePolicy:NSURLRequestReloadIgnoringLocalCacheData timeoutInterval:timeoutSec];
        if (!user.empty()) {
            NSString* cred = [NSString stringWithFormat:@"%s:%s", user.c_str(), pass.c_str()];
            NSString* b64 = [[cred dataUsingEncoding:NSUTF8StringEncoding] base64EncodedStringWithOptions:0];
            [r setValue:[@"Basic " stringByAppendingString:b64] forHTTPHeaderField:@"Authorization"];
        }
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [[[NSURLSession sharedSession] dataTaskWithRequest:r completionHandler:^(NSData* d, NSURLResponse* resp, NSError* e) {
            if (e) out.err = e.localizedDescription.UTF8String;
            if ([resp isKindOfClass:[NSHTTPURLResponse class]]) out.status = int([(NSHTTPURLResponse*)resp statusCode]);
            if (d) out.body.assign(static_cast<const char*>(d.bytes), d.length);
            dispatch_semaphore_signal(sem);
        }] resume];
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, int64_t(timeoutSec + 5) * NSEC_PER_SEC));
    }
    return out;
}

// ---------- images ----------
FramePtr loadImage(const std::string& path, int targetW) {
    @autoreleasepool {
        NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
        CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)url, nullptr);
        if (!src) return nullptr;
        CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, nullptr);
        CFRelease(src);
        if (!img) return nullptr;
        int w = int(CGImageGetWidth(img)), h = int(CGImageGetHeight(img));
        int tw = targetW > 0 ? targetW : w;
        int th = targetW > 0 ? std::max(1, int(double(h) * tw / w)) : h;
        auto f = std::make_shared<Frame>(tw, th);
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef cg = CGBitmapContextCreate(f->px.data(), tw, th, 8, size_t(tw) * 4, cs,
                                                kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
        CGContextSetInterpolationQuality(cg, kCGInterpolationHigh);
        CGContextDrawImage(cg, CGRectMake(0, 0, tw, th), img);
        CGContextRelease(cg); CGColorSpaceRelease(cs); CGImageRelease(img);
        return f;
    }
}

// ---------- offscreen web pages ----------
struct WebCtx {
    WKWebView* view = nil;
    NSWindow* win = nil;
    NSTimer* timer = nil;
    std::function<void(FramePtr)> cb;
    int w = 0, h = 0;
    bool busy = false, alive = true;
};
static std::map<int, std::shared_ptr<WebCtx>> g_web;  // main thread only
static std::atomic<int> g_webDiv[16];                  // capture every Nth 30 Hz tick (1 = 30 fps)
static std::atomic<int> g_webTick[16];
void webSetRate(int id, int fps) { if (id >= 0 && id < 16) g_webDiv[id] = std::max(1, 30 / std::clamp(fps, 1, 30)); }

static void webStopMain(int id) {
    auto it = g_web.find(id);
    if (it == g_web.end()) return;
    auto c = it->second;
    c->alive = false;
    [c->timer invalidate];
    [c->view stopLoading];
    [c->win orderOut:nil];
    c->win.contentView = nil;
    g_web.erase(it);
}

void webStop(int id) { dispatch_async(dispatch_get_main_queue(), ^{ webStopMain(id); }); }

void webStart(int id, const std::string& target, int w, int h, bool transparent, std::function<void(FramePtr)> cb) {
    std::string t = target;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            webStopMain(id);
            auto c = std::make_shared<WebCtx>();
            c->cb = cb; c->w = w; c->h = h;
            if (id >= 0 && id < 16) { g_webDiv[id] = 1; g_webTick[id] = 0; }
            NSRect r = NSMakeRect(0, 0, w, h);
            WKWebViewConfiguration* cfg = [WKWebViewConfiguration new];
            cfg.mediaTypesRequiringUserActionForPlayback = WKAudiovisualMediaTypeNone;
            c->view = [[WKWebView alloc] initWithFrame:r configuration:cfg];
            if (transparent) [c->view setValue:@NO forKey:@"drawsBackground"];
            c->win = [[NSWindow alloc] initWithContentRect:r styleMask:NSWindowStyleMaskBorderless
                                                   backing:NSBackingStoreBuffered defer:NO];
            c->win.releasedWhenClosed = NO;
            c->win.opaque = NO;
            c->win.backgroundColor = NSColor.clearColor;
            c->win.hasShadow = NO;
            c->win.ignoresMouseEvents = YES;
            c->win.alphaValue = 0.01;  // effectively invisible, but still "on screen" so WebKit keeps animating
            c->win.level = NSNormalWindowLevel - 1;
            c->win.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorStationary |
                                        NSWindowCollectionBehaviorIgnoresCycle | NSWindowCollectionBehaviorTransient;
            c->win.contentView = c->view;
            [c->win setFrameOrigin:NSMakePoint(0, 0)];
            [c->win orderFrontRegardless];

            NSString* ns = [NSString stringWithUTF8String:t.c_str()];
            if ([ns hasPrefix:@"http://"] || [ns hasPrefix:@"https://"]) {
                [c->view loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:ns]]];
            } else {
                NSURL* u = [NSURL fileURLWithPath:ns];
                [c->view loadFileURL:u allowingReadAccessToURL:[u URLByDeletingLastPathComponent]];
            }
            g_web[id] = c;
            std::weak_ptr<WebCtx> weak = c;
            c->timer = [NSTimer scheduledTimerWithTimeInterval:1.0 / 30 repeats:YES block:^(NSTimer*) {
                auto s = weak.lock();
                if (!s || !s->alive || s->busy) return;
                int d = std::max(1, g_webDiv[id].load());
                if (d > 1 && (++g_webTick[id] % d) != 0) return;
                s->busy = true;
                WKSnapshotConfiguration* sc = [WKSnapshotConfiguration new];
                sc.rect = NSMakeRect(0, 0, s->w, s->h);
                sc.snapshotWidth = @(s->w);
                [s->view takeSnapshotWithConfiguration:sc completionHandler:^(NSImage* img, NSError*) {
                    @autoreleasepool {
                        if (img && s->alive) {
                            CGImageRef cg = [img CGImageForProposedRect:nullptr context:nil hints:nil];
                            if (cg) {
                                auto f = std::make_shared<Frame>(s->w, s->h);
                                CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
                                CGContextRef ctx = CGBitmapContextCreate(f->px.data(), s->w, s->h, 8, size_t(s->w) * 4, cs,
                                    kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
                                CGContextDrawImage(ctx, CGRectMake(0, 0, s->w, s->h), cg);
                                CGContextRelease(ctx); CGColorSpaceRelease(cs);
                                s->cb(std::move(f));
                            }
                        }
                        s->busy = false;
                    }
                }];
            }];
            [[NSRunLoop mainRunLoop] addTimer:c->timer forMode:NSRunLoopCommonModes];
        }
    });
}


// ---------- capture devices (cameras, mics) ----------
std::vector<Device> listCameras() {
    std::vector<Device> out;
    @autoreleasepool {
        NSMutableArray* types = [NSMutableArray arrayWithObjects:AVCaptureDeviceTypeBuiltInWideAngleCamera, AVCaptureDeviceTypeExternal, nil];
        if (@available(macOS 13.0, *)) { [types addObject:AVCaptureDeviceTypeDeskViewCamera]; }
        if (@available(macOS 14.0, *)) { [types addObject:AVCaptureDeviceTypeContinuityCamera]; }
        AVCaptureDeviceDiscoverySession* d = [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:types
            mediaType:AVMediaTypeVideo position:AVCaptureDevicePositionUnspecified];
        for (AVCaptureDevice* dev in d.devices) out.push_back({dev.uniqueID.UTF8String, dev.localizedName.UTF8String});
    }
    return out;
}

std::vector<Device> listMics() {
    std::vector<Device> out;
    @autoreleasepool {
        NSMutableArray* types = [NSMutableArray arrayWithObjects:AVCaptureDeviceTypeExternal, nil];
        if (@available(macOS 14.0, *)) [types addObject:AVCaptureDeviceTypeMicrophone];
        AVCaptureDeviceDiscoverySession* d = [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:types
            mediaType:AVMediaTypeAudio position:AVCaptureDevicePositionUnspecified];
        for (AVCaptureDevice* dev in d.devices) out.push_back({dev.uniqueID.UTF8String, dev.localizedName.UTF8String});
    }
    return out;
}

int accessStatus(bool video) {
    switch ([AVCaptureDevice authorizationStatusForMediaType:video ? AVMediaTypeVideo : AVMediaTypeAudio]) {
        case AVAuthorizationStatusNotDetermined: return 0;
        case AVAuthorizationStatusRestricted: return 1;
        case AVAuthorizationStatusDenied: return 2;
        default: return 3;
    }
}

}  // namespace plat

@interface CapDelegate : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate, AVCaptureAudioDataOutputSampleBufferDelegate>
@property (copy) void (^onSample)(CMSampleBufferRef);
@end
@implementation CapDelegate
- (void)captureOutput:(AVCaptureOutput*)o didOutputSampleBuffer:(CMSampleBufferRef)sb fromConnection:(AVCaptureConnection*)c { if (self.onSample) self.onSample(sb); }
@end

namespace plat {

struct CapCtx { AVCaptureSession* session = nil; CapDelegate* del = nil; dispatch_queue_t q = nil; };
static std::mutex g_capMutex;
static std::map<int, CapCtx> g_cams, g_mics;

static void stopCtx(std::map<int, CapCtx>& m, int id) {
    CapCtx c;
    { std::lock_guard<std::mutex> l(g_capMutex); auto it = m.find(id); if (it == m.end()) return; c = it->second; m.erase(it); }
    [c.session stopRunning];
}
void camStop(int id) { stopCtx(g_cams, id); }
void micStop(int id) { stopCtx(g_mics, id); }

static void withAccess(bool video, std::function<void()> go) {
    AVMediaType mt = video ? AVMediaTypeVideo : AVMediaTypeAudio;
    int st = accessStatus(video);
    if (st == 3) { go(); return; }
    if (st == 0) { [AVCaptureDevice requestAccessForMediaType:mt completionHandler:^(BOOL ok) { if (ok) go(); }]; return; }
    std::fprintf(stderr, "%s access denied — enable Vectis Studio in System Settings > Privacy & Security\n", video ? "Camera" : "Microphone");
}

void camStart(int slotId, const std::string& deviceId, std::function<void(FramePtr)> cb) {
    camStop(slotId);
    withAccess(true, [slotId, deviceId, cb] {
        @autoreleasepool {
            AVCaptureDevice* dev = [AVCaptureDevice deviceWithUniqueID:[NSString stringWithUTF8String:deviceId.c_str()]];
            if (!dev) return;
            NSError* err = nil;
            AVCaptureDeviceInput* dIn = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&err];
            if (!dIn) return;
            CapCtx c;
            c.session = [AVCaptureSession new];
            if ([c.session canSetSessionPreset:AVCaptureSessionPreset1920x1080]) c.session.sessionPreset = AVCaptureSessionPreset1920x1080;
            else if ([c.session canSetSessionPreset:AVCaptureSessionPreset1280x720]) c.session.sessionPreset = AVCaptureSessionPreset1280x720;
            if ([c.session canAddInput:dIn]) [c.session addInput:dIn]; else return;
            AVCaptureVideoDataOutput* dOut = [AVCaptureVideoDataOutput new];
            dOut.videoSettings = @{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA)};
            dOut.alwaysDiscardsLateVideoFrames = YES;
            c.del = [CapDelegate new];
            c.q = dispatch_queue_create("vectis.cam", DISPATCH_QUEUE_SERIAL);
            c.del.onSample = ^(CMSampleBufferRef sb) {
                CVImageBufferRef ib = CMSampleBufferGetImageBuffer(sb);
                if (!ib) return;
                CVPixelBufferLockBaseAddress(ib, kCVPixelBufferLock_ReadOnly);
                int w = int(CVPixelBufferGetWidth(ib)), h = int(CVPixelBufferGetHeight(ib));
                size_t stride = CVPixelBufferGetBytesPerRow(ib);
                const uint8_t* base = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(ib));
                auto f = std::make_shared<Frame>(w, h);
                for (int y = 0; y < h; y++) std::memcpy(&f->px[size_t(y) * w * 4], base + y * stride, size_t(w) * 4);
                CVPixelBufferUnlockBaseAddress(ib, kCVPixelBufferLock_ReadOnly);
                cb(std::move(f));
            };
            [dOut setSampleBufferDelegate:c.del queue:c.q];
            if ([c.session canAddOutput:dOut]) [c.session addOutput:dOut]; else return;
            { std::lock_guard<std::mutex> l(g_capMutex); g_cams[slotId] = c; }
            [c.session startRunning];
        }
    });
}

void micStart(int slotId, const std::string& deviceId, AudioRing& ring) {
    micStop(slotId);
    AudioRing* rp = &ring;
    withAccess(false, [slotId, deviceId, rp] {
        @autoreleasepool {
            AVCaptureDevice* dev = [AVCaptureDevice deviceWithUniqueID:[NSString stringWithUTF8String:deviceId.c_str()]];
            if (!dev) return;
            NSError* err = nil;
            AVCaptureDeviceInput* dIn = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&err];
            if (!dIn) return;
            CapCtx c;
            c.session = [AVCaptureSession new];
            if ([c.session canAddInput:dIn]) [c.session addInput:dIn]; else return;
            AVCaptureAudioDataOutput* dOut = [AVCaptureAudioDataOutput new];
            dOut.audioSettings = @{AVFormatIDKey: @(kAudioFormatLinearPCM), AVLinearPCMBitDepthKey: @32, AVLinearPCMIsFloatKey: @YES,
                                  AVLinearPCMIsBigEndianKey: @NO, AVLinearPCMIsNonInterleaved: @NO,
                                  AVSampleRateKey: @(kRate), AVNumberOfChannelsKey: @2};
            c.del = [CapDelegate new];
            c.q = dispatch_queue_create("vectis.mic", DISPATCH_QUEUE_SERIAL);
            c.del.onSample = ^(CMSampleBufferRef sb) {
                CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
                const AudioStreamBasicDescription* asbd = fd ? CMAudioFormatDescriptionGetStreamBasicDescription(fd) : nullptr;
                CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
                if (!asbd || !bb || asbd->mFormatID != kAudioFormatLinearPCM || !(asbd->mFormatFlags & kAudioFormatFlagIsFloat)) return;
                size_t len = CMBlockBufferGetDataLength(bb);
                std::vector<float> d(len / sizeof(float));
                CMBlockBufferCopyDataBytes(bb, 0, len, d.data());
                int ch = int(asbd->mChannelsPerFrame); if (ch < 1) return;
                bool planar = asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved;
                size_t frames = d.size() / ch;
                int outN = int(frames * kRate / std::max(1.0, asbd->mSampleRate));
                std::lock_guard<std::mutex> g(rp->m);
                for (int i = 0; i < outN; i++) {
                    size_t j = std::min(frames - 1, size_t(double(i) * asbd->mSampleRate / kRate));
                    float l = planar ? d[j] : d[j * ch];
                    float r = ch > 1 ? (planar ? d[frames + j] : d[j * ch + 1]) : l;  // mono -> both channels
                    rp->push(l, r);
                }
            };
            [dOut setSampleBufferDelegate:c.del queue:c.q];
            if ([c.session canAddOutput:dOut]) [c.session addOutput:dOut]; else return;
            { std::lock_guard<std::mutex> l(g_capMutex); g_mics[slotId] = c; }
            [c.session startRunning];
        }
    });
}


// ---------- program monitor (audio output) ----------
std::vector<Device> listOutputs() {
    std::vector<Device> out;
    AudioObjectPropertyAddress a = {kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, nullptr, &size) != noErr) return out;
    std::vector<AudioDeviceID> ids(size / sizeof(AudioDeviceID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, nullptr, &size, ids.data()) != noErr) return out;
    for (AudioDeviceID id : ids) {
        AudioObjectPropertyAddress sa = {kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain};
        UInt32 ssz = 0;
        if (AudioObjectGetPropertyDataSize(id, &sa, 0, nullptr, &ssz) != noErr || ssz == 0) continue;  // no output streams
        CFStringRef name = nullptr, uid = nullptr; UInt32 sz = sizeof(CFStringRef);
        AudioObjectPropertyAddress na = {kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        AudioObjectPropertyAddress ua = {kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        if (AudioObjectGetPropertyData(id, &na, 0, nullptr, &sz, &name) != noErr || !name) continue;
        sz = sizeof(CFStringRef);
        if (AudioObjectGetPropertyData(id, &ua, 0, nullptr, &sz, &uid) != noErr || !uid) { CFRelease(name); continue; }
        out.push_back({[(__bridge NSString*)uid UTF8String], [(__bridge NSString*)name UTF8String]});
        CFRelease(name); CFRelease(uid);
    }
    return out;
}

struct Mon {
    AudioQueueRef q = nullptr;
    AudioRing* ring = nullptr;
    std::atomic<float>* vol = nullptr;
    bool primed = false;
};
static Mon* g_outs[2] = {nullptr, nullptr};   // 0 = program monitor, 1 = conference send
static std::mutex g_monMutex;

static void monCallback(void* user, AudioQueueRef q, AudioQueueBufferRef b) {
    Mon* m = static_cast<Mon*>(user);
    const int frames = int(b->mAudioDataBytesCapacity / (2 * sizeof(float)));
    float* d = static_cast<float*>(b->mAudioData);
    const float v = m->vol->load();
    {
        std::lock_guard<std::mutex> g(m->ring->m);
        AudioRing& r = *m->ring;
        // Keep ~100 ms buffered to ride out mixer jitter; re-buffer after an underrun.
        if (!m->primed && r.count >= size_t(kRate / 10)) m->primed = true;
        if (m->primed && r.count < size_t(frames)) m->primed = false;
        if (m->primed) {
            for (int i = 0; i < frames; i++) {
                d[2 * i] = r.l[r.rd] * v; d[2 * i + 1] = r.r[r.rd] * v;
                r.rd = (r.rd + 1) % AudioRing::kCap; r.count--;
            }
        } else std::memset(d, 0, size_t(frames) * 2 * sizeof(float));
    }
    b->mAudioDataByteSize = UInt32(frames * 2 * sizeof(float));
    AudioQueueEnqueueBuffer(q, b, 0, nullptr);
}

static void outStop(int k) {
    std::lock_guard<std::mutex> l(g_monMutex);
    if (!g_outs[k]) return;
    AudioQueueStop(g_outs[k]->q, true);
    AudioQueueDispose(g_outs[k]->q, true);
    delete g_outs[k]; g_outs[k] = nullptr;
}

static int outStart(int k, const std::string& deviceId, AudioRing& ring, std::atomic<float>& volume) {
    outStop(k);
    std::lock_guard<std::mutex> l(g_monMutex);
    AudioStreamBasicDescription f{};
    f.mSampleRate = kRate; f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kLinearPCMFormatFlagIsFloat | kLinearPCMFormatFlagIsPacked;
    f.mChannelsPerFrame = 2; f.mBitsPerChannel = 32; f.mBytesPerFrame = 8; f.mFramesPerPacket = 1; f.mBytesPerPacket = 8;
    auto* m = new Mon; m->ring = &ring; m->vol = &volume;
    OSStatus st = AudioQueueNewOutput(&f, monCallback, m, nullptr, nullptr, 0, &m->q);
    if (st != noErr) { delete m; return int(st); }
    if (!deviceId.empty()) {
        CFStringRef uid = (__bridge CFStringRef)[NSString stringWithUTF8String:deviceId.c_str()];
        AudioQueueSetProperty(m->q, kAudioQueueProperty_CurrentDevice, &uid, sizeof(uid));
    }
    for (int i = 0; i < 3; i++) {
        AudioQueueBufferRef b;
        AudioQueueAllocateBuffer(m->q, 512 * 2 * sizeof(float), &b);
        monCallback(m, m->q, b);  // prime with silence
    }
    st = AudioQueueStart(m->q, nullptr);
    if (st != noErr) { AudioQueueDispose(m->q, true); delete m; return int(st); }
    g_outs[k] = m;
    return 0;
}

void monitorStop() { outStop(0); }
int monitorStart(const std::string& deviceId, AudioRing& ring, std::atomic<float>& volume) { return outStart(0, deviceId, ring, volume); }
void confStop() { outStop(1); }
int confStart(const std::string& deviceId, AudioRing& ring, std::atomic<float>& volume) { return outStart(1, deviceId, ring, volume); }

// ---------- window capture API ----------
static std::map<int, VSWinCap*> g_wins;
static std::mutex g_winsMutex;

bool screenCaptureAllowed() { return CGPreflightScreenCaptureAccess(); }
void requestScreenCapture() { CGRequestScreenCaptureAccess(); }

std::vector<WindowInfo> listWindows() {
    std::vector<WindowInfo> out;
    if (@available(macOS 13.0, *)) {
        __block SCShareableContent* content = nil;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [SCShareableContent getShareableContentExcludingDesktopWindows:YES onScreenWindowsOnly:YES
            completionHandler:^(SCShareableContent* c, NSError* e) { content = c; dispatch_semaphore_signal(sem); }];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC)) != 0 || !content) return out;
        NSString* me = [[NSBundle mainBundle] bundleIdentifier];
        for (SCWindow* w in content.windows) {
            if (w.windowLayer != 0 || !w.owningApplication) continue;
            NSString* bid = w.owningApplication.bundleIdentifier ?: @"";
            if (me && [bid isEqualToString:me]) continue;
            if (w.owningApplication.processID == getpid() || [w.owningApplication.applicationName isEqualToString:@"Vectis Studio"]) continue;   // never offer ourselves (feedback loop)
            if (w.frame.size.width < 160 || w.frame.size.height < 120) continue;
            NSString* title = w.title ?: @"";
            if (!title.length) continue;
            WindowInfo wi; wi.id = w.windowID;
            wi.app = [(w.owningApplication.applicationName ?: @"") UTF8String];
            wi.title = [title UTF8String]; wi.bundle = [bid UTF8String];
            wi.w = int(w.frame.size.width); wi.h = int(w.frame.size.height);
            out.push_back(std::move(wi));
        }
    }
    return out;
}

void winStop(int id) {
    VSWinCap* c = nullptr;
    { std::lock_guard<std::mutex> l(g_winsMutex); auto it = g_wins.find(id); if (it == g_wins.end()) return; c = it->second; g_wins.erase(it); }
    c->stopped = true; c->cb = nullptr;
    if (@available(macOS 13.0, *)) { SCStream* s = c->stream; [s stopCaptureWithCompletionHandler:^(NSError*) {}]; }
    CFRelease((__bridge CFTypeRef)c);  // balance the +1 taken by CFBridgingRetain in winStart (the map owned it)
}

int winStart(int id, uint32_t windowId, std::function<void(FramePtr)> cb, AudioRing& ring, std::string& err) {
    winStop(id);
    if (@available(macOS 13.0, *)) {
        if (!CGPreflightScreenCaptureAccess()) { CGRequestScreenCaptureAccess(); err = "Screen Recording permission needed (System Settings → Privacy & Security → Screen & System Audio Recording)"; return 1; }
        __block SCShareableContent* content = nil; __block NSError* cerr = nil;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [SCShareableContent getShareableContentExcludingDesktopWindows:YES onScreenWindowsOnly:NO
            completionHandler:^(SCShareableContent* c, NSError* e) { content = c; cerr = e; dispatch_semaphore_signal(sem); }];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC)) != 0 || !content) { err = cerr ? [cerr.localizedDescription UTF8String] : "could not list windows"; return 2; }
        SCWindow* win = nil;
        for (SCWindow* w in content.windows) if (w.windowID == windowId) { win = w; break; }
        if (!win) { err = "window not found (is it open?)"; return 3; }

        SCContentFilter* filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:win];
        SCStreamConfiguration* cfg = [[SCStreamConfiguration alloc] init];
        const double sc = std::max(1.0, double(filter.pointPixelScale));
        double pw = win.frame.size.width * sc, ph = win.frame.size.height * sc;
        const double fit = std::min(1.0, std::min(1920.0 / pw, 1080.0 / ph));   // never upscale, never exceed 1080p
        cfg.width = size_t(std::max(2.0, std::floor(pw * fit / 2) * 2)); cfg.height = size_t(std::max(2.0, std::floor(ph * fit / 2) * 2));
        cfg.minimumFrameInterval = CMTimeMake(1, 30);
        cfg.pixelFormat = kCVPixelFormatType_32BGRA;
        cfg.showsCursor = NO; cfg.queueDepth = 5;
        cfg.capturesAudio = YES; cfg.sampleRate = kRate; cfg.channelCount = 2;
        cfg.excludesCurrentProcessAudio = YES;   // never capture our own monitor output (feedback)

        VSWinCap* cap = [[VSWinCap alloc] init];
        cap->cb = std::move(cb); cap->ring = &ring; cap->running = false; cap->stopped = false;
        cap->vq = dispatch_queue_create("vectis.win.video", DISPATCH_QUEUE_SERIAL);
        cap->aq = dispatch_queue_create("vectis.win.audio", DISPATCH_QUEUE_SERIAL);
        SCStream* st = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:cap];
        cap->stream = st;
        NSError* e1 = nil;
        [st addStreamOutput:cap type:SCStreamOutputTypeScreen sampleHandlerQueue:cap->vq error:&e1];
        NSError* e2 = nil;
        [st addStreamOutput:cap type:SCStreamOutputTypeAudio sampleHandlerQueue:cap->aq error:&e2];
        if (e1) { err = [e1.localizedDescription UTF8String]; return 4; }
        __block NSError* startErr = nil;
        dispatch_semaphore_t s2 = dispatch_semaphore_create(0);
        [st startCaptureWithCompletionHandler:^(NSError* e) { startErr = e; dispatch_semaphore_signal(s2); }];
        if (dispatch_semaphore_wait(s2, dispatch_time(DISPATCH_TIME_NOW, 6 * NSEC_PER_SEC)) != 0) { err = "capture did not start"; return 5; }
        if (startErr) { err = [startErr.localizedDescription UTF8String]; return 6; }
        cap->running = true;
        CFBridgingRetain(cap);   // the map owns one retain; released in winStop
        std::lock_guard<std::mutex> l(g_winsMutex); g_wins[id] = cap;
        return 0;
    }
    err = "window capture needs macOS 13 or newer";
    return 7;
}

bool winRunning(int id) {
    std::lock_guard<std::mutex> l(g_winsMutex);
    auto it = g_wins.find(id);
    return it != g_wins.end() && it->second->running;
}

// ---------- live-stream encoders ----------
struct H264Encoder::Impl {
    VTCompressionSessionRef sess = nullptr;
    ConfigCb onConfig; PacketCb onPacket;
    bool sentConfig = false; int w = 0, h = 0;
    static void out(void* ref, void*, OSStatus st, VTEncodeInfoFlags, CMSampleBufferRef sb) {
        auto* d = static_cast<Impl*>(ref);
        if (st != noErr || !sb || !CMSampleBufferDataIsReady(sb)) return;
        bool key = true;
        CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, false);
        if (att && CFArrayGetCount(att)) { CFDictionaryRef a = (CFDictionaryRef)CFArrayGetValueAtIndex(att, 0); key = !CFDictionaryContainsKey(a, kCMSampleAttachmentKey_NotSync); }
        if (key || !d->sentConfig) {
            CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
            const uint8_t *sps = nullptr, *pps = nullptr; size_t ns = 0, np = 0, cnt = 0; int nl = 0;
            if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fd, 0, &sps, &ns, &cnt, &nl) == noErr &&
                CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fd, 1, &pps, &np, &cnt, &nl) == noErr) {
                d->onConfig(std::vector<uint8_t>(sps, sps + ns), std::vector<uint8_t>(pps, pps + np)); d->sentConfig = true;
            }
        }
        CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb); size_t len = 0; char* ptr = nullptr;
        if (CMBlockBufferGetDataPointer(bb, 0, nullptr, &len, &ptr) != noErr) return;
        CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
        d->onPacket(reinterpret_cast<const uint8_t*>(ptr), len, int64_t(CMTimeGetSeconds(pts) * 1000.0 + 0.5), key);
    }
};
H264Encoder::H264Encoder(int w, int h, int fps, int kbps, ConfigCb onConfig, PacketCb onPacket) : d(new Impl) {
    d->onConfig = std::move(onConfig); d->onPacket = std::move(onPacket); d->w = w; d->h = h;
    NSDictionary* spec = @{(id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder: @YES};
    NSDictionary* srcAttrs = @{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA), (id)kCVPixelBufferWidthKey: @(w), (id)kCVPixelBufferHeightKey: @(h),
                               (id)kCVPixelBufferIOSurfacePropertiesKey: @{}};   // we hand the encoder BGRA frames; it converts to YUV itself
    if (VTCompressionSessionCreate(nullptr, w, h, kCMVideoCodecType_H264, (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)srcAttrs, nullptr, &Impl::out, d.get(), &d->sess) != noErr) { d->sess = nullptr; return; }
    auto set = [&](CFStringRef k, CFTypeRef v) { VTSessionSetProperty(d->sess, k, v); };
    set(kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    set(kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_High_AutoLevel);
    set(kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    set(kVTCompressionPropertyKey_H264EntropyMode, kVTH264EntropyMode_CABAC);
    set(kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@(fps));
    set(kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, (__bridge CFTypeRef)@(2));
    set(kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(kbps * 1000));
    set(kVTCompressionPropertyKey_DataRateLimits, (__bridge CFTypeRef)@[@(int(kbps * 1000 * 1.2 / 8)), @(1)]);
    set(kVTCompressionPropertyKey_ColorPrimaries, kCMFormatDescriptionColorPrimaries_ITU_R_709_2);
    set(kVTCompressionPropertyKey_TransferFunction, kCMFormatDescriptionTransferFunction_ITU_R_709_2);
    set(kVTCompressionPropertyKey_YCbCrMatrix, kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2);
    VTCompressionSessionPrepareToEncodeFrames(d->sess);
}
H264Encoder::~H264Encoder() { if (d->sess) { VTCompressionSessionCompleteFrames(d->sess, kCMTimeInvalid); VTCompressionSessionInvalidate(d->sess); CFRelease(d->sess); } }
bool H264Encoder::ok() const { return d->sess != nullptr; }
bool H264Encoder::encode(const Frame& f, int64_t ptsMs) {
    if (!d->sess || f.w != d->w || f.h != d->h) return false;
    CVPixelBufferRef pb = nullptr;
    CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(d->sess);
    if (!pool || CVPixelBufferPoolCreatePixelBuffer(nullptr, pool, &pb) != kCVReturnSuccess) return false;
    CVPixelBufferLockBaseAddress(pb, 0);
    uint8_t* dst = static_cast<uint8_t*>(CVPixelBufferGetBaseAddress(pb)); size_t stride = CVPixelBufferGetBytesPerRow(pb);
    for (int y = 0; y < f.h; y++) std::memcpy(dst + y * stride, &f.px[size_t(y) * f.w * 4], size_t(f.w) * 4);
    CVPixelBufferUnlockBaseAddress(pb, 0);
    CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    OSStatus st = VTCompressionSessionEncodeFrame(d->sess, pb, CMTimeMake(ptsMs, 1000), kCMTimeInvalid, nullptr, nullptr, nullptr);
    CVPixelBufferRelease(pb);
    return st == noErr;
}
void H264Encoder::flush() { if (d->sess) VTCompressionSessionCompleteFrames(d->sess, kCMTimeInvalid); }

struct AacEncoder::Impl {
    AudioConverterRef conv = nullptr; PacketCb cb;
    std::vector<float> pend; int64_t nextMs = -1; int64_t packets = 0, baseMs = 0;
    std::vector<float> cur;
    static OSStatus in(AudioConverterRef, UInt32* n, AudioBufferList* io, AudioStreamPacketDescription**, void* ref) {
        auto* d = static_cast<Impl*>(ref);
        io->mNumberBuffers = 1; io->mBuffers[0].mNumberChannels = 2; io->mBuffers[0].mDataByteSize = 1024 * 2 * sizeof(float);
        io->mBuffers[0].mData = d->cur.data(); *n = 1024; return noErr;
    }
};
AacEncoder::AacEncoder(int kbps, PacketCb cb) : d(new Impl) {
    d->cb = std::move(cb);
    AudioStreamBasicDescription in{}; in.mSampleRate = kRate; in.mFormatID = kAudioFormatLinearPCM; in.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    in.mChannelsPerFrame = 2; in.mBitsPerChannel = 32; in.mBytesPerFrame = 8; in.mFramesPerPacket = 1; in.mBytesPerPacket = 8;
    AudioStreamBasicDescription out{}; out.mSampleRate = kRate; out.mFormatID = kAudioFormatMPEG4AAC; out.mFormatFlags = kMPEG4Object_AAC_LC; out.mChannelsPerFrame = 2; out.mFramesPerPacket = 1024;
    if (AudioConverterNew(&in, &out, &d->conv) != noErr) { d->conv = nullptr; return; }
    UInt32 br = UInt32(kbps * 1000); AudioConverterSetProperty(d->conv, kAudioConverterEncodeBitRate, sizeof br, &br);
}
AacEncoder::~AacEncoder() { if (d->conv) AudioConverterDispose(d->conv); }
bool AacEncoder::ok() const { return d->conv != nullptr; }
void AacEncoder::feed(const float* l, const float* r, int n, int64_t startMs) {
    if (!d->conv) return;
    if (d->nextMs < 0) { d->baseMs = startMs; d->packets = 0; d->nextMs = startMs; }
    for (int i = 0; i < n; i++) { d->pend.push_back(l[i]); d->pend.push_back(r[i]); }
    while (d->pend.size() >= 1024 * 2) {
        d->cur.assign(d->pend.begin(), d->pend.begin() + 1024 * 2); d->pend.erase(d->pend.begin(), d->pend.begin() + 1024 * 2);
        uint8_t buf[2048]; AudioBufferList ol{}; ol.mNumberBuffers = 1; ol.mBuffers[0].mNumberChannels = 2; ol.mBuffers[0].mDataByteSize = sizeof buf; ol.mBuffers[0].mData = buf;
        AudioStreamPacketDescription pd{}; UInt32 np = 1;
        if (AudioConverterFillComplexBuffer(d->conv, &Impl::in, d.get(), &np, &ol, &pd) != noErr || np == 0) continue;
        d->cb(buf, ol.mBuffers[0].mDataByteSize, d->baseMs + d->packets * 1024 * 1000 / kRate);
        d->packets++;
    }
}

// ---------- program recorder (MP4) ----------
struct Recorder::Impl {
    AVAssetWriter* w = nil; AVAssetWriterInput *vin = nil, *ain = nil; AVAssetWriterInputPixelBufferAdaptor* ad = nil;
    CMAudioFormatDescriptionRef afd = nullptr; bool started = false; std::string err; std::atomic<uint64_t> drops{0}; int width = 0, height = 0;
};
Recorder::Recorder() : d(new Impl) {}
Recorder::~Recorder() { stop(); }
std::string Recorder::error() const { return d->err; }
uint64_t Recorder::dropped() const { return d->drops.load(); }
bool Recorder::start(const std::string& path, int w, int h, int fps, int vk, int ak) {
    @autoreleasepool {
        NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
        [[NSFileManager defaultManager] removeItemAtURL:url error:nil];
        NSError* err = nil;
        d->w = [AVAssetWriter assetWriterWithURL:url fileType:AVFileTypeMPEG4 error:&err];
        if (!d->w) { d->err = err ? err.localizedDescription.UTF8String : "couldn't create the file"; return false; }
        d->w.movieFragmentInterval = CMTimeMake(4, 1);   // write a recoverable fragment every 4 s
        d->w.shouldOptimizeForNetworkUse = NO;
        NSDictionary* vset = @{AVVideoCodecKey: AVVideoCodecTypeH264, AVVideoWidthKey: @(w), AVVideoHeightKey: @(h),
            AVVideoColorPropertiesKey: @{AVVideoColorPrimariesKey: AVVideoColorPrimaries_ITU_R_709_2, AVVideoTransferFunctionKey: AVVideoTransferFunction_ITU_R_709_2, AVVideoYCbCrMatrixKey: AVVideoYCbCrMatrix_ITU_R_709_2},
            AVVideoCompressionPropertiesKey: @{AVVideoAverageBitRateKey: @(vk * 1000), AVVideoProfileLevelKey: AVVideoProfileLevelH264HighAutoLevel,
                AVVideoMaxKeyFrameIntervalDurationKey: @2, AVVideoAllowFrameReorderingKey: @NO, AVVideoExpectedSourceFrameRateKey: @(fps)}};
        d->vin = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:vset];
        d->vin.expectsMediaDataInRealTime = YES;
        d->ad = [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:d->vin
            sourcePixelBufferAttributes:@{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA), (id)kCVPixelBufferWidthKey: @(w), (id)kCVPixelBufferHeightKey: @(h)}];
        AudioStreamBasicDescription in{}; in.mSampleRate = kRate; in.mFormatID = kAudioFormatLinearPCM; in.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
        in.mChannelsPerFrame = 2; in.mBitsPerChannel = 32; in.mBytesPerFrame = 8; in.mFramesPerPacket = 1; in.mBytesPerPacket = 8;
        CMAudioFormatDescriptionCreate(kCFAllocatorDefault, &in, 0, nullptr, 0, nullptr, nullptr, &d->afd);
        NSDictionary* aset = @{AVFormatIDKey: @(kAudioFormatMPEG4AAC), AVSampleRateKey: @(kRate), AVNumberOfChannelsKey: @2, AVEncoderBitRateKey: @(ak * 1000)};
        d->ain = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio outputSettings:aset sourceFormatHint:d->afd];
        d->ain.expectsMediaDataInRealTime = YES;
        if (![d->w canAddInput:d->vin] || ![d->w canAddInput:d->ain]) { d->err = "the encoder rejected these settings"; return false; }
        [d->w addInput:d->vin]; [d->w addInput:d->ain];
        if (![d->w startWriting]) { d->err = d->w.error ? d->w.error.localizedDescription.UTF8String : "couldn't start writing"; return false; }
        [d->w startSessionAtSourceTime:kCMTimeZero];
        d->started = true; d->width = w; d->height = h;
        return true;
    }
}
bool Recorder::appendVideo(const Frame& f, int64_t ptsMs) {
    if (!d->started || f.w != d->width || f.h != d->height) return false;
    @autoreleasepool {
        if (d->w.status != AVAssetWriterStatusWriting) { if (d->err.empty() && d->w.error) d->err = d->w.error.localizedDescription.UTF8String; return false; }
        if (!d->vin.isReadyForMoreMediaData) { d->drops++; return false; }
        CVPixelBufferRef pb = nullptr;
        if (CVPixelBufferPoolCreatePixelBuffer(nullptr, d->ad.pixelBufferPool, &pb) != kCVReturnSuccess) return false;
        CVPixelBufferLockBaseAddress(pb, 0);
        uint8_t* dst = static_cast<uint8_t*>(CVPixelBufferGetBaseAddress(pb)); size_t stride = CVPixelBufferGetBytesPerRow(pb);
        for (int y = 0; y < f.h; y++) std::memcpy(dst + y * stride, &f.px[size_t(y) * f.w * 4], size_t(f.w) * 4);
        CVPixelBufferUnlockBaseAddress(pb, 0);
        bool ok = [d->ad appendPixelBuffer:pb withPresentationTime:CMTimeMake(ptsMs, 1000)];
        CVPixelBufferRelease(pb);
        return ok;
    }
}
void Recorder::appendAudio(const float* l, const float* r, int n, int64_t startSample) {
    if (!d->started || n <= 0) return;
    @autoreleasepool {
        if (d->w.status != AVAssetWriterStatusWriting || !d->ain.isReadyForMoreMediaData) { if (d->w.status == AVAssetWriterStatusWriting) d->drops++; return; }
        size_t bytes = size_t(n) * 2 * sizeof(float);
        void* mem = std::malloc(bytes); float* o = static_cast<float*>(mem);
        for (int i = 0; i < n; i++) { o[2 * i] = l[i]; o[2 * i + 1] = r[i]; }
        CMBlockBufferRef bb = nullptr;
        if (CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, mem, bytes, kCFAllocatorMalloc, nullptr, 0, bytes, 0, &bb) != noErr) { std::free(mem); return; }
        CMSampleTimingInfo ti{CMTimeMake(1, kRate), CMTimeMake(startSample, kRate), kCMTimeInvalid};
        CMSampleBufferRef sb = nullptr;
        if (CMSampleBufferCreate(kCFAllocatorDefault, bb, true, nullptr, nullptr, d->afd, n, 1, &ti, 0, nullptr, &sb) == noErr) { [d->ain appendSampleBuffer:sb]; CFRelease(sb); }
        CFRelease(bb);
    }
}
void Recorder::stop() {
    if (!d->started) return;
    d->started = false;
    @autoreleasepool {
        [d->vin markAsFinished]; [d->ain markAsFinished];
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [d->w finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(sem); }];
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC));
        if (d->w.status == AVAssetWriterStatusFailed && d->err.empty() && d->w.error) d->err = d->w.error.localizedDescription.UTF8String;
    }
    if (d->afd) { CFRelease(d->afd); d->afd = nullptr; }
}

std::string pickFolder(const std::string& startDir) {
    __block std::string out; std::string sd = startDir;
    dispatch_sync(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            [NSApp activateIgnoringOtherApps:YES];
            NSOpenPanel* p = [NSOpenPanel openPanel];
            p.canChooseFiles = NO; p.canChooseDirectories = YES; p.canCreateDirectories = YES; p.allowsMultipleSelection = NO;
            p.message = @"Choose where Vectis Studio saves recordings";
            if (!sd.empty()) p.directoryURL = [NSURL fileURLWithPath:[NSString stringWithUTF8String:sd.c_str()] isDirectory:YES];
            if ([p runModal] == NSModalResponseOK && p.URL) out = p.URL.path.UTF8String;
        }
    });
    return out;
}
void revealInFinder(const std::string& path) {
    NSString* p = [NSString stringWithUTF8String:path.c_str()];
    dispatch_async(dispatch_get_main_queue(), ^{ [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[[NSURL fileURLWithPath:p]]]; });
}
void openFile(const std::string& path) {
    NSString* p = [NSString stringWithUTF8String:path.c_str()];
    dispatch_async(dispatch_get_main_queue(), ^{ [[NSWorkspace sharedWorkspace] openURL:[NSURL fileURLWithPath:p]]; });
}
bool trashFile(const std::string& path) {
    @autoreleasepool { NSError* e = nil; return [[NSFileManager defaultManager] trashItemAtURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]] resultingItemURL:nil error:&e]; }
}
double mediaDuration(const std::string& path) {
    @autoreleasepool {
        AVURLAsset* a = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]] options:nil];
        double d = CMTimeGetSeconds(a.duration); return std::isfinite(d) ? d : 0;
    }
}

// ---------- player ----------
using SClock = std::chrono::steady_clock;

struct Player::Impl {
    AudioRing& audio;
    std::function<void(FramePtr)> onFrame;
    std::thread th;
    std::mutex m;
    std::condition_variable cv;
    // requests (guarded by m)
    std::string reqPath; bool reqLoad = false;
    double reqSeek = -1; int reqPlay = -1; bool quit = false;
    // published info
    std::atomic<double> pos{0}, dur{0};
    std::atomic<bool> loaded{false}, playing{false}, ended{false};
    // worker-thread state
    AVURLAsset* asset = nil;
    AVAssetReader* rd = nil;
    AVAssetReaderTrackOutput *vo = nil, *ao = nil;
    bool vEOF = true, aEOF = true, cueing = false;
    FramePtr pv; double pvPts = 0;
    std::vector<float> pa; double paPts = 0;
    double basePts = 0; SClock::time_point baseWall;

    Impl(AudioRing& a, std::function<void(FramePtr)> f) : audio(a), onFrame(std::move(f)) {
        th = std::thread([this] { run(); });
    }
    ~Impl() {
        { std::lock_guard<std::mutex> l(m); quit = true; }
        cv.notify_all();
        th.join();
    }

    double clockNow() {
        if (!playing) return basePts;
        return basePts + std::chrono::duration<double>(SClock::now() - baseWall).count();
    }

    void startReader(double t) {
        @autoreleasepool {
            [rd cancelReading]; rd = nil; vo = ao = nil;
            pv = nullptr; pa.clear(); audio.clear();
            if (!asset) return;
            NSError* err = nil;
            rd = [[AVAssetReader alloc] initWithAsset:asset error:&err];
            if (!rd) return;
            AVAssetTrack* vt = [[asset tracksWithMediaType:AVMediaTypeVideo] firstObject];
            AVAssetTrack* at = [[asset tracksWithMediaType:AVMediaTypeAudio] firstObject];
            if (vt) {
                vo = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:vt
                        outputSettings:@{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA)}];
                [rd addOutput:vo];
            }
            if (at) {
                ao = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:at outputSettings:@{
                    AVFormatIDKey: @(kAudioFormatLinearPCM), AVLinearPCMBitDepthKey: @32, AVLinearPCMIsFloatKey: @YES,
                    AVLinearPCMIsBigEndianKey: @NO, AVLinearPCMIsNonInterleaved: @NO,
                    AVSampleRateKey: @(kRate), AVNumberOfChannelsKey: @2}];
                [rd addOutput:ao];
            }
            rd.timeRange = CMTimeRangeMake(CMTimeMakeWithSeconds(t, 600), kCMTimePositiveInfinity);
            [rd startReading];
            vEOF = !vo; aEOF = !ao; cueing = true;
            basePts = t; baseWall = SClock::now(); pos = t; ended = false;
        }
    }

    FramePtr toFrame(CMSampleBufferRef sb, double& pts) {
        CVImageBufferRef ib = CMSampleBufferGetImageBuffer(sb);
        if (!ib) return nullptr;
        pts = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sb));
        CVPixelBufferLockBaseAddress(ib, kCVPixelBufferLock_ReadOnly);
        int w = int(CVPixelBufferGetWidth(ib)), h = int(CVPixelBufferGetHeight(ib));
        size_t stride = CVPixelBufferGetBytesPerRow(ib);
        const uint8_t* base = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(ib));
        auto f = std::make_shared<Frame>(w, h);
        for (int y = 0; y < h; y++) std::memcpy(&f->px[size_t(y) * w * 4], base + y * stride, size_t(w) * 4);
        CVPixelBufferUnlockBaseAddress(ib, kCVPixelBufferLock_ReadOnly);
        return f;
    }

    void run() {
        for (;;) {
            @autoreleasepool {
                std::string path; bool doLoad = false; double seek = -1; int play = -1;
                {
                    std::unique_lock<std::mutex> l(m);
                    cv.wait_for(l, std::chrono::milliseconds(playing ? 2 : 15));
                    if (quit) break;
                    doLoad = reqLoad; path = reqPath; reqLoad = false;
                    seek = reqSeek; reqSeek = -1; play = reqPlay; reqPlay = -1;
                }
                if (doLoad) {
                    playing = false; loaded = false; ended = false;
                    NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
                    asset = [AVURLAsset URLAssetWithURL:url options:nil];
                    double d = CMTimeGetSeconds(asset.duration);
                    dur = std::isfinite(d) ? d : 0;
                    loaded = [[asset tracksWithMediaType:AVMediaTypeVideo] count] + [[asset tracksWithMediaType:AVMediaTypeAudio] count] > 0;
                    startReader(0);
                    seek = -1;
                }
                if (seek >= 0 && asset) {
                    bool was = playing;
                    startReader(std::clamp(seek, 0.0, double(dur)));
                    playing = was;
                }
                if (play == 1 && asset) {
                    if (ended) startReader(0);
                    basePts = pos; baseWall = SClock::now(); playing = true;
                } else if (play == 0) {
                    basePts = clockNow(); playing = false; audio.clear();
                }
                if (!rd) continue;

                double clk = clockNow();
                // video
                if (!pv && !vEOF) {
                    CMSampleBufferRef sb = [vo copyNextSampleBuffer];
                    if (!sb) vEOF = true;
                    else { pv = toFrame(sb, pvPts); CFRelease(sb); }
                }
                if (pv && (cueing || pvPts <= clk + 0.001)) { onFrame(pv); pv = nullptr; cueing = false; }
                // audio (only while playing; gated so the 200 ms ring never overflows)
                if (playing) {
                    if (pa.empty() && !aEOF) {
                        CMSampleBufferRef sb = [ao copyNextSampleBuffer];
                        if (!sb) aEOF = true;
                        else {
                            paPts = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sb));
                            CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
                            size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0;
                            pa.resize(len / sizeof(float));
                            if (len) CMBlockBufferCopyDataBytes(bb, 0, len, pa.data());
                            CFRelease(sb);
                        }
                    }
                    if (!pa.empty() && paPts <= clk + 0.08) {
                        std::lock_guard<std::mutex> g(audio.m);
                        for (size_t i = 0; i + 1 < pa.size(); i += 2) audio.push(pa[i], pa[i + 1]);
                        pa.clear();
                    }
                    pos = std::min(clk, double(dur));
                    if (vEOF && aEOF && !pv && pa.empty()) { ended = true; playing = false; pos = dur.load(); basePts = dur.load(); }
                }
            }
        }
        [rd cancelReading];
    }
};

Player::Player(AudioRing& a, std::function<void(FramePtr)> f) : d(new Impl(a, std::move(f))) {}
Player::~Player() = default;
void Player::load(const std::string& p) { { std::lock_guard<std::mutex> l(d->m); d->reqPath = p; d->reqLoad = true; } d->cv.notify_all(); }
void Player::play() { { std::lock_guard<std::mutex> l(d->m); d->reqPlay = 1; } d->cv.notify_all(); }
void Player::pause() { { std::lock_guard<std::mutex> l(d->m); d->reqPlay = 0; } d->cv.notify_all(); }
void Player::seek(double s) { { std::lock_guard<std::mutex> l(d->m); d->reqSeek = s; } d->cv.notify_all(); }
Player::Info Player::info() const { return {d->loaded, d->playing, d->ended, d->pos, d->dur}; }

}  // namespace plat
