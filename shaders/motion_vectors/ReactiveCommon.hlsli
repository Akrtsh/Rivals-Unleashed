#include "common/SanitizeHdr.hlsli"

cbuffer ReactiveCB : register(b0) {
    float2 g_rcpFullFrame;
    float  g_diffGain;
    float  g_diffThreshold;
    float  g_maxClamp;
    uint   g_isHalfRes;
    uint2  g_reactiveDims;
};

float ComputeReactiveDiff(float3 preTm, float3 postHdr, out float3 outPostTm) {
    float3 post = RuSanitizeHdr(postHdr, 65504.0f);
    float peak = max(post.r, max(post.g, post.b));
    float3 postTm = post * rcp(1.0f + peak);
    outPostTm = postTm;
    float3 diff = abs(postTm - preTm);
    float mag = max(diff.r, max(diff.g, diff.b)) + dot(diff, float3(0.299f, 0.587f, 0.114f)) * 0.5f;
    float r = saturate((mag - g_diffThreshold) * g_diffGain);
    return min(r, g_maxClamp);
}
