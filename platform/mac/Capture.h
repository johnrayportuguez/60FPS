#pragma once

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

NS_ASSUME_NONNULL_BEGIN

// One distinct captured frame of the target window, as a GPU texture.
@interface SFPSFrame : NSObject
@property(nonatomic, strong) id<MTLTexture> texture;
@property(nonatomic, strong, nullable) id keepAlive; // backing IOSurface/CVMetalTexture owner
@property(nonatomic) double time;                    // seconds, host clock (CACurrentMediaTime base)
@property(nonatomic, strong, nullable) id<MTLBuffer> small; // downscaled planar RGB for the flow model
@end

typedef void (^SFPSFrameHandler)(SFPSFrame* frame);

@protocol SFPSCapture <NSObject>
- (BOOL)startWindow:(CGWindowID)windowID
          pixelSize:(CGSize)size
             device:(id<MTLDevice>)device
            handler:(SFPSFrameHandler)handler
              error:(NSError**)error;
- (void)updatePixelSize:(CGSize)size;
- (void)stop;
@property(nonatomic, readonly) NSString* name;
@end

// macOS 12.3+: ScreenCaptureKit, single-window filter (our overlay is never captured).
id<SFPSCapture> _Nullable SFPSMakeScreenCaptureKitCapture(void);

// macOS 10.15–12.2 fallback: CGWindowListCreateImage of just the target window, polled.
id<SFPSCapture> SFPSMakeCGWindowCapture(void);

NS_ASSUME_NONNULL_END
