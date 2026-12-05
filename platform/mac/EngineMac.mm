// macOS interpolation engine: ScreenCaptureKit (or CGWindowList) capture -> Core ML motion ->
// Metal warp/blend in a click-through overlay that tracks the target window.

#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <mach-o/dyld.h>
#include <atomic>
#include <mutex>

#import "Capture.h"
#import "FlowEngine.h"
#include "FramePacer.h"
#include "Shaders.h"
#include "Engine.h"

using sixtyfps::FramePacer;


// ---------------------------------------------------------------- window helpers

struct WinInfo {
    CGWindowID id = 0;
    pid_t pid = 0;
    CGRect bounds = CGRectZero; // global, top-left origin, points
    NSString* owner = @"";
    NSString* title = @"";
    bool onScreen = false;
};

static NSArray* WindowList(bool onScreenOnly)
{
    CGWindowListOption opt = kCGWindowListExcludeDesktopElements | (onScreenOnly ? kCGWindowListOptionOnScreenOnly : kCGWindowListOptionAll);
    return CFBridgingRelease(CGWindowListCopyWindowInfo(opt, kCGNullWindowID));
}

static WinInfo ParseWin(NSDictionary* d)
{
    WinInfo w;
    w.id = [d[(id)kCGWindowNumber] unsignedIntValue];
    w.pid = [d[(id)kCGWindowOwnerPID] intValue];
    CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)d[(id)kCGWindowBounds], &w.bounds);
    w.owner = d[(id)kCGWindowOwnerName] ?: @"";
    w.title = d[(id)kCGWindowName] ?: @"";
    w.onScreen = [d[(id)kCGWindowIsOnscreen] boolValue];
    return w;
}

static bool IsNormalWindow(NSDictionary* d)
{
    return [d[(id)kCGWindowLayer] intValue] == 0 && [d[(id)kCGWindowAlpha] doubleValue] > 0.01;
}

static NSRect CocoaFrame(CGRect r)
{
    const CGFloat primaryH = NSScreen.screens.firstObject.frame.size.height;
    return NSMakeRect(r.origin.x, primaryH - (r.origin.y + r.size.height), r.size.width, r.size.height);
}

static NSScreen* ScreenFor(NSRect frame)
{
    NSPoint c = NSMakePoint(NSMidX(frame), NSMidY(frame));
    for (NSScreen* s in NSScreen.screens)
        if (NSPointInRect(c, s.frame))
            return s;
    return NSScreen.mainScreen;
}

// Capture resolution: the window's backing pixels, capped at 1920 wide.
static CGSize CapturePixels(CGRect bounds)
{
    CGFloat scale = ScreenFor(CocoaFrame(bounds)).backingScaleFactor;
    CGFloat w = bounds.size.width * scale, h = bounds.size.height * scale;
    if (w > 1920) {
        h *= 1920 / w;
        w = 1920;
    }
    return CGSizeMake(((int)w + 1) & ~1, ((int)h + 1) & ~1);
}

// Core ML models: inside the .app (Contents/Resources/models/coreml) or next to a CLI binary.
static NSString* ModelsDir()
{
    NSString* bundled = [NSBundle.mainBundle.resourcePath stringByAppendingPathComponent:@"models/coreml"];
    if ([NSFileManager.defaultManager fileExistsAtPath:bundled])
        return bundled;
    char buf[4096];
    uint32_t n = sizeof(buf);
    _NSGetExecutablePath(buf, &n);
    NSString* dir = [[NSString stringWithUTF8String:buf].stringByResolvingSymlinksInPath stringByDeletingLastPathComponent];
    return [dir stringByAppendingPathComponent:@"models/coreml"];
}

// ---------------------------------------------------------------- app

@interface SFPSEngine : NSObject
- (BOOL)startWithWindow:(WinInfo)target options:(const sixtyfps::EngineOptions&)opts error:(NSString**)error;
- (void)stop;
- (NSString*)describe;
- (void)setInterp:(BOOL)on;
- (BOOL)interp;
- (sixtyfps::EngineStats)takeStats;
- (void)startDump:(NSString*)dir;
@property(nonatomic, readonly) BOOL running;
@property(nonatomic, readonly) WinInfo target;
@property(nonatomic, copy) void (^onTargetClosed)(void);
@end

