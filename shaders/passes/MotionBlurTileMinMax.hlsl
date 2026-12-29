#include "passes/MotionBlurCommon.hlsli"

Texture2D<float2>             g_mvTex           : register(t0);
Texture2D<float>              g_linearDepthTex  : register(t1);
RWTexture2D<float2>           g_tileMaxOut      : register(u0);
RWTexture2D<float4>           g_tileBoundsOut   : register(u1);
RWTexture2D<float4>           g_halfVelDepthOut : register(u2);
SamplerState                  g_ptClamp         : register(s0);

#ifndef MV_RES_MODE
#define MV_RES_MODE 0
#endif

float2 EvalClampedVelPx(uint2 c) {
    float2 uv = (float2(c) + 0.5f) * g_rcpFrame;
    return EvalClampedVelPxFromMv(g_mvTex.SampleLevel(g_ptClamp, uv, 0.0f), uv);
}

groupshared float2 gs_maxVel[64];
groupshared float4 gs_bounds[64];

[numthreads(8, 8, 1)]
void CS_TileMinMax(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    if (gid.x >= g_tileDims.x || gid.y >= g_tileDims.y) {
        return;
    }

    uint2  basePx = gid.xy * 16u + gtid.xy * 2u;
    float2 bestV;
    float2 minV;
    float2 maxV;

#if (MV_RES_MODE == 2) && !RADIAL_BLUR
    // Exact 2:1 MV/depth vs color resolution (e.g. 720p -> 1440p): all 4 pixels in
    // each 2x2 block map to the exact same MV and linear-depth texel.
    int3   halfCoord = int3(int2(gid.xy * 8u + gtid.xy), 0);
    float2 mv        = g_mvTex.Load(halfCoord);
    float  repZ      = ClampDepth(g_linearDepthTex.Load(halfCoord));
    if (!all(isfinite(mv))) {
        mv = float2(0.0f, 0.0f);
    }
    float2 repV = ClampVelPx(mv * g_velScalePx);
    bestV = repV;
    minV  = repV;
    maxV  = repV;

    // When jittered MV/depth are paired with unjittered post-AA color, check the
    // 1-internal-texel neighbors in the jitter direction so silhouette edges do not
    // expose background depth/velocity on foreground pixels.
    if (any(g_mvDepthJitterStepUv != 0.0f)) {
        float2 uvHalf     = (float2(basePx) + 1.0f) * g_rcpFrame;
        float  snapThresh = max(0.05f, 0.02f * repZ);
        float  bestJZ     = repZ;
        float2 bestJUv    = uvHalf;
        float2 jOff[3]    = {
            float2(g_mvDepthJitterStepUv.x, 0.0f),
            float2(0.0f, g_mvDepthJitterStepUv.y),
            g_mvDepthJitterStepUv
        };
        [unroll]
        for (uint ji = 0u; ji < 3u; ++ji) {
            float2 uJ = saturate(uvHalf + jOff[ji]);
            float  zJ = ClampDepth(g_linearDepthTex.SampleLevel(g_ptClamp, uJ, 0.0f));
            if (zJ < bestJZ) {
                bestJZ  = zJ;
                bestJUv = uJ;
            }
        }
        if (bestJZ < repZ - snapThresh) {
            float2 mvJ = g_mvTex.SampleLevel(g_ptClamp, bestJUv, 0.0f);
            repZ = bestJZ;
            repV = ClampVelPx((all(isfinite(mvJ)) ? mvJ : float2(0.0f, 0.0f)) * g_velScalePx);
            minV = min(minV, repV);
            maxV = max(maxV, repV);
            if (dot(repV, repV) > dot(bestV, bestV)) {
                bestV = repV;
            }
        }
    }

    if (basePx.x < g_frameDims.x && basePx.y < g_frameDims.y) {
        g_halfVelDepthOut[gid.xy * 8u + gtid.xy] = float4(repV, repZ, 0.0f);
    }
#else
#if (MV_RES_MODE == 1) && !RADIAL_BLUR
    // Exact 1:1 MV/depth vs color resolution: 3 hardware Gather ops replace 8 SampleLevels.
    // Gather layout for uv at center of 2x2 block: w=(0,0), z=(1,0), x=(0,1), y=(1,1).
    float2 uv2x2 = (float2(basePx) + 1.0f) * g_rcpFrame;
    float4 mvR   = g_mvTex.GatherRed(g_ptClamp, uv2x2);
    float4 mvG   = g_mvTex.GatherGreen(g_ptClamp, uv2x2);
    float4 z4    = g_linearDepthTex.GatherRed(g_ptClamp, uv2x2);

    float2 mv00  = float2(mvR.w, mvG.w);
    float2 mv10  = float2(mvR.z, mvG.z);
    float2 mv01  = float2(mvR.x, mvG.x);
    float2 mv11  = float2(mvR.y, mvG.y);

    float2 v00   = ClampVelPx((all(isfinite(mv00)) ? mv00 : float2(0.0f, 0.0f)) * g_velScalePx);
    float2 v10   = ClampVelPx((all(isfinite(mv10)) ? mv10 : float2(0.0f, 0.0f)) * g_velScalePx);
    float2 v01   = ClampVelPx((all(isfinite(mv01)) ? mv01 : float2(0.0f, 0.0f)) * g_velScalePx);
    float2 v11   = ClampVelPx((all(isfinite(mv11)) ? mv11 : float2(0.0f, 0.0f)) * g_velScalePx);

    float z00 = ClampDepth(z4.w);
    float z10 = ClampDepth(z4.z);
    float z01 = ClampDepth(z4.x);
    float z11 = ClampDepth(z4.y);
#else
    uint2 maxPx  = g_frameDims - 1u;
    uint2 c00    = min(basePx + uint2(0u, 0u), maxPx);
    uint2 c10    = min(basePx + uint2(1u, 0u), maxPx);
    uint2 c01    = min(basePx + uint2(0u, 1u), maxPx);
    uint2 c11    = min(basePx + uint2(1u, 1u), maxPx);

    float2 v00 = EvalClampedVelPx(c00);
    float2 v10 = EvalClampedVelPx(c10);
    float2 v01 = EvalClampedVelPx(c01);
    float2 v11 = EvalClampedVelPx(c11);

    float z00 = ClampDepth(g_linearDepthTex.SampleLevel(g_ptClamp, (float2(c00) + 0.5f) * g_rcpFrame, 0.0f));
    float z10 = ClampDepth(g_linearDepthTex.SampleLevel(g_ptClamp, (float2(c10) + 0.5f) * g_rcpFrame, 0.0f));
    float z01 = ClampDepth(g_linearDepthTex.SampleLevel(g_ptClamp, (float2(c01) + 0.5f) * g_rcpFrame, 0.0f));
    float z11 = ClampDepth(g_linearDepthTex.SampleLevel(g_ptClamp, (float2(c11) + 0.5f) * g_rcpFrame, 0.0f));
#endif

    float  repZ = z00;
    float2 repV = v00;
    if (z10 < repZ) { repZ = z10; repV = v10; }
    if (z01 < repZ) { repZ = z01; repV = v01; }
    if (z11 < repZ) { repZ = z11; repV = v11; }

    bestV = v00;
    float bestL = dot(v00, v00);
    float l10   = dot(v10, v10);
    if (l10 > bestL) { bestV = v10; bestL = l10; }
    float l01   = dot(v01, v01);
    if (l01 > bestL) { bestV = v01; bestL = l01; }
    float l11   = dot(v11, v11);
    if (l11 > bestL) { bestV = v11; }

    minV = min(min(v00, v10), min(v01, v11));
    maxV = max(max(v00, v10), max(v01, v11));

    if (any(g_mvDepthJitterStepUv != 0.0f)) {
        float snapThresh = max(0.05f, 0.02f * repZ);
#if (MV_RES_MODE == 1) && !RADIAL_BLUR
        float  bestJZ    = repZ;
        float2 bestJUv   = uv2x2;
        uint   bestJComp = 0u;
        float2 jOff[3]   = {
            float2(g_mvDepthJitterStepUv.x, 0.0f),
            float2(0.0f, g_mvDepthJitterStepUv.y),
            g_mvDepthJitterStepUv
        };
        [unroll]
        for (uint ji = 0u; ji < 3u; ++ji) {
            float2 uJ  = saturate(uv2x2 + jOff[ji]);
            float4 z4J = g_linearDepthTex.GatherRed(g_ptClamp, uJ);
            float  zJw = ClampDepth(z4J.w);
            float  zJz = ClampDepth(z4J.z);
            float  zJx = ClampDepth(z4J.x);
            float  zJy = ClampDepth(z4J.y);
            if (zJw < bestJZ) { bestJZ = zJw; bestJUv = uJ; bestJComp = 0u; }
            if (zJz < bestJZ) { bestJZ = zJz; bestJUv = uJ; bestJComp = 1u; }
            if (zJx < bestJZ) { bestJZ = zJx; bestJUv = uJ; bestJComp = 2u; }
            if (zJy < bestJZ) { bestJZ = zJy; bestJUv = uJ; bestJComp = 3u; }
        }
        if (bestJZ < repZ - snapThresh) {
            float4 mvRJ = g_mvTex.GatherRed(g_ptClamp, bestJUv);
            float4 mvGJ = g_mvTex.GatherGreen(g_ptClamp, bestJUv);
            float2 mvJ  = (bestJComp == 0u) ? float2(mvRJ.w, mvGJ.w) :
                          (bestJComp == 1u) ? float2(mvRJ.z, mvGJ.z) :
                          (bestJComp == 2u) ? float2(mvRJ.x, mvGJ.x) :
                                              float2(mvRJ.y, mvGJ.y);
            repZ = bestJZ;
            repV = ClampVelPx((all(isfinite(mvJ)) ? mvJ : float2(0.0f, 0.0f)) * g_velScalePx);
            minV = min(minV, repV);
            maxV = max(maxV, repV);
            if (dot(repV, repV) > dot(bestV, bestV)) {
                bestV = repV;
            }
        }
#else
        float2 step  = g_mvDepthJitterStepUv;
        float  edgeX = (float(basePx.x) + ((step.x > 0.0f) ? 1.5f : 0.5f)) * g_rcpFrame.x + step.x;
        float  edgeY = (float(basePx.y) + ((step.y > 0.0f) ? 1.5f : 0.5f)) * g_rcpFrame.y + step.y;
        float  x0    = (float(basePx.x) + 0.5f) * g_rcpFrame.x;
        float  x1    = (float(basePx.x) + 1.5f) * g_rcpFrame.x;
        float  y0    = (float(basePx.y) + 0.5f) * g_rcpFrame.y;
        float  y1    = (float(basePx.y) + 1.5f) * g_rcpFrame.y;
        float2 jUvs[5] = {
            float2(edgeX, y0),
            float2(edgeX, y1),
            float2(x0, edgeY),
            float2(x1, edgeY),
            float2(edgeX, edgeY)
        };
        float  bestJZ  = repZ;
        float2 bestJUv = float2(x0, y0);
        [unroll]
        for (uint ji = 0u; ji < 5u; ++ji) {
            float2 uJ = saturate(jUvs[ji]);
            float  zJ = ClampDepth(g_linearDepthTex.SampleLevel(g_ptClamp, uJ, 0.0f));
            if (zJ < bestJZ) {
                bestJZ  = zJ;
                bestJUv = uJ;
            }
        }
        if (bestJZ < repZ - snapThresh) {
            repZ = bestJZ;
            repV = EvalClampedVelPxFromMv(g_mvTex.SampleLevel(g_ptClamp, bestJUv, 0.0f), bestJUv);
            minV = min(minV, repV);
            maxV = max(maxV, repV);
            if (dot(repV, repV) > dot(bestV, bestV)) {
                bestV = repV;
            }
        }
#endif
    }

    if (basePx.x < g_frameDims.x && basePx.y < g_frameDims.y) {
        g_halfVelDepthOut[gid.xy * 8u + gtid.xy] = float4(repV, repZ, 0.0f);
    }
#endif

    uint tid = gtid.y * 8u + gtid.x;
    gs_maxVel[tid] = bestV;
    gs_bounds[tid] = float4(minV, maxV);
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for (uint stride = 32u; stride > 0u; stride >>= 1u) {
        if (tid < stride) {
            float2 a = gs_maxVel[tid];
            float2 b = gs_maxVel[tid + stride];
            if (dot(b, b) > dot(a, a)) {
                gs_maxVel[tid] = b;
            }
            float4 b0 = gs_bounds[tid];
            float4 b1 = gs_bounds[tid + stride];
            gs_bounds[tid] = float4(min(b0.xy, b1.xy), max(b0.zw, b1.zw));
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (tid == 0u) {
        g_tileMaxOut[gid.xy]    = gs_maxVel[0];
        g_tileBoundsOut[gid.xy] = gs_bounds[0];
    }
}
