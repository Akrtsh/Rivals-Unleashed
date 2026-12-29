#include "common/SanitizeHdr.hlsli"
#include "common/Noise.hlsli"

cbuffer MotionBlurCB : register(b0) {
    uint2  g_frameDims;
    uint2  g_tileDims;
    float2 g_rcpFrame;
    float2 g_velScalePx;
    float  g_maxBlurPx;
    float  g_centerBias;
    uint   g_maxTiles;
    uint   g_pad0;
    float4 g_radialParams;
    float  g_radialOffsetScaled;
    float  g_pairThresh2Px;
    float  g_pairThresh4Px;
    float  g_pairThresh6Px;
    float2 g_mvDepthJitterStepUv;
    float2 g_padJitter;
};

float ClampDepth(float d) {
    return (d > 0.001f && d < 1024.0f) ? d : 1024.0f;
}

float2 ClampVelPx(float2 vPx) {
    float lenSq = dot(vPx, vPx);
    float maxSq = g_maxBlurPx * g_maxBlurPx;
    if (lenSq > maxSq) {
        vPx *= (g_maxBlurPx * rsqrt(lenSq));
    }
    return vPx;
}

float2 EvalClampedVelPxFromMv(float2 mv, float2 uv) {
    if (!all(isfinite(mv))) {
        mv = float2(0.0f, 0.0f);
    }
    float2 vPx = mv * g_velScalePx;
#if RADIAL_BLUR
    float2 d    = g_radialParams.xy - uv;
    float2 rMag = saturate(abs(d) * g_radialParams.zw + g_radialOffsetScaled);
    vPx += sign(d) * rMag * float2(g_frameDims);
#endif
    return ClampVelPx(vPx);
}
