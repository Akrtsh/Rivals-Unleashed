#include "passes/UpscalerFsr1Easu.hlsl"

RWTexture2D<unorm float4> g_easuOut : register(u0);

groupshared float3 gs_rgb[400];
groupshared float  gs_luma[400];

uint LdsIdx(int2 p, int2 origin, int stride)
{
    int2 rel = p - origin;
    return (uint)(rel.y * stride + rel.x);
}

[numthreads(16, 16, 1)]
void CS_Fsr1Easu(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint3 dtid : SV_DispatchThreadID)
{
    int2 minFp     = int2(floor(float2(gid.xy * 16u) * g_con0.xy + g_con0.zw));
    int2 maxFp     = int2(floor(float2(gid.xy * 16u + 15u) * g_con0.xy + g_con0.zw));
    int2 srcOrigin = minFp - int2(1, 1);
    int2 srcSpan   = min((maxFp + int2(2, 2)) - srcOrigin + int2(1, 1), int2(20, 20));
    int2 srcMax    = int2((int)g_srcDims.x - 1, (int)g_srcDims.y - 1);

    uint tid      = gtid.y * 16u + gtid.x;
    uint totalSrc = (uint)(srcSpan.x * srcSpan.y);
    for (uint idx = tid; idx < totalSrc; idx += 256u)
    {
        int ly = (int)(idx / (uint)srcSpan.x);
        int lx = (int)(idx - (uint)(ly * srcSpan.x));
        int2 sc = clamp(srcOrigin + int2(lx, ly), int2(0, 0), srcMax);
        float3 c = g_srcTex.Load(int3(sc, 0)).rgb;
        gs_rgb[idx] = c;
        gs_luma[idx] = EasuLuma(c);
    }

    GroupMemoryBarrierWithGroupSync();

    if (dtid.x >= g_dstDims.x || dtid.y >= g_dstDims.y)
    {
        return;
    }

    float2 pp = float2(dtid.xy) * g_con0.xy + g_con0.zw;
    float2 fp = floor(pp);
    pp -= fp;
    int2 fpi = int2(fp);

    uint iB = LdsIdx(fpi + int2( 0, -1), srcOrigin, srcSpan.x);
    uint iC = LdsIdx(fpi + int2( 1, -1), srcOrigin, srcSpan.x);
    uint iE = LdsIdx(fpi + int2(-1,  0), srcOrigin, srcSpan.x);
    uint iF = LdsIdx(fpi + int2( 0,  0), srcOrigin, srcSpan.x);
    uint iG = LdsIdx(fpi + int2( 1,  0), srcOrigin, srcSpan.x);
    uint iH = LdsIdx(fpi + int2( 2,  0), srcOrigin, srcSpan.x);
    uint iI = LdsIdx(fpi + int2(-1,  1), srcOrigin, srcSpan.x);
    uint iJ = LdsIdx(fpi + int2( 0,  1), srcOrigin, srcSpan.x);
    uint iK = LdsIdx(fpi + int2( 1,  1), srcOrigin, srcSpan.x);
    uint iL = LdsIdx(fpi + int2( 2,  1), srcOrigin, srcSpan.x);
    uint iN = LdsIdx(fpi + int2( 0,  2), srcOrigin, srcSpan.x);
    uint iO = LdsIdx(fpi + int2( 1,  2), srcOrigin, srcSpan.x);

    g_easuOut[dtid.xy] = EvalEasu(
        pp,
        gs_rgb[iB], gs_rgb[iC], gs_rgb[iE], gs_rgb[iF],
        gs_rgb[iG], gs_rgb[iH], gs_rgb[iI], gs_rgb[iJ],
        gs_rgb[iK], gs_rgb[iL], gs_rgb[iN], gs_rgb[iO],
        gs_luma[iB], gs_luma[iC], gs_luma[iE], gs_luma[iF],
        gs_luma[iG], gs_luma[iH], gs_luma[iI], gs_luma[iJ],
        gs_luma[iK], gs_luma[iL], gs_luma[iN], gs_luma[iO]);
}
