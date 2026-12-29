#include "motion_vectors/ReactiveCommon.hlsli"

Texture2D<float4>         g_srcHdr   : register(t0);
SamplerState              g_linClamp : register(s0);
RWTexture2D<unorm float4> u_preTmOut : register(u0);

[numthreads(8, 8, 1)]
void CS_ReactiveSnapshot(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= g_reactiveDims.x || dtid.y >= g_reactiveDims.y) {
        return;
    }
#if HALF_RES
    float2 uv = (float2(dtid.xy) + 0.5f) * (2.0f * g_rcpFullFrame);
    float3 hdr = RuSanitizeHdr(g_srcHdr.SampleLevel(g_linClamp, uv, 0.0f).rgb, 65504.0f);
#else
    float3 hdr = RuSanitizeHdr(g_srcHdr.Load(int3(int2(dtid.xy), 0)).rgb, 65504.0f);
#endif
    float peak = max(hdr.r, max(hdr.g, hdr.b));
    u_preTmOut[dtid.xy] = float4(hdr * rcp(1.0f + peak), 0.0f);
}
