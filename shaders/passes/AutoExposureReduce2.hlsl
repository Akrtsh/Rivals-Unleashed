// Pass 2: Reduces the 256 partial group sums into a single 16-byte FP32 result.

StructuredBuffer<float2>   gPartialIn : register(t0);
RWStructuredBuffer<float4> gFinalOut  : register(u0);

cbuffer AutoExposureParams : register(b0)
{
    uint   gRectMinX;
    uint   gRectMinY;
    uint   gRectMaxX;
    uint   gRectMaxY;

    float3 gLumaWeightsScaled;
    uint   gUseLogAverage;

    uint   gPartialCount;
    uint3  gPad;
};

groupshared float gsSum[256];
groupshared float gsCount[256];

bool IsFiniteF32(float x)
{
    return (asuint(x) & 0x7F800000u) != 0x7F800000u;
}

[numthreads(256, 1, 1)]
void CS_LogLumaReduce2(uint gidx : SV_GroupIndex)
{
    float2 p = (gidx < gPartialCount) ? gPartialIn[gidx] : float2(0.0f, 0.0f);
    gsSum[gidx]   = IsFiniteF32(p.x) ? p.x : 0.0f;
    gsCount[gidx] = IsFiniteF32(p.y) ? p.y : 0.0f;
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for (uint stride = 128u; stride > 0u; stride >>= 1u)
    {
        if (gidx < stride)
        {
            gsSum[gidx]   += gsSum[gidx + stride];
            gsCount[gidx] += gsCount[gidx + stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (gidx == 0u)
    {
        float totalCount = gsCount[0];
        float meanVal    = (totalCount > 0.5f) ? (gsSum[0] / totalCount) : 0.0f;
        gFinalOut[0]     = float4(meanVal, totalCount, (float)gUseLogAverage, 0.0f);
    }
}
