#pragma once

// Metal shaders, compiled at runtime (the Command Line Tools have no offline `metal` compiler).
static const char* kSFShaderSource = R"METAL(
#include <metal_stdlib>
using namespace metal;

// ---- Downscale a captured BGRA frame into planar RGB float (1x3xHxW) for the flow model ----
kernel void downscale_to_planar(texture2d<float, access::sample> src [[texture(0)]],
                                device float* dst [[buffer(0)]],
                                constant uint2& size [[buffer(1)]],
                                uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= size.x || gid.y >= size.y) return;
    constexpr sampler s(filter::linear, address::clamp_to_edge);
    // 4 bilinear taps = 16-texel box: decent anti-aliasing for 2-4x reductions.
    float2 px = 1.0 / float2(size);
    float2 uv = (float2(gid) + 0.5) * px;
    float4 c = src.sample(s, uv + px * float2(-0.25, -0.25)) + src.sample(s, uv + px * float2(0.25, -0.25))
             + src.sample(s, uv + px * float2(-0.25,  0.25)) + src.sample(s, uv + px * float2(0.25,  0.25));
    c *= 0.25; // texture is BGRA8Unorm, so .rgb is already RGB
    uint plane = size.x * size.y, i = gid.y * size.x + gid.x;
    dst[i] = c.r;
    dst[plane + i] = c.g;
    dst[2 * plane + i] = c.b;
}

// ---- Pack planar flow (4 planes) + mask (1 plane) into filterable half-float textures ----
kernel void pack_flow(device const float* flow [[buffer(0)]],
                      device const float* mask [[buffer(1)]],
                      constant uint2& size [[buffer(2)]],
                      texture2d<half, access::write> flowTex [[texture(0)]],
                      texture2d<half, access::write> maskTex [[texture(1)]],
                      uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= size.x || gid.y >= size.y) return;
    uint plane = size.x * size.y, i = gid.y * size.x + gid.x;
    flowTex.write(half4(flow[i], flow[plane + i], flow[2 * plane + i], flow[3 * plane + i]), gid);
    maskTex.write(half4(mask[i]), gid);
}

// ---- Overlay: full-screen triangle + motion-compensated blend ----
struct VOut { float4 pos [[position]]; float2 uv; };

vertex VOut fullscreen_vs(uint vid [[vertex_id]])
{
    float2 p = float2((vid << 1) & 2, vid & 2);
    VOut o;
    o.pos = float4(p * 2.0 - 1.0, 0, 1);
    o.uv = float2(p.x, 1.0 - p.y);
    return o;
}

struct BlendParams {
    float t;            // 0 = frame A, 1 = frame B
    float2 invFlowSize; // 1 / flow-model resolution
    int mode;           // 0 = show A only, 1 = interpolate
};

fragment float4 interpolate_fs(VOut in [[stage_in]],
                               texture2d<float> A [[texture(0)]],
                               texture2d<float> B [[texture(1)]],
                               texture2d<float> flowTex [[texture(2)]],
                               texture2d<float> maskTex [[texture(3)]],
                               constant BlendParams& p [[buffer(0)]])
{
    constexpr sampler s(filter::linear, address::clamp_to_edge);
    float2 uv = in.uv;
    if (p.mode == 0) return float4(A.sample(s, uv).rgb, 1);

    // Flow was estimated at t=0.5 in flow-model pixels; scale it linearly to t.
    // (uv offset = flow / flowSize, because the model saw the frame stretched to its resolution.)
    float t = p.t;
    float4 f = flowTex.sample(s, uv);
    float m = maskTex.sample(s, uv).r;
    float2 uv0 = uv + f.xy * p.invFlowSize * (2.0 * t);
    float2 uv1 = uv + f.zw * p.invFlowSize * (2.0 * (1.0 - t));
    float w0 = m * (1.0 - t), w1 = (1.0 - m) * t;
    float mt = w0 / max(w0 + w1, 1e-6);
    float3 c = A.sample(s, uv0).rgb * mt + B.sample(s, uv1).rgb * (1.0 - mt);
    return float4(c, 1);
}
)METAL";