// Two consecutive source frames, their motion, and when to start playing them.
@interface SFPSPair : NSObject
@property(nonatomic, strong) SFPSFrame* a;
@property(nonatomic, strong) SFPSFrame* b;
@property(nonatomic, strong, nullable) SFPSFlow* flow; // nil = show b as is
@property(nonatomic) double start;
@property(nonatomic) double interval;
@end
@implementation SFPSPair
@end

@implementation SFPSEngine {
    WinInfo _target;
    BOOL _running;
    BOOL _capturable;
    NSTimer* _trackTimer;
    NSString* _motionNote;
    id<MTLDevice> _device;
    id<MTLCommandQueue> _queue;
    id<MTLRenderPipelineState> _blend;
    id<SFPSCapture> _capture;
    SFPSFlowEngine* _flow;
    dispatch_queue_t _flowQueue;
    NSWindow* _overlay;
    CAMetalLayer* _layer;
    CVDisplayLinkRef _link;
    CGSize _capturePixels;

    std::atomic<bool> _visible;

    std::mutex _m; // guards everything below
    FramePacer _pacer;
    SFPSFrame* _prev;                  // most recent captured frame
    NSMutableArray<SFPSPair*>* _ready; // pairs with motion, ordered by start time
    BOOL _flowBusy;
    SFPSPair* _pending;                // newest pair waiting for the flow engine
    BOOL _interp;
    // stats
    int _srcFrames, _outFrames, _distinct, _flows, _dropped, _late;
    double _flowMs;
    void* _lastB;
    float _lastT;
    NSString* _dumpDir;
    NSMutableArray<NSDictionary*>* _dumpFrames; // non-nil while recording
}

- (BOOL)startWithWindow:(WinInfo)target options:(const sixtyfps::EngineOptions&)opts error:(NSString**)error
{
    _target = target;
    _pacer = FramePacer();
    _flowBusy = NO;
    _interp = opts.interpolate;
    _capturable = opts.capturable;
    _ready = [NSMutableArray array];
    _visible = false;
    _device = MTLCreateSystemDefaultDevice();
    _queue = [_device newCommandQueue];
    _flowQueue = dispatch_queue_create("sixtyfps.flow", DISPATCH_QUEUE_SERIAL);

    NSError* err = nil;
    id<MTLLibrary> lib = [_device newLibraryWithSource:@(kSFShaderSource) options:nil error:&err];
    MTLRenderPipelineDescriptor* rp = [MTLRenderPipelineDescriptor new];
    rp.vertexFunction = [lib newFunctionWithName:@"fullscreen_vs"];
    rp.fragmentFunction = [lib newFunctionWithName:@"interpolate_fs"];
    rp.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    _blend = lib ? [_device newRenderPipelineStateWithDescriptor:rp error:&err] : nil;
    if (!_blend) {
        *error = [NSString stringWithFormat:@"GPU setup failed: %@", err.localizedDescription];
        return NO;
    }

    _capturePixels = CapturePixels(target.bounds);

    // ---- motion model (Core ML mlprogram needs macOS 12) ----
    _motionNote = @"off";
    if (@available(macOS 12.0, *)) {
        NSString* flowSize = opts.quality == sixtyfps::MotionQuality::Balanced      ? @"640x384"
                             : opts.quality == sixtyfps::MotionQuality::Performance ? @"480x288"
                             : _capturePixels.width <= 1400                         ? @"640x384"
                                                                                    : @"480x288";
        NSString* pkg = [NSString stringWithFormat:@"%@/rife46_flow_%@.mlpackage", ModelsDir(), flowSize];
        _flow = [[SFPSFlowEngine alloc] initWithDevice:_device library:lib modelPackage:[NSURL fileURLWithPath:pkg] error:&err];
        if (_flow)
            _motionNote = flowSize;
        else
            NSLog(@"Could not load motion model %@: %@ — running passthrough", pkg, err);
    } else {
        _motionNote = @"needs macOS 12";
    }

    [self createOverlay];

    // ---- capture ----
    if (!opts.legacyCapture)
        _capture = SFPSMakeScreenCaptureKitCapture();
    if (!_capture)
        _capture = SFPSMakeCGWindowCapture();
    __weak SFPSEngine* weakSelf = self;
    if (![_capture startWindow:target.id pixelSize:_capturePixels device:_device
                       handler:^(SFPSFrame* f) { [weakSelf onFrame:f]; }
                         error:&err]) {
        *error = [NSString stringWithFormat:@"Capture failed: %@", err.localizedDescription];
        [self stop];
        return NO;
    }

    _trackTimer = [NSTimer scheduledTimerWithTimeInterval:1.0 / 30 repeats:YES block:^(NSTimer*) { [weakSelf trackWindow]; }];
    [self trackWindow];

    CVDisplayLinkCreateWithActiveCGDisplays(&_link);
    CVDisplayLinkSetOutputCallback(_link, &DisplayLinkCallback, (__bridge void*)self);
    CVDisplayLinkStart(_link);
    _running = YES;
    return YES;
}

