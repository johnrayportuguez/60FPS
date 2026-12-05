#import "FlowEngine.h"

#import <CoreML/CoreML.h>

@implementation SFPSFlow
@end

@implementation SFPSFlowEngine {
    id<MTLDevice> _device;
    id<MTLCommandQueue> _queue;
    id<MTLComputePipelineState> _downscale;
    id<MTLComputePipelineState> _pack;
    MLModel* _model;
    int _w, _h;
    id<MTLBuffer> _flowBuf; // contiguous planar copies of the model outputs
    id<MTLBuffer> _maskBuf;
    MLMultiArray* _timestep;
}

static NSURL* CompiledModelURL(NSURL* package, NSError** error)
{
    // Compile once and cache next to the package (…/rife46_flow_640x384.mlmodelc).
    NSURL* cached = [[package URLByDeletingPathExtension] URLByAppendingPathExtension:@"mlmodelc"];
    NSFileManager* fm = NSFileManager.defaultManager;
    if ([fm fileExistsAtPath:cached.path])
        return cached;
    NSURL* tmp = [MLModel compileModelAtURL:package error:error];
    if (!tmp)
        return nil;
    if (![fm moveItemAtURL:tmp toURL:cached error:nil])
        return tmp; // read-only location: use the temporary compile
    return cached;
}

- (instancetype)initWithDevice:(id<MTLDevice>)device
                       library:(id<MTLLibrary>)library
                   modelPackage:(NSURL*)url
                         error:(NSError**)error
{
    if (!(self = [super init]))
        return nil;
    _device = device;
    _queue = [device newCommandQueue];
    _downscale = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"downscale_to_planar"] error:error];
    _pack = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"pack_flow"] error:error];
    if (!_downscale || !_pack)
        return nil;

    NSURL* compiled = CompiledModelURL(url, error);
    if (!compiled)
        return nil;
    MLModelConfiguration* cfg = [MLModelConfiguration new];
    cfg.computeUnits = MLComputeUnitsCPUAndGPU; // measured faster than the Neural Engine for this model
    _model = [MLModel modelWithContentsOfURL:compiled configuration:cfg error:error];
    if (!_model)
        return nil;

    NSArray<NSNumber*>* shape = _model.modelDescription.inputDescriptionsByName[@"img0"].multiArrayConstraint.shape;
    _h = shape[2].intValue;
    _w = shape[3].intValue;
    _flowBuf = [device newBufferWithLength:sizeof(float) * 4 * _w * _h options:MTLResourceStorageModeShared];
    _maskBuf = [device newBufferWithLength:sizeof(float) * _w * _h options:MTLResourceStorageModeShared];
    _timestep = [[MLMultiArray alloc] initWithShape:@[ @1, @1, @1, @1 ] dataType:MLMultiArrayDataTypeFloat32 error:error];
    ((float*)_timestep.dataPointer)[0] = 0.5f;
    return self;
}

- (CGSize)modelSize { return CGSizeMake(_w, _h); }

- (void)prepareFrame:(SFPSFrame*)frame
{
    frame.small = [_device newBufferWithLength:sizeof(float) * 3 * _w * _h options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [_queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:_downscale];
    [enc setTexture:frame.texture atIndex:0];
    [enc setBuffer:frame.small offset:0 atIndex:0];
    uint32_t size[2] = {(uint32_t)_w, (uint32_t)_h};
    [enc setBytes:size length:sizeof(size) atIndex:1];
    [enc dispatchThreads:MTLSizeMake(_w, _h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
}

- (MLMultiArray*)wrap:(id<MTLBuffer>)buf
{
    return [[MLMultiArray alloc] initWithDataPointer:buf.contents
                                               shape:@[ @1, @3, @(_h), @(_w) ]
                                            dataType:MLMultiArrayDataTypeFloat32
                                             strides:@[ @(3 * _h * _w), @(_h * _w), @(_w), @1 ]
                                         deallocator:nil
                                               error:nil];
}

// Copy an (1, C, H, W) output with arbitrary strides / fp16 or fp32 into contiguous planar fp32.
static void CopyPlanar(MLMultiArray* a, float* dst, int channels, int h, int w)
{
    const NSInteger sc = a.strides[1].integerValue, sy = a.strides[2].integerValue, sx = a.strides[3].integerValue;
    if (a.dataType == MLMultiArrayDataTypeFloat32) {
        const float* src = (const float*)a.dataPointer;
        for (int c = 0; c < channels; c++)
            for (int y = 0; y < h; y++) {
                const float* row = src + c * sc + y * sy;
                float* out = dst + ((size_t)c * h + y) * w;
                if (sx == 1)
                    memcpy(out, row, sizeof(float) * w);
                else
                    for (int x = 0; x < w; x++)
                        out[x] = row[x * sx];
            }
    } else { // Float16
        const __fp16* src = (const __fp16*)a.dataPointer;
        for (int c = 0; c < channels; c++)
            for (int y = 0; y < h; y++) {
                const __fp16* row = src + c * sc + y * sy;
                float* out = dst + ((size_t)c * h + y) * w;
                for (int x = 0; x < w; x++)
                    out[x] = (float)row[x * sx];
            }
    }
}

- (SFPSFlow*)flowFrom:(SFPSFrame*)a to:(SFPSFrame*)b
{
    NSError* err = nil;
    MLDictionaryFeatureProvider* in = [[MLDictionaryFeatureProvider alloc] initWithDictionary:@{
        @"img0" : [MLFeatureValue featureValueWithMultiArray:[self wrap:a.small]],
        @"img1" : [MLFeatureValue featureValueWithMultiArray:[self wrap:b.small]],
        @"timestep" : [MLFeatureValue featureValueWithMultiArray:_timestep],
    } error:&err];
    id<MLFeatureProvider> out = [_model predictionFromFeatures:in error:&err];
    if (!out) {
        NSLog(@"Core ML prediction failed: %@", err);
        return nil;
    }
    CopyPlanar([out featureValueForName:@"flow"].multiArrayValue, (float*)_flowBuf.contents, 4, _h, _w);
    CopyPlanar([out featureValueForName:@"mask"].multiArrayValue, (float*)_maskBuf.contents, 1, _h, _w);

    SFPSFlow* f = [SFPSFlow new];
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                 width:_w height:_h mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    f.flow = [_device newTextureWithDescriptor:d];
    d.pixelFormat = MTLPixelFormatR16Float;
    f.mask = [_device newTextureWithDescriptor:d];

    id<MTLCommandBuffer> cb = [_queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:_pack];
    [enc setBuffer:_flowBuf offset:0 atIndex:0];
    [enc setBuffer:_maskBuf offset:0 atIndex:1];
    uint32_t size[2] = {(uint32_t)_w, (uint32_t)_h};
    [enc setBytes:size length:sizeof(size) atIndex:2];
    [enc setTexture:f.flow atIndex:0];
    [enc setTexture:f.mask atIndex:1];
    [enc dispatchThreads:MTLSizeMake(_w, _h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    return f;
}

@end
