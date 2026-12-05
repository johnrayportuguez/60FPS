// ScreenCaptureKit window capture (macOS 12.3+). Weak-linked so the app still launches on 10.15.

#import "Capture.h"

#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <QuartzCore/QuartzCore.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

@implementation SFPSFrame
@end

API_AVAILABLE(macos(12.3))
@interface SFPSSCKCapture : NSObject <SFPSCapture, SCStreamOutput, SCStreamDelegate>
@end

@implementation SFPSSCKCapture {
    SCStream* _stream;
    SCStreamConfiguration* _config;
    dispatch_queue_t _queue;
    CVMetalTextureCacheRef _cache;
    SFPSFrameHandler _handler;
}

- (NSString*)name { return @"ScreenCaptureKit"; }

- (BOOL)startWindow:(CGWindowID)windowID
          pixelSize:(CGSize)size
             device:(id<MTLDevice>)device
            handler:(SFPSFrameHandler)handler
              error:(NSError**)outError
{
    _handler = [handler copy];
    _queue = dispatch_queue_create("sixtyfps.capture", DISPATCH_QUEUE_SERIAL);
    CVMetalTextureCacheCreate(kCFAllocatorDefault, nil, device, nil, &_cache);

    __block SCWindow* target = nil;
    __block NSError* err = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [SCShareableContent getShareableContentExcludingDesktopWindows:YES
                                               onScreenWindowsOnly:NO
                                                 completionHandler:^(SCShareableContent* content, NSError* e) {
                                                     err = e;
                                                     for (SCWindow* w in content.windows)
                                                         if (w.windowID == windowID)
                                                             target = w;
                                                     dispatch_semaphore_signal(done);
                                                 }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    if (!target) {
        if (outError)
            *outError = err ?: [NSError errorWithDomain:@"sixtyfps" code:1
                                               userInfo:@{NSLocalizedDescriptionKey : @"Window not found (or Screen Recording permission missing)"}];
        return NO;
    }

    SCContentFilter* filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:target];
    _config = [SCStreamConfiguration new];
    _config.width = (size_t)size.width;
    _config.height = (size_t)size.height;
    _config.minimumFrameInterval = CMTimeMake(1, 120); // catch every source frame
    _config.pixelFormat = kCVPixelFormatType_32BGRA;
    _config.queueDepth = 8; // we hold up to 3 frames while interpolating
    _config.showsCursor = NO;
    _config.colorSpaceName = kCGColorSpaceSRGB;

    _stream = [[SCStream alloc] initWithFilter:filter configuration:_config delegate:self];
    if (![_stream addStreamOutput:self type:SCStreamOutputTypeScreen sampleHandlerQueue:_queue error:outError])
        return NO;

    __block BOOL ok = YES;
    [_stream startCaptureWithCompletionHandler:^(NSError* e) {
        if (e) {
            err = e;
            ok = NO;
        }
        dispatch_semaphore_signal(done);
    }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    if (!ok && outError)
        *outError = err;
    return ok;
}

- (void)updatePixelSize:(CGSize)size
{
    if (!_stream)
        return;
    _config.width = (size_t)size.width;
    _config.height = (size_t)size.height;
    [_stream updateConfiguration:_config completionHandler:nil];
}

- (void)stop
{
    [_stream stopCaptureWithCompletionHandler:nil];
    _stream = nil;
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error
{
    NSLog(@"Capture stopped: %@", error.localizedDescription);
}

- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)sb ofType:(SCStreamOutputType)type
{
    if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sb))
        return;
    // Only "complete" frames carry new content; "idle" means nothing changed.
    CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    if (!atts || CFArrayGetCount(atts) == 0)
        return;
    NSDictionary* info = (__bridge NSDictionary*)CFArrayGetValueAtIndex(atts, 0);
    if ([info[SCStreamFrameInfoStatus] integerValue] != SCFrameStatusComplete)
        return;

    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
    if (!pb)
        return;
    CVMetalTextureRef cvTex = nil;
    CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, _cache, pb, nil, MTLPixelFormatBGRA8Unorm,
                                              CVPixelBufferGetWidth(pb), CVPixelBufferGetHeight(pb), 0, &cvTex);
    if (!cvTex)
        return;

    SFPSFrame* f = [SFPSFrame new];
    f.texture = CVMetalTextureGetTexture(cvTex);
    // Keep the CVMetalTexture (and thereby the IOSurface) alive as long as the frame is used.
    f.keepAlive = (__bridge_transfer id)cvTex;
    f.time = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sb));
    _handler(f);
}

@end

id<SFPSCapture> SFPSMakeScreenCaptureKitCapture(void)
{
    if (@available(macOS 12.3, *))
        return [SFPSSCKCapture new];
    return nil;
}