- (void)stop
{
    _running = NO;
    if (_link) {
        CVDisplayLinkStop(_link); // waits for an in-flight callback
        CVDisplayLinkRelease(_link);
        _link = nil;
    }
    [_trackTimer invalidate];
    _trackTimer = nil;
    [_capture stop];
    _capture = nil;
    if (_flowQueue)
        dispatch_sync(_flowQueue, ^{}); // let a running motion job finish
    [_overlay orderOut:nil];
    _overlay = nil;
    _visible = false;
    std::lock_guard<std::mutex> lock(_m);
    [_ready removeAllObjects];
    _pending = nil;
    _prev = nil;
}

- (NSString*)describe
{
    return [NSString stringWithFormat:@"%@ capture at %.0fx%.0f, motion %@", _capture.name, _capturePixels.width,
                                      _capturePixels.height, _motionNote];
}

- (void)createOverlay
{
    NSRect frame = CocoaFrame(_target.bounds);
    _overlay = [[NSWindow alloc] initWithContentRect:frame styleMask:NSWindowStyleMaskBorderless
                                             backing:NSBackingStoreBuffered defer:NO];
    _overlay.ignoresMouseEvents = YES; // clicks and scrolls go to the player underneath
    _overlay.opaque = YES;
    _overlay.hasShadow = NO;
    _overlay.level = NSFloatingWindowLevel;
    _overlay.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary |
                                  NSWindowCollectionBehaviorStationary | NSWindowCollectionBehaviorIgnoresCycle;
    // Keep ourselves out of screen captures, unless debugging (--capturable) so screenshots
    // show what the overlay draws.
    _overlay.sharingType = _capturable ? NSWindowSharingReadOnly : NSWindowSharingNone;

    _layer = [CAMetalLayer layer];
    _layer.device = _device;
    _layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    _layer.framebufferOnly = YES;
    _layer.opaque = YES;
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    _layer.colorspace = srgb;
    CGColorSpaceRelease(srgb);
    _layer.displaySyncEnabled = YES;
    _layer.maximumDrawableCount = 3;

    NSView* view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height)];
    view.layer = _layer; // layer-hosting view
    view.wantsLayer = YES;
    _overlay.contentView = view;
    [self updateLayerSize];
}

- (void)updateLayerSize
{
    CGFloat scale = _overlay.backingScaleFactor;
    _layer.contentsScale = scale;
    _layer.drawableSize = CGSizeMake(_overlay.frame.size.width * scale, _overlay.frame.size.height * scale);
}

