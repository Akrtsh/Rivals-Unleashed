// Pass 1: Full-coverage 16x16 strided FP32 luminance reduction (Rec.709).
// Visits 100% of pixels inside [gRectMin, gRectMax) with warp-coalesced loads,
// guarding against NaN/Inf/negative HDR values before log(lum + 1e-5).

Texture2D<float4>          gHdrTex     : register(t0);
RWStructuredBuffer<float2> gPartialOut : register(u0);

cbuffer AutoExposureParams : register(b0)
{
    uint   gRectMinX;
    uint   gRectMinY;
    uint   gRectMaxX;
    uint   gRectMaxY;

    float3 gLumaWeightsScaled;
    uint   gUseLogAverage;

    uint   gPartialCount;
    uint   gRowStride;
    uint2  gPad;
};

groupshared float gsSum[256];
groupshared float gsCount[256];

bool IsFiniteF32(float x)
{
    return (asuint(x) & 0x7F800000u) != 0x7F800000u;
}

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
    const uint stepY  = 256u;

    for (uint y = startY; y < gRectMaxY; y += stepY)
    {
        for (uint x = startX; x < gRectMaxX; x += 256u)
        {
            float3 rgb = gHdrTex.Load(int3(x, y, 0)).rgb;
            if (IsFiniteF32(rgb.r) && IsFiniteF32(rgb.g) && IsFiniteF32(rgb.b))
            {
                rgb = max(rgb, 0.0f);
                float lum = dot(rgb, gLumaWeightsScaled);
                if (IsFiniteF32(lum))
                {
                    localSum   += (gUseLogAverage != 0u) ? log(lum + 1e-5f) : lum;
                    localCount += 1.0f;
                }
            }
        }
    }

    gsSum[gidx]   = localSum;
    gsCount[gidx] = localCount;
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
        gPartialOut[gid.y * 16u + gid.x] = float2(gsSum[0], gsCount[0]);
    }
}
