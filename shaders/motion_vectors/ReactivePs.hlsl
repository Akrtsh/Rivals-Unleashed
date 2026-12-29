#include "motion_vectors/ReactiveCommon.hlsli"

Texture2D<float4> g_preTmIn  : register(t0);
Texture2D<float4> g_postHdr  : register(t1);
SamplerState      g_linClamp : register(s0);

float PS_ReactiveAccum(float4 svPos : SV_Position) : SV_Target0 {
    int2 xy = int2(svPos.xy);
    float3 preTm = g_preTmIn.Load(int3(xy, 0)).rgb;
#if HALF_RES
    float2 uv = svPos.xy * (2.0f * g_rcpFullFrame);
    float3 postHdr = g_postHdr.SampleLevel(g_linClamp, uv, 0.0f).rgb;
#else
    float3 postHdr = g_postHdr.Load(int3(xy, 0)).rgb;
#endif
    float3 postTm;
    float curR = ComputeReactiveDiff(preTm, postHdr, postTm);
    if (curR <= 0.0f) {
        discard;
    }
    return curR;
}