// Follow the target window; hide the overlay if the window is gone, minimised, on another
// Space, or partly covered by another window (we must never paint over other apps).
- (void)trackWindow
{
    NSArray* list = WindowList(true);
    bool found = false, occluded = false;
    CGRect bounds = CGRectZero;
    NSMutableArray<NSValue*>* above = [NSMutableArray array];
    for (NSDictionary* d in list) { // front to back
        WinInfo w = ParseWin(d);
        if (w.id == _target.id) {
            found = true;
            bounds = w.bounds;
            break;
        }
        if (w.pid != getpid() && IsNormalWindow(d))
            [above addObject:[NSValue valueWithRect:NSRectFromCGRect(w.bounds)]];
    }
    if (!found) {
        bool exists = false;
        for (NSDictionary* d in WindowList(false))
            if (ParseWin(d).id == _target.id)
                exists = true;
        if (!exists) {
            [self stop];
            if (_onTargetClosed)
                _onTargetClosed();
            return;
        }
        if (_overlay.visible)
            [_overlay orderOut:nil];
        _visible = false;
        return;
    }
    for (NSValue* v in above)
        if (CGRectIntersectsRect(NSRectToCGRect(v.rectValue), bounds))
            occluded = true;

    if (!CGRectEqualToRect(bounds, _target.bounds)) {
        _target.bounds = bounds;
        [_overlay setFrame:CocoaFrame(bounds) display:NO];
        [self updateLayerSize];
        CGSize px = CapturePixels(bounds);
        if (!CGSizeEqualToSize(px, _capturePixels)) {
            _capturePixels = px;
            [_capture updatePixelSize:px];
        }
    }
    if (occluded && _overlay.visible)
        [_overlay orderOut:nil];
    else if (!occluded && !_overlay.visible)
        [_overlay orderFrontRegardless];
    _visible = _overlay.visible;
}

- (void)setInterp:(BOOL)on
{
    std::lock_guard<std::mutex> lock(_m);
    _interp = on;
}

- (BOOL)interp
{
    std::lock_guard<std::mutex> lock(_m);
    return _interp;
}

// ---- capture thread ----
- (void)onFrame:(SFPSFrame*)f
{
    BOOL interp;
    {
        std::lock_guard<std::mutex> lock(_m);
        interp = _interp && _flow;
    }
    if (interp)
        [_flow prepareFrame:f];

    std::lock_guard<std::mutex> lock(_m);
    _srcFrames++;
    SFPSPair* pair = [SFPSPair new];
    pair.start = _pacer.onSourceFrame(f.time);
    pair.interval = _pacer.interval();
    pair.a = _prev ?: f;
    pair.b = f;
    _prev = f;
    if (!interp || !pair.a.small || !f.small) {
        // Passthrough: show the newest frame immediately, exactly as the player did.
        pair.a = f;
        pair.start = 0;
        [_ready removeAllObjects];
        [_ready addObject:pair];
        return;
    }
    if (_flowBusy) {
        if (_pending)
            _dropped++;
        _pending = pair; // keep only the newest; the engine catches up
        return;
    }
    _flowBusy = YES;
    [self runFlow:pair];
}

- (void)runFlow:(SFPSPair*)pair
{
    dispatch_async(_flowQueue, ^{
        const double t0 = CACurrentMediaTime();
        SFPSFlow* flow = [self->_flow flowFrom:pair.a to:pair.b];
        const double now = CACurrentMediaTime();
        std::lock_guard<std::mutex> lock(self->_m);
        self->_flows++;
        self->_flowMs += (now - t0) * 1000;
        if (now > pair.start)
            self->_late++; // motion arrived after its scheduled start: pair joins mid-way
        if (!flow)
            pair.a = pair.b; // degrade to a hard cut
        pair.flow = flow;
        if (self->_interp) {
            // Insert ordered by start (normally just appends).
            NSUInteger i = self->_ready.count;
            while (i > 0 && self->_ready[i - 1].start > pair.start)
                i--;
            [self->_ready insertObject:pair atIndex:i];
            // Bound the queue (it isn't drained while the overlay is hidden), so we never hold
            // on to more capture surfaces than ScreenCaptureKit's pool has.
            while (self->_ready.count > 3)
                [self->_ready removeObjectAtIndex:0];
        }
        SFPSPair* next = self->_pending;
        self->_pending = nil;
        if (next)
            [self runFlow:next];
        else
            self->_flowBusy = NO;
    });
}

// ---- display link thread ----
static CVReturn DisplayLinkCallback(CVDisplayLinkRef, const CVTimeStamp*, const CVTimeStamp* outTime,
                                    CVOptionFlags, CVOptionFlags*, void* ctx)
{
    @autoreleasepool {
        SFPSEngine* app = (__bridge SFPSEngine*)ctx;
        const double displayTime = (double)outTime->hostTime / CVGetHostClockFrequency();
        [app renderAt:displayTime];
    }
    return kCVReturnSuccess;
}

