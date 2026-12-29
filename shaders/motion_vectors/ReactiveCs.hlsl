#include "motion_vectors/ReactiveCommon.hlsli"

Texture2D<float4>         g_preTmIn  : register(t0);
Texture2D<float4>         g_postHdr  : register(t1);
SamplerState              g_linClamp : register(s0);
RWTexture2D<unorm float>  u_reactive : register(u0);
RWTexture2D<unorm float4> u_preTm2   : register(u1);

float ComputeReactiveCs(uint2 xy, out float3 outPostTm) {
    float3 preTm = g_preTmIn.Load(int3(int2(xy), 0)).rgb;
#if HALF_RES
    float2 uv = (float2(xy) + 0.5f) * (2.0f * g_rcpFullFrame);
    float3 postHdr = g_postHdr.SampleLevel(g_linClamp, uv, 0.0f).rgb;
#else
    float3 postHdr = g_postHdr.Load(int3(int2(xy), 0)).rgb;
#endif
    return ComputeReactiveDiff(preTm, postHdr, outPostTm);
}

[numthreads(8, 8, 1)]
void CS_ReactiveDiff(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= g_reactiveDims.x || dtid.y >= g_reactiveDims.y) {
        return;
    }
    float3 postTm;
    u_reactive[dtid.xy] = ComputeReactiveCs(dtid.xy, postTm);
}

[numthreads(8, 8, 1)]
void CS_ReactiveDiffAndSnap(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= g_reactiveDims.x || dtid.y >= g_reactiveDims.y) {
        return;
    }
    float3 postTm;
    u_reactive[dtid.xy] = ComputeReactiveCs(dtid.xy, postTm);
    u_preTm2[dtid.xy]   = float4(postTm, 0.0f);
}

[numthreads(8, 8, 1)]
void CS_ReactiveAccum(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= g_reactiveDims.x || dtid.y >= g_reactiveDims.y) {
        return;
    }
    float3 postTm;
    float curR = ComputeReactiveCs(dtid.xy, postTm);
    if (curR <= 0.0f) {
        return;
    }
    u_reactive[dtid.xy] = max(u_reactive[dtid.xy], curR);
}
