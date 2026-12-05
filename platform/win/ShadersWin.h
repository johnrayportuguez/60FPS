#pragma once

// HLSL for the Windows overlay (compiled at runtime with D3DCompile, d3dcompiler_47 ships with Windows 10).
// Same maths as platform/mac/Shaders.h.
static const char kSFShaderSource[] = R"HLSL(
Texture2D A : register(t0);
Texture2D B : register(t1);
Texture2D FlowTex : register(t2);
Texture2D MaskTex : register(t3);
SamplerState S : register(s0); // linear, clamp

cbuffer BlendParams : register(b0)
{
    float t;            // 0 = frame A, 1 = frame B
    int mode;           // 0 = show A only, 1 = interpolate
    float2 invFlowSize; // 1 / flow-model resolution
    float2 texel;       // 1 / render-target size (downscale pass)
    float2 pad;
};

struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };

// Full-screen triangle from SV_VertexID (no vertex buffer).
VOut fullscreen_vs(uint vid : SV_VertexID)
{
    float2 p = float2((vid << 1) & 2, vid & 2);
    VOut o;
    o.pos = float4(p * 2.0 - 1.0, 0, 1);
    o.uv = float2(p.x, 1.0 - p.y);
    return o;
}

// Downscale a captured frame to the flow-model resolution (4 bilinear taps = 16-texel box).
float4 downscale_ps(VOut i) : SV_Target
{
    float2 uv = i.uv;
    float4 c = A.Sample(S, uv + texel * float2(-0.25, -0.25)) + A.Sample(S, uv + texel * float2(0.25, -0.25))
             + A.Sample(S, uv + texel * float2(-0.25,  0.25)) + A.Sample(S, uv + texel * float2(0.25,  0.25));
    return float4(c.rgb * 0.25, 1);
}

// Motion-compensated blend. Flow was estimated at t = 0.5 in flow-model pixels; scale it to t.
float4 interpolate_ps(VOut i) : SV_Target
{
    float2 uv = i.uv;
    if (mode == 0)
        return float4(A.Sample(S, uv).rgb, 1);
    float4 f = FlowTex.Sample(S, uv);
    float m = MaskTex.Sample(S, uv).r;
    float2 uv0 = uv + f.xy * invFlowSize * (2.0 * t);
    float2 uv1 = uv + f.zw * invFlowSize * (2.0 * (1.0 - t));
    float w0 = m * (1.0 - t), w1 = (1.0 - m) * t;
    float mt = w0 / max(w0 + w1, 1e-6);
    float3 c = A.Sample(S, uv0).rgb * mt + B.Sample(S, uv1).rgb * (1.0 - mt);
    return float4(c, 1);
}
)HLSL";