- (void)encodeBlendInto:(id<MTLTexture>)target
                      a:(SFPSFrame*)a
                      b:(SFPSFrame*)b
                   flow:(SFPSFlow*)flow
                      t:(float)t
                 buffer:(id<MTLCommandBuffer>)cb
{
    struct {
        float t;
        float pad;
        float invFlowSize[2];
        int mode;
    } params = {t, 0, {0, 0}, 0};
    if (flow) {
        params.mode = 1;
        params.invFlowSize[0] = 1.0f / flow.flow.width;
        params.invFlowSize[1] = 1.0f / flow.flow.height;
    }
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:_blend];
    [enc setFragmentTexture:a.texture atIndex:0];
    [enc setFragmentTexture:b.texture atIndex:1];
    [enc setFragmentTexture:flow ? flow.flow : a.texture atIndex:2];
    [enc setFragmentTexture:flow ? flow.mask : a.texture atIndex:3];
    [enc setFragmentBytes:&params length:sizeof(params) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
}

// Debug: render recorded display refreshes offscreen and save them as PNGs.
- (void)saveDump:(NSArray<NSDictionary*>*)frames
{
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        [[NSFileManager defaultManager] createDirectoryAtPath:self->_dumpDir withIntermediateDirectories:YES attributes:nil error:nil];
        int i = 0;
        for (NSDictionary* f in frames) {
            SFPSFrame* a = f[@"a"];
            MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                         width:a.texture.width
                                                                                        height:a.texture.height
                                                                                     mipmapped:NO];
            d.usage = MTLTextureUsageRenderTarget;
            d.storageMode = MTLStorageModeShared;
            id<MTLTexture> tex = [self->_device newTextureWithDescriptor:d];
            id<MTLCommandBuffer> cb = [self->_queue commandBuffer];
            [self encodeBlendInto:tex a:a b:f[@"b"] flow:f[@"flow"] == NSNull.null ? nil : f[@"flow"]
                                t:[f[@"t"] floatValue] buffer:cb];
            [cb commit];
            [cb waitUntilCompleted];

            const size_t w = tex.width, h = tex.height;
            NSMutableData* px = [NSMutableData dataWithLength:w * h * 4];
            [tex getBytes:px.mutableBytes bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
            CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            CGContextRef ctx = CGBitmapContextCreate(px.mutableBytes, w, h, 8, w * 4, cs,
                                                     kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
            CGImageRef img = CGBitmapContextCreateImage(ctx);
            NSString* path = [NSString stringWithFormat:@"%@/out_%02d_t%.2f.png", self->_dumpDir, i++, [f[@"t"] floatValue]];
            CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path],
                                                                        CFSTR("public.png"), 1, nil);
            CGImageDestinationAddImage(dst, img, nil);
            CGImageDestinationFinalize(dst);
            CFRelease(dst);
            CGImageRelease(img);
            CGContextRelease(ctx);
            CGColorSpaceRelease(cs);
        }
        printf("Saved %d frames to %s\n", i, self->_dumpDir.UTF8String);
        fflush(stdout);
    });
}

- (void)startDump:(NSString*)dir
{
    std::lock_guard<std::mutex> lock(_m);
    _dumpDir = dir;
    _dumpFrames = [NSMutableArray array];
}

- (void)renderAt:(double)displayTime
{
    bool dumping;
    {
        std::lock_guard<std::mutex> lock(_m);
        dumping = _dumpFrames != nil;
    }
    if (!_visible && !dumping)
        return;
    SFPSFrame *a, *b;
    SFPSFlow* flow;
    float t;
    {
        std::lock_guard<std::mutex> lock(_m);
        // Current pair = the newest one whose start time has come; older ones are done.
        while (_ready.count >= 2 && _ready[1].start <= displayTime)
            [_ready removeObjectAtIndex:0];
        SFPSPair* p = _ready.firstObject;
        if (!p)
            return;
        a = p.a;
        b = p.b;
        flow = p.flow;
        t = p.start <= 0 ? 1.0f : (float)sixtyfps::PairPhase(displayTime, p.start, p.interval);
        if (!flow) {
            a = b; // no motion: show the newest frame
            t = 0;
        }
        if (_dumpFrames) {
            [_dumpFrames addObject:@{@"a" : a, @"b" : b, @"flow" : flow ?: (id)NSNull.null, @"t" : @(t)}];
            if (_dumpFrames.count == 12) {
                [self saveDump:_dumpFrames];
                _dumpFrames = nil;
            }
        }
    }
    if (!_visible)
        return;
    id<CAMetalDrawable> drawable = [_layer nextDrawable];
    if (!drawable)
        return;
    id<MTLCommandBuffer> cb = [_queue commandBuffer];
    [self encodeBlendInto:drawable.texture a:a b:b flow:flow t:t buffer:cb];
    [cb presentDrawable:drawable];
    [cb commit];

    std::lock_guard<std::mutex> lock(_m);
    _outFrames++;
    // Count frames that differ from the previous one (new pair or new phase).
    if ((__bridge void*)b != _lastB || t != _lastT)
        _distinct++;
    _lastB = (__bridge void*)b;
    _lastT = t;
}

