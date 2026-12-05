#pragma once

#import "Capture.h"

NS_ASSUME_NONNULL_BEGIN

// Motion field between two frames: flow (xy -> frame A, zw -> frame B, in flow-model pixels,
// estimated at t=0.5) and the blend mask (weight of frame A).
@interface SFPSFlow : NSObject
@property(nonatomic, strong) id<MTLTexture> flow; // RGBA16Float
@property(nonatomic, strong) id<MTLTexture> mask; // R16Float
@end

// Runs the RIFE v4.6 flow-only Core ML model (macOS 12+; see tools/ncnn2coreml.py --flow-only).
@interface SFPSFlowEngine : NSObject
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device
                                library:(id<MTLLibrary>)library
                            modelPackage:(NSURL*)url
                                  error:(NSError**)error;
@property(nonatomic, readonly) CGSize modelSize;

// Downscale a frame for the model (stored in frame.small). Cheap; call once per frame.
- (void)prepareFrame:(SFPSFrame*)frame;
// Blocking: estimate the motion between two prepared frames.
- (nullable SFPSFlow*)flowFrom:(SFPSFrame*)a to:(SFPSFrame*)b;
@end

NS_ASSUME_NONNULL_END
