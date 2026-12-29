#define RU_GTAO_NO_MAIN_CB
#include "passes/GtaoCommon.hlsli"

cbuffer PrefilterCB : register(b0) {
    uint2  g_fullRes;
    float2 g_invFullRes;
};

Texture2D<float>   tLinearDepth : register(t0);
SamplerState       sPoint       : register(s0);
RWTexture2D<float> uMip1        : register(u0);
RWTexture2D<float> uMip2        : register(u1);
RWTexture2D<float> uMip3        : register(u2);
RWTexture2D<float> uMip4        : register(u3);

groupshared float gs_d[8][8];

float DepthMipFilter(float d0, float d1, float d2, float d3) {
    float minD = min(min(d0, d1), min(d2, d3));
    float maxD = max(max(d0, d1), max(d2, d3));
    float range = max(0.08 * minD, 0.25);
    if ((maxD - minD) <= range) {
        return 0.25 * (d0 + d1 + d2 + d3);
    }
    float invRange = rcp(range);
    float w0 = saturate(1.0 - (d0 - minD) * invRange); w0 *= w0;
    float w1 = saturate(1.0 - (d1 - minD) * invRange); w1 *= w1;
    float w2 = saturate(1.0 - (d2 - minD) * invRange); w2 *= w2;
    float w3 = saturate(1.0 - (d3 - minD) * invRange); w3 *= w3;
    float invW = rcp(max(w0 + w1 + w2 + w3, 1e-6));
    return (d0 * w0 + d1 * w1 + d2 * w2 + d3 * w3) * invW;
}

[numthreads(8, 8, 1)]
void CS_GtaoPrefilterDepth(uint3 gtid : SV_GroupThreadID, uint3 dtid : SV_DispatchThreadID) {
    uint2 base = dtid.xy * 2u;
    float4 d4 = tLinearDepth.GatherRed(sPoint, (float2(base) + 1.0) * g_invFullRes);
    float d00 = ClampDepth(d4.w);
    float d10 = ClampDepth(d4.z);
    float d01 = ClampDepth(d4.x);
    float d11 = ClampDepth(d4.y);

    float dm1 = DepthMipFilter(d00, d10, d01, d11);
    uint2 dim1 = max(g_fullRes >> 1u, 1u);
    if (dtid.x < dim1.x && dtid.y < dim1.y) {
        uMip1[dtid.xy] = dm1;
    }
    gs_d[gtid.y][gtid.x] = dm1;
    GroupMemoryBarrierWithGroupSync();

    if (((gtid.x | gtid.y) & 1u) == 0u) {
        float dm2 = DepthMipFilter(
            gs_d[gtid.y][gtid.x],
            gs_d[gtid.y][gtid.x + 1u],
            gs_d[gtid.y + 1u][gtid.x],
            gs_d[gtid.y + 1u][gtid.x + 1u]);
        uint2 c2 = dtid.xy >> 1u;
        uint2 dim2 = max(dim1 >> 1u, 1u);
        if (c2.x < dim2.x && c2.y < dim2.y) uMip2[c2] = dm2;
        gs_d[gtid.y][gtid.x] = dm2;
    }
    GroupMemoryBarrierWithGroupSync();

    if (((gtid.x | gtid.y) & 3u) == 0u) {
        float dm3 = DepthMipFilter(
            gs_d[gtid.y][gtid.x],
            gs_d[gtid.y][gtid.x + 2u],
            gs_d[gtid.y + 2u][gtid.x],
            gs_d[gtid.y + 2u][gtid.x + 2u]);
        uint2 c3 = dtid.xy >> 2u;
        uint2 dim3 = max(max(dim1 >> 1u, 1u) >> 1u, 1u);
        if (c3.x < dim3.x && c3.y < dim3.y) uMip3[c3] = dm3;
        gs_d[gtid.y][gtid.x] = dm3;
    }
    GroupMemoryBarrierWithGroupSync();

    if (gtid.x == 0u && gtid.y == 0u) {
        float dm4 = DepthMipFilter(gs_d[0][0], gs_d[0][4], gs_d[4][0], gs_d[4][4]);
        uint2 c4 = dtid.xy >> 3u;
        uint2 dim4 = max(max(max(dim1 >> 1u, 1u) >> 1u, 1u) >> 1u, 1u);
        if (c4.x < dim4.x && c4.y < dim4.y) uMip4[c4] = dm4;
    }
}
