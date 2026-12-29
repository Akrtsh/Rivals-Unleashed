// Pass 2: Reduces the 256 partial group sums into a single 16-byte FP32 result.
#include "passes/AutoExposureCommon.hlsli"

StructuredBuffer<float2>   gPartialIn : register(t0);
RWStructuredBuffer<float4> gFinalOut  : register(u0);

[numthreads(256, 1, 1)]
void CS_LogLumaReduce2(uint gidx : SV_GroupIndex)
{
    float2 p = (gidx < gPartialCount) ? gPartialIn[gidx] : float2(0.0f, 0.0f);
    gsSum[gidx]   = isfinite(p.x) ? p.x : 0.0f;
    gsCount[gidx] = isfinite(p.y) ? p.y : 0.0f;
    Reduce256Lds(gidx);

    if (gidx == 0u)
    {
        float totalCount = gsCount[0];
        float meanVal    = (totalCount > 0.5f) ? (gsSum[0] / totalCount) : 0.0f;
        gFinalOut[0]     = float4(meanVal, totalCount, (float)gUseLogAverage, 0.0f);
    }
}
