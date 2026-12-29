// Pass 1: Full-coverage 16x16 strided FP32 luminance reduction (Rec.709).
// Visits 100% of pixels inside [gRectMin, gRectMax) with warp-coalesced loads,
// guarding against NaN/Inf/negative HDR values before log(lum + 1e-5).
#include "passes/AutoExposureCommon.hlsli"

Texture2D<float4>          gHdrTex     : register(t0);
RWStructuredBuffer<float2> gPartialOut : register(u0);

[numthreads(16, 16, 1)]
void CS_LogLumaReduce1(
    uint3 gid  : SV_GroupID,
    uint3 gtid : SV_GroupThreadID,
    uint  gidx : SV_GroupIndex)
{
    float localSum   = 0.0f;
    float localCount = 0.0f;

    const uint startX = gRectMinX + gid.x * 16u + gtid.x;
    const uint startY = gRectMinY + gid.y * 16u + gtid.y;

    for (uint y = startY; y < gRectMaxY; y += 256u)
    {
        for (uint x = startX; x < gRectMaxX; x += 256u)
        {
            float3 rgb = gHdrTex.Load(int3(x, y, 0)).rgb;
            if (all(isfinite(rgb)))
            {
                float lum = dot(max(rgb, 0.0f), gLumaWeightsScaled);
                if (isfinite(lum))
                {
                    localSum   += (gUseLogAverage != 0u) ? log(lum + 1e-5f) : lum;
                    localCount += 1.0f;
                }
            }
        }
    }

    gsSum[gidx]   = localSum;
    gsCount[gidx] = localCount;
    Reduce256Lds(gidx);

    if (gidx == 0u)
    {
        gPartialOut[gid.y * 16u + gid.x] = float2(gsSum[0], gsCount[0]);
    }
}
