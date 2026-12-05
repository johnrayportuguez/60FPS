// Fallback window capture for macOS 10.15–12.2 (no ScreenCaptureKit).
// Polls CGWindowListCreateImage for just the target window, so the overlay above it is never
// included, and only emits frames whose content actually changed.

#import "Capture.h"

#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>

// CGWindowListCreateImage is marked obsoleted in the macOS 15 SDK but still exists at runtime
// on the old systems this path is for, so resolve it dynamically.
typedef CGImageRef (*CreateImageFn)(CGRect, CGWindowListOption, CGWindowID, CGWindowImageOption);

@interface SFPSCGWindowCapture : NSObject <SFPSCapture>
@end

@implementation SFPSCGWindowCapture {
    CreateImageFn _createImage;
    CGWindowID _window;
    id<MTLDevice> _device;
    SFPSFrameHandler _handler;
    dispatch_source_t _timer;
    uint64_t _lastHash;
    CGSize _size;
}

- (NSString*)name { return @"CGWindowList (legacy)"; }

- (BOOL)startWindow:(CGWindowID)windowID
          pixelSize:(CGSize)size
             device:(id<MTLDevice>)device
            handler:(SFPSFrameHandler)handler
              error:(NSError**)error
{
    _createImage = (CreateImageFn)dlsym(RTLD_DEFAULT, "CGWindowListCreateImage");
    if (!_createImage) {
        if (error)
            *error = [NSError errorWithDomain:@"sixtyfps" code:2
                                     userInfo:@{NSLocalizedDescriptionKey : @"CGWindowListCreateImage unavailable"}];
        return NO;
    }
    _window = windowID;
    _device = device;
    _handler = [handler copy];
    _size = size;

    dispatch_queue_t q = dispatch_queue_create("sixtyfps.capture.cg", DISPATCH_QUEUE_SERIAL);
    _timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
    // 100 Hz polling: enough to see every frame of 24–60 fps video.
    dispatch_source_set_timer(_timer, DISPATCH_TIME_NOW, NSEC_PER_SEC / 100, NSEC_PER_MSEC);
    __weak SFPSCGWindowCapture* weakSelf = self;
    dispatch_source_set_event_handler(_timer, ^{ [weakSelf poll]; });
    dispatch_resume(_timer);
    return YES;
}

- (void)updatePixelSize:(CGSize)size { _size = size; }

- (void)stop
{
    if (_timer)
        dispatch_source_cancel(_timer);
    _timer = nil;
}

- (void)poll
{
    const double now = CACurrentMediaTime();
    CGImageRef img = _createImage(CGRectNull, kCGWindowListOptionIncludingWindow, _window,
                                  kCGWindowImageBoundsIgnoreFraming | kCGWindowImageBestResolution);
    if (!img)
        return;

    // Draw into a BGRA buffer at the requested size (also normalises the pixel format).
    const size_t w = (size_t)_size.width, h = (size_t)_size.height;
    const size_t stride = w * 4;
    NSMutableData* pixels = [NSMutableData dataWithLength:stride * h];
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(pixels.mutableBytes, w, h, 8, stride, cs,
                                             kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGContextSetInterpolationQuality(ctx, kCGInterpolationLow);
    CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), img);
    CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    CGImageRelease(img);

    // Cheap change detection: FNV-1a over a sparse grid of pixels.
    const uint32_t* px = (const uint32_t*)pixels.bytes;
    uint64_t hash = 1469598103934665603ull;
    for (size_t y = 0; y < h; y += 7)
        for (size_t x = 0; x < w; x += 7)
            hash = (hash ^ px[y * w + x]) * 1099511628211ull;
    if (hash == _lastHash)
        return;
    _lastHash = hash;

    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                 width:w height:h mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [_device newTextureWithDescriptor:d];
    [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:pixels.bytes bytesPerRow:stride];

    SFPSFrame* f = [SFPSFrame new];
    f.texture = tex;
    f.time = now;
    _handler(f);
}

@end

id<SFPSCapture> SFPSMakeCGWindowCapture(void) { return [SFPSCGWindowCapture new]; }
