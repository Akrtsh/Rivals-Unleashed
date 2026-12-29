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

void Reduce256Lds(uint gidx)
{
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
}