- (sixtyfps::EngineStats)takeStats
{
    std::lock_guard<std::mutex> lock(_m);
    sixtyfps::EngineStats st;
    st.sourceFrames = _srcFrames;
    st.detectedFps = _pacer.sourceFps();
    st.outputFrames = _outFrames;
    st.distinctFrames = _distinct;
    st.motionMs = _flows ? _flowMs / _flows : 0.0;
    st.late = _late;
    st.skipped = _dropped;
    st.overlayVisible = _visible;
    st.interpolating = _interp && _flow;
    _srcFrames = _outFrames = _distinct = _flows = _dropped = _late = 0;
    _flowMs = 0;
    return st;
}

@end

// ---------------------------------------------------------------- C++ API (platform/Engine.h)

namespace sixtyfps {

static std::string Str(NSString* s) { return s ? std::string(s.UTF8String) : std::string(); }

std::vector<WindowInfo> ListWindows()
{
    std::vector<WindowInfo> out;
    for (NSDictionary* d in WindowList(true)) {
        if (!IsNormalWindow(d))
            continue;
        WinInfo w = ParseWin(d);
        if (w.pid == getpid() || w.bounds.size.width < 160 || w.bounds.size.height < 120)
            continue;
        out.push_back({w.id, Str(w.owner), Str(w.title), (int)w.bounds.size.width, (int)w.bounds.size.height});
    }
    return out;
}

bool HasCapturePermission() { return CGPreflightScreenCaptureAccess(); }
void RequestCapturePermission() { CGRequestScreenCaptureAccess(); }

class EngineMac final : public Engine {
public:
    EngineMac() : engine_([SFPSEngine new]) {}
    ~EngineMac() override { stop(); }

    bool start(uint64_t windowId, const EngineOptions& options, std::string* error) override
    {
        stop();
        WinInfo target;
        bool found = false;
        for (NSDictionary* d in WindowList(false))
            if (ParseWin(d).id == windowId) {
                target = ParseWin(d);
                found = true;
            }
        if (!found) {
            if (error)
                *error = "That window no longer exists.";
            return false;
        }
        NSString* err = nil;
        if (![engine_ startWithWindow:target options:options error:&err]) {
            if (error)
                *error = Str(err);
            return false;
        }
        return true;
    }
    void stop() override
    {
        if (engine_.running)
            [engine_ stop];
    }
    bool running() const override { return engine_.running; }
    void setInterpolation(bool on) override { [engine_ setInterp:on]; }
    bool interpolation() const override { return [engine_ interp]; }
    WindowInfo target() const override
    {
        WinInfo w = engine_.target;
        return {w.id, Str(w.owner), Str(w.title), (int)w.bounds.size.width, (int)w.bounds.size.height};
    }
    std::string description() const override { return Str([engine_ describe]); }
    EngineStats takeStats() override { return [engine_ takeStats]; }
    void setOnTargetClosed(std::function<void()> cb) override
    {
        if (cb)
            engine_.onTargetClosed = ^{ cb(); };
        else
            engine_.onTargetClosed = nil;
    }
    void dumpFrames(const std::string& dir) override { [engine_ startDump:@(dir.c_str())]; }

private:
    SFPSEngine* engine_;
};

std::unique_ptr<Engine> Engine::Create() { return std::make_unique<EngineMac>(); }

} // namespace sixtyfps
