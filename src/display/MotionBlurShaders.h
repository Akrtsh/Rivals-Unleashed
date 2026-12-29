// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display::mb_detail {

// ---------------------------------------------------------------------------
// HLSL Shader Sources
// ---------------------------------------------------------------------------

inline constexpr char kHlslMotionBlurCommon[] = R"HLSL(
cbuffer MotionBlurCB : register(b0) {
    uint2  g_frameDims;
    uint2  g_tileDims;
    float2 g_rcpFrame;
    float2 g_velScalePx;
    float  g_maxBlurPx;
    float  g_centerBias;
    uint   g_maxTiles;
    uint   g_pad0;
    float4 g_radialParams;
    float  g_radialOffsetScaled;
    float  g_pairThresh2Px;
    float  g_pairThresh4Px;
    float  g_pairThresh6Px;
    float2 g_mvDepthJitterStepUv;
    float2 g_padJitter;
};

float ClampDepth(float d) {
    return (d > 0.001f && d < 1024.0f) ? d : 1024.0f;
}

float2 ClampVelPx(float2 vPx) {
    float lenSq = dot(vPx, vPx);
    float maxSq = g_maxBlurPx * g_maxBlurPx;
    if (lenSq > maxSq) {
        vPx *= (g_maxBlurPx * rsqrt(lenSq));
    }
    return vPx;
}

float2 EvalClampedVelPxFromMv(float2 mv, float2 uv) {
    if (!all(isfinite(mv))) {
        mv = float2(0.0f, 0.0f);
    }
    float2 vPx = mv * g_velScalePx;
#if RADIAL_BLUR
    float2 d    = g_radialParams.xy - uv;
    float2 rMag = saturate(abs(d) * g_radialParams.zw + g_radialOffsetScaled);
    vPx += sign(d) * rMag * float2(g_frameDims);
#endif
    return ClampVelPx(vPx);
}
)HLSL";

inline constexpr char kHlslMotionBlurTileMinMaxCs[] = R"HLSL(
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
)HLSL";

inline constexpr char kHlslMotionBlurScatter[] = R"HLSL(
Texture2D<float2> g_tileMaxTex : register(t0);

struct ScatterOut {
    float4 svPos : SV_Position;
    float2 vel   : TEXCOORD0;
};

ScatterOut VS_VelocityScatter(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    ScatterOut o;
    uint tx = iid % g_tileDims.x;
    uint ty = iid / g_tileDims.x;
    float2 v = g_tileMaxTex.Load(int3(tx, ty, 0));
    float lenSq = dot(v, v);
    if (lenSq < 0.25f) {
        o.svPos = float4(0.0f, 0.0f, 0.0f, 0.0f);
        o.vel   = float2(0.0f, 0.0f);
        return o;
    }

    float speed = sqrt(lenSq);
    float2 dir  = v / speed;
    float2 perp = float2(-dir.y, dir.x);

    float sx = ((vid & 1u) != 0u) ? 1.0f : -1.0f;
    float sy = ((vid & 2u) != 0u) ? 1.0f : -1.0f;

    // Conservative half-extents: half blur span + 1 full tile along motion axis,
    // and 1 full tile orthogonal for diagonal rotation and tile-lookup jitter.
    float extAlong = 0.5f * speed + 16.0f;
    float extPerp  = 16.0f;

    float2 centerPx = (float2(tx, ty) + 0.5f) * 16.0f - g_centerBias * v;
    float2 cornerPx = centerPx + dir * (sx * extAlong) + perp * (sy * extPerp);

    float2 tileGridPx = float2(g_tileDims) * 16.0f;
    float2 uv         = cornerPx / tileGridPx;
    float2 ndc        = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);

    // Encode smaller depth for faster velocities so hardware LESS depth keeps
    // the exact largest-magnitude vector without component-wise angle corruption.
    float z = saturate(1.0f - speed / max(g_maxBlurPx, 1.0f));
    o.svPos = float4(ndc, z, 1.0f);
    o.vel   = v;
    return o;
}

float2 PS_VelocityScatter(ScatterOut input) : SV_Target0 {
    return input.vel;
}
)HLSL";

inline constexpr char kHlslMotionBlurTileClassifyCs[] = R"HLSL(
Texture2D<float2> g_scatterMaxTex : register(t0);
Texture2D<float4> g_tileBoundsTex : register(t1);
RWBuffer<uint>    g_tileListOut   : register(u0);
RWBuffer<uint>    g_indirectArgs  : register(u1);

bool TileIsDiscontinuous(
    int2   tc,
    int2   maxTile,
    float2 vMax,
    float  speedSq,
    float  internalThreshSq,
    float  minSpeedSq,
    float  maxSpeedUpSq) {
    int2   c     = clamp(tc, int2(0, 0), maxTile);
    float4 b     = g_tileBoundsTex.Load(int3(c, 0));
    float2 vSpan = b.zw - b.xy;
    if (dot(vSpan, vSpan) >= internalThreshSq) {
        return true;
    }
    float2 vMid  = 0.5f * (b.xy + b.zw);
    float  midSq = dot(vMid, vMid);
    if (midSq < minSpeedSq || midSq > maxSpeedUpSq) {
        return true;
    }
    // Exact algebraic equivalent of dot(vMid, vMax) < 0.88 * sqrt(midSq) * sqrt(speedSq)
    // (0.88 * 0.88 = 0.7744) with zero sqrt calls.
    float dp = dot(vMid, vMax);
    if (dp < 0.0f || (dp * dp) < (0.7744f * midSq * speedSq)) {
        return true;
    }
    return false;
}

groupshared uint gs_bucketCount[9];
groupshared uint gs_bucketBase[9];

[numthreads(8, 8, 1)]
void CS_TileClassify(uint3 dtid : SV_DispatchThreadID, uint gidx : SV_GroupIndex) {
    if (gidx < 9u) {
        gs_bucketCount[gidx] = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    bool inBounds  = (dtid.x < g_tileDims.x && dtid.y < g_tileDims.y);
    uint bucket    = 0u;
    uint localSlot = 0u;

    if (inBounds) {
        int2   tile    = int2(dtid.xy);
        int2   maxTile = int2(g_tileDims) - 1;
        float2 vMax    = g_scatterMaxTex.Load(int3(tile, 0));
        float  speedSq = dot(vMax, vMax);

        if (speedSq >= 0.25f) {
            float maxSpeed         = sqrt(speedSq);
            float internalThresh   = max(2.5f, 0.22f * maxSpeed);
            float internalThreshSq = internalThresh * internalThresh;
            float minSpeed         = max(0.25f * maxSpeed, 0.55f * maxSpeed - 2.0f);
            float minSpeedSq       = minSpeed * minSpeed;
            float maxSpeedUp       = 1.65f * maxSpeed + 3.0f;
            float maxSpeedUpSq     = maxSpeedUp * maxSpeedUp;

            bool isBoundary = false;

            // Check immediate 3x3 ring around this tile to cover local discontinuities and tile jitter.
            for (int dy = -1; dy <= 1 && !isBoundary; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (TileIsDiscontinuous(tile + int2(dx, dy), maxTile, vMax, speedSq,
                                            internalThreshSq, minSpeedSq, maxSpeedUpSq)) {
                        isBoundary = true;
                        break;
                    }
                }
            }

            // Walk the exact 2D DDA footprint of this 16x16 tile along [centerBias - 0.5, centerBias + 0.5] * vMax
            // so fast uniform background tiles whose blur rays reach a static car, pole, or crossing object take
            // Tier 2, while smooth perspective road and wall gradients stay on Tier 1.
            if (!isBoundary && maxSpeed > 16.0f) {
                float2 vTile   = vMax * (1.0f / 16.0f);
                float2 p0      = float2(tile) + (g_centerBias - 0.5f) * vTile;
                float2 p1      = p0 + vTile;
                int2   base    = int2(floor(p0));
                int2   endBase = int2(floor(p1));

                if (TileIsDiscontinuous(base,              maxTile, vMax, speedSq, internalThreshSq, minSpeedSq, maxSpeedUpSq) ||
                    TileIsDiscontinuous(base + int2(1, 0), maxTile, vMax, speedSq, internalThreshSq, minSpeedSq, maxSpeedUpSq) ||
                    TileIsDiscontinuous(base + int2(0, 1), maxTile, vMax, speedSq, internalThreshSq, minSpeedSq, maxSpeedUpSq) ||
                    TileIsDiscontinuous(base + int2(1, 1), maxTile, vMax, speedSq, internalThreshSq, minSpeedSq, maxSpeedUpSq)) {
                    isBoundary = true;
                } else {
                    int   stepX   = (vTile.x >= 0.0f) ? 1 : -1;
                    int   stepY   = (vTile.y >= 0.0f) ? 1 : -1;
                    float tDeltaX = (abs(vTile.x) > 1e-6f) ? abs(1.0f / vTile.x) : 1e30f;
                    float tDeltaY = (abs(vTile.y) > 1e-6f) ? abs(1.0f / vTile.y) : 1e30f;
                    float nextX   = (vTile.x >= 0.0f) ? (float(base.x + 1) - p0.x) : (p0.x - float(base.x));
                    float nextY   = (vTile.y >= 0.0f) ? (float(base.y + 1) - p0.y) : (p0.y - float(base.y));
                    float tMaxX   = (abs(vTile.x) > 1e-6f) ? (nextX * tDeltaX) : 1e30f;
                    float tMaxY   = (abs(vTile.y) > 1e-6f) ? (nextY * tDeltaY) : 1e30f;
                    int   maxIter = min(abs(endBase.x - base.x) + abs(endBase.y - base.y), 40);
                    int   leadX   = (stepX > 0) ? 1 : 0;
                    int   leadY   = (stepY > 0) ? 1 : 0;

                    for (int iter = 0; iter < maxIter; ++iter) {
                        if (min(tMaxX, tMaxY) > 1.0001f) {
                            break;
                        }
                        if (tMaxX < tMaxY) {
                            base.x += stepX;
                            tMaxX  += tDeltaX;
                            if (TileIsDiscontinuous(base + int2(leadX, 0), maxTile, vMax, speedSq, internalThreshSq, minSpeedSq, maxSpeedUpSq) ||
                                TileIsDiscontinuous(base + int2(leadX, 1), maxTile, vMax, speedSq, internalThreshSq, minSpeedSq, maxSpeedUpSq)) {
                                isBoundary = true;
                                break;
                            }
                        } else {
                            base.y += stepY;
                            tMaxY  += tDeltaY;
                            if (TileIsDiscontinuous(base + int2(0, leadY), maxTile, vMax, speedSq, internalThreshSq, minSpeedSq, maxSpeedUpSq) ||
                                TileIsDiscontinuous(base + int2(1, leadY), maxTile, vMax, speedSq, internalThreshSq, minSpeedSq, maxSpeedUpSq)) {
                                isBoundary = true;
                                break;
                            }
                        }
                    }
                }
            }

            uint pairIdx = (maxSpeed <= g_pairThresh2Px) ? 0u :
                           ((maxSpeed <= g_pairThresh4Px) ? 1u :
                            ((maxSpeed <= g_pairThresh6Px) ? 2u : 3u));
            bucket = (isBoundary ? 5u : 1u) + pairIdx;
        }

        InterlockedAdd(gs_bucketCount[bucket], 1u, localSlot);
    }

    GroupMemoryBarrierWithGroupSync();

    if (gidx < 9u) {
        uint cnt  = gs_bucketCount[gidx];
        uint base = 0u;
        if (cnt > 0u) {
            InterlockedAdd(g_indirectArgs[gidx * 4u + 1u], cnt, base);
        }
        gs_bucketBase[gidx] = base;
    }

    GroupMemoryBarrierWithGroupSync();

    if (inBounds) {
        uint packed = (dtid.x & 0xFFFFu) | (dtid.y << 16u);
        g_tileListOut[bucket * g_maxTiles + gs_bucketBase[bucket] + localSlot] = packed;
    }
}
)HLSL";

inline constexpr char kHlslMotionBlurFilter[] = R"HLSL(
Buffer<uint>      g_tileList        : register(t0);
Texture2D<float2> g_vsScatterMaxTex : register(t1);

Texture2D<float4> g_hdrTex          : register(t0);
Texture2D<float2> g_mvTex           : register(t1);
Texture2D<float>  g_linearDepthTex  : register(t2);
Texture2D<float2> g_scatterMaxTex   : register(t3);
Texture2D<float4> g_halfVelDepthTex : register(t4);
SamplerState      g_linClamp        : register(s0);
SamplerState      g_ptClamp         : register(s1);

#ifndef PAIR_COUNT
#define PAIR_COUNT 8u
#endif
#ifndef TRAILING_SHUTTER
#define TRAILING_SHUTTER 0
#endif

struct TileQuadOut {
    float4 svPos : SV_Position;
};

struct TileQuadVelOut {
    float4                 svPos : SV_Position;
    nointerpolation float2 vMax  : TEXCOORD0;
};

float2 TileQuadCornerNdc(uint tx, uint ty, uint vid) {
    float  x0 = float(tx * 16u);
    float  y0 = float(ty * 16u);
    float  x1 = float(min((tx + 1u) * 16u, g_frameDims.x));
    float  y1 = float(min((ty + 1u) * 16u, g_frameDims.y));
    float2 px = float2(((vid & 1u) != 0u) ? x1 : x0, ((vid & 2u) != 0u) ? y1 : y0);
    float2 uv = px * g_rcpFrame;
    return float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
}

TileQuadOut VS_TileQuad(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    TileQuadOut o;
    uint packed = g_tileList[iid];
    uint tx     = packed & 0xFFFFu;
    uint ty     = packed >> 16u;
    o.svPos     = float4(TileQuadCornerNdc(tx, ty, vid), 0.0f, 1.0f);
    return o;
}

TileQuadVelOut VS_TileQuadVel(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    TileQuadVelOut o;
    uint packed = g_tileList[iid];
    uint tx     = packed & 0xFFFFu;
    uint ty     = packed >> 16u;
    o.svPos     = float4(TileQuadCornerNdc(tx, ty, vid), 0.0f, 1.0f);
    o.vMax      = g_vsScatterMaxTex.Load(int3(tx, ty, 0));
    return o;
}

float3 ReadColor(float3 c) {
    return RuSanitizeHdr(c, 65504.0f);
}

float SoftDepthCompare(float zFront, float zBack, float invSoftZ) {
    return saturate(1.0f - (zFront - zBack) * invSoftZ);
}

float VelocityReachAlongDir(float2 v, float2 stepDir, bool trailing) {
    float proj = dot(v, stepDir);
    return trailing ? max(proj, 0.0f) : (0.5f * abs(proj));
}

float3 EvalBoundaryPair(
    float2 uv,
    float3 cCenter,
    float2 vCenter,
    float  zCenter,
    float  invSoftZ,
    float2 stepVec,
    float  stepLen,
    float2 stepDir,
    float  reachC,
    bool   trailing,
    float  t) {
    float  uPos   = g_centerBias + 0.5f * t;
    float  uNeg   = g_centerBias - 0.5f * t;
    float  dPxPos = abs(uPos) * stepLen;
    float  dPxNeg = abs(uNeg) * stepLen;

    float2 rawUvPos = uv + (uPos * stepVec) * g_rcpFrame;
    float2 rawUvNeg = uv + (uNeg * stepVec) * g_rcpFrame;
    bool   inPos    = all(rawUvPos >= 0.0f) && all(rawUvPos <= 1.0f);
    bool   inNeg    = all(rawUvNeg >= 0.0f) && all(rawUvNeg <= 1.0f);
    float2 uvPos    = saturate(rawUvPos);
    float2 uvNeg    = saturate(rawUvNeg);

    float3 cPos  = ReadColor(g_hdrTex.SampleLevel(g_ptClamp, uvPos, 0.0f).rgb);
    float3 cNeg  = ReadColor(g_hdrTex.SampleLevel(g_ptClamp, uvNeg, 0.0f).rgb);
    float3 vzPos = g_halfVelDepthTex.SampleLevel(g_ptClamp, uvPos, 0.0f).xyz;
    float3 vzNeg = g_halfVelDepthTex.SampleLevel(g_ptClamp, uvNeg, 0.0f).xyz;
    float2 vPos  = vzPos.xy;
    float  zPos  = vzPos.z;
    float2 vNeg  = vzNeg.xy;
    float  zNeg  = vzNeg.z;

    float fgMargin   = clamp(0.02f * zCenter, 0.06f, 0.25f) * saturate(1.5f - reachC);
    float bgStaticZ  = zCenter + max(0.35f * zCenter, 1.5f);
    float velThresh  = 0.15f * reachC;
    float invVelSpan = rcp(max(0.35f * reachC, 1.0f));

    float reachPos        = VelocityReachAlongDir(vPos, stepDir, trailing);
    float fgPos           = SoftDepthCompare(zPos + fgMargin, zCenter, invSoftZ);
    float bgPos           = SoftDepthCompare(zCenter, zPos, invSoftZ);
    float bgStaticGatePos = saturate((zPos - bgStaticZ) * invSoftZ);
    float velMatchPos     = saturate((reachPos - velThresh) * invVelSpan);
    float effBgPos        = bgPos * max(velMatchPos, bgStaticGatePos);
    float covPosS         = saturate((reachPos - dPxPos) + 0.5f);
    float covPosC         = saturate((reachC   - dPxPos) + 0.5f);
    float wPos            = inPos ? saturate(max(fgPos * covPosS, effBgPos * covPosC)) : 0.0f;

    float reachNeg        = VelocityReachAlongDir(vNeg, stepDir, trailing);
    float fgNeg           = SoftDepthCompare(zNeg + fgMargin, zCenter, invSoftZ);
    float bgNeg           = SoftDepthCompare(zCenter, zNeg, invSoftZ);
    float bgStaticGateNeg = saturate((zNeg - bgStaticZ) * invSoftZ);
    float velMatchNeg     = saturate((reachNeg - velThresh) * invVelSpan);
    float effBgNeg        = bgNeg * max(velMatchNeg, bgStaticGateNeg);
    float covNegS         = saturate((reachNeg - dPxNeg) + 0.5f);
    float covNegC         = saturate((reachC   - dPxNeg) + 0.5f);
    float wNeg            = inNeg ? saturate(max(fgNeg * covNegS, effBgNeg * covNegC)) : 0.0f;

    // Mirror the opposite valid sample when a moving surface is occluded by a closer or
    // stationary silhouette or goes off-screen. Accept both background samples and continuous
    // sloped surfaces (same velocity direction, compatible depth) while rejecting static
    // occluders and unrelated much-closer foreground objects.
    float  minMirrorZ    = 0.45f * zCenter;
    bool   posOccludedBg = (!inPos || effBgPos < 0.5f) && (wPos < 0.5f) && (covPosC > 0.5f);
    bool   negOccludedBg = (!inNeg || effBgNeg < 0.5f) && (wNeg < 0.5f) && (covNegC > 0.5f);
    bool   canMirrorNeg  = inNeg && (wNeg > 0.5f) &&
                           ((effBgNeg > 0.5f) ||
                            ((velMatchNeg > 0.5f) && (dot(vNeg, vCenter) > 0.0f) && (zNeg >= minMirrorZ)));
    bool   canMirrorPos  = inPos && (wPos > 0.5f) &&
                           ((effBgPos > 0.5f) ||
                            ((velMatchPos > 0.5f) && (dot(vPos, vCenter) > 0.0f) && (zPos >= minMirrorZ)));
    float3 fillPos       = (posOccludedBg && canMirrorNeg) ? cNeg : cCenter;
    float3 fillNeg       = (negOccludedBg && canMirrorPos) ? cPos : cCenter;

    return lerp(fillPos, cPos, wPos) + lerp(fillNeg, cNeg, wNeg);
}

// Specialized symmetric centered-shutter pair (centerBias == 0, dPxPos == dPxNeg).
float3 EvalBoundaryPairCentered(
    float2 uv,
    float3 cCenter,
    float2 vCenter,
    float  zCenter,
    float  invSoftZ,
    float2 halfStepUv,
    float  halfStepLen,
    float2 halfStepDir,
    float  reachC,
    float  t) {
    float  dPx      = t * halfStepLen;
    float2 offUv    = t * halfStepUv;
    float2 rawUvPos = uv + offUv;
    float2 rawUvNeg = uv - offUv;
    bool   inPos    = all(rawUvPos >= 0.0f) && all(rawUvPos <= 1.0f);
    bool   inNeg    = all(rawUvNeg >= 0.0f) && all(rawUvNeg <= 1.0f);
    float2 uvPos    = saturate(rawUvPos);
    float2 uvNeg    = saturate(rawUvNeg);

    float3 cPos  = ReadColor(g_hdrTex.SampleLevel(g_ptClamp, uvPos, 0.0f).rgb);
    float3 cNeg  = ReadColor(g_hdrTex.SampleLevel(g_ptClamp, uvNeg, 0.0f).rgb);
    float3 vzPos = g_halfVelDepthTex.SampleLevel(g_ptClamp, uvPos, 0.0f).xyz;
    float3 vzNeg = g_halfVelDepthTex.SampleLevel(g_ptClamp, uvNeg, 0.0f).xyz;
    float2 vPos  = vzPos.xy;
    float  zPos  = vzPos.z;
    float2 vNeg  = vzNeg.xy;
    float  zNeg  = vzNeg.z;

    float fgMargin   = clamp(0.02f * zCenter, 0.06f, 0.25f) * saturate(1.5f - reachC);
    float bgStaticZ  = zCenter + max(0.35f * zCenter, 1.5f);
    float velThresh  = 0.15f * reachC;
    float invVelSpan = rcp(max(0.35f * reachC, 1.0f));

    float covC            = saturate((reachC - dPx) + 0.5f);
    float reachPos        = abs(dot(vPos, halfStepDir));
    float fgPos           = SoftDepthCompare(zPos + fgMargin, zCenter, invSoftZ);
    float bgPos           = SoftDepthCompare(zCenter, zPos, invSoftZ);
    float bgStaticGatePos = saturate((zPos - bgStaticZ) * invSoftZ);
    float velMatchPos     = saturate((reachPos - velThresh) * invVelSpan);
    float effBgPos        = bgPos * max(velMatchPos, bgStaticGatePos);
    float covPosS         = saturate((reachPos - dPx) + 0.5f);
    float wPos            = inPos ? saturate(max(fgPos * covPosS, effBgPos * covC)) : 0.0f;

    float reachNeg        = abs(dot(vNeg, halfStepDir));
    float fgNeg           = SoftDepthCompare(zNeg + fgMargin, zCenter, invSoftZ);
    float bgNeg           = SoftDepthCompare(zCenter, zNeg, invSoftZ);
    float bgStaticGateNeg = saturate((zNeg - bgStaticZ) * invSoftZ);
    float velMatchNeg     = saturate((reachNeg - velThresh) * invVelSpan);
    float effBgNeg        = bgNeg * max(velMatchNeg, bgStaticGateNeg);
    float covNegS         = saturate((reachNeg - dPx) + 0.5f);
    float wNeg            = inNeg ? saturate(max(fgNeg * covNegS, effBgNeg * covC)) : 0.0f;

    float  minMirrorZ    = 0.45f * zCenter;
    bool   posOccludedBg = (!inPos || effBgPos < 0.5f) && (wPos < 0.5f) && (covC > 0.5f);
    bool   negOccludedBg = (!inNeg || effBgNeg < 0.5f) && (wNeg < 0.5f) && (covC > 0.5f);
    bool   canMirrorNeg  = inNeg && (wNeg > 0.5f) &&
                           ((effBgNeg > 0.5f) ||
                            ((velMatchNeg > 0.5f) && (dot(vNeg, vCenter) > 0.0f) && (zNeg >= minMirrorZ)));
    bool   canMirrorPos  = inPos && (wPos > 0.5f) &&
                           ((effBgPos > 0.5f) ||
                            ((velMatchPos > 0.5f) && (dot(vPos, vCenter) > 0.0f) && (zPos >= minMirrorZ)));
    float3 fillPos       = (posOccludedBg && canMirrorNeg) ? cNeg : cCenter;
    float3 fillNeg       = (negOccludedBg && canMirrorPos) ? cPos : cCenter;

    return lerp(fillPos, cPos, wPos) + lerp(fillNeg, cNeg, wNeg);
}

// Tier 0: Static tile passthrough (single HDR load, minimal registers).
float4 PS_Tier0_Copy(TileQuadOut input) : SV_Target0 {
    return g_hdrTex.Load(int3(int2(input.svPos.xy), 0));
}

// Tier 1: Uniform motion fast path (color-only unrolled gather, zero depth/neighbor MV reads).
float4 PS_Tier1_Uniform(TileQuadOut input) : SV_Target0 {
    int2   px   = int2(input.svPos.xy);
    float4 hdrC = g_hdrTex.Load(int3(px, 0));
    float2 uv   = input.svPos.xy * g_rcpFrame;
    float2 vC   = EvalClampedVelPxFromMv(g_mvTex.SampleLevel(g_ptClamp, uv, 0.0f), uv);
    if (dot(vC, vC) < 0.25f) {
        return hdrC;
    }

    float  j      = RuInterleavedGradientNoise(input.svPos.xy);
    float2 biasUv = (g_centerBias * vC) * g_rcpFrame;
    float2 halfUv = (0.5f * vC) * g_rcpFrame;
    float3 accum  = float3(0.0f, 0.0f, 0.0f);
    float  wSum   = 0.0f;

    [unroll]
    for (uint k = 0u; k < PAIR_COUNT; ++k) {
        float  t   = (float(k) + j) * (1.0f / float(PAIR_COUNT));
        float2 off = halfUv * t;
        float2 uvP = uv + biasUv + off;
        float2 uvN = uv + biasUv - off;
        float  wP  = (all(uvP >= 0.0f) && all(uvP <= 1.0f)) ? 1.0f : 0.0f;
        float  wN  = (all(uvN >= 0.0f) && all(uvN <= 1.0f)) ? 1.0f : 0.0f;
        float3 cP  = ReadColor(g_hdrTex.SampleLevel(g_linClamp, saturate(uvP), 0.0f).rgb);
        float3 cN  = ReadColor(g_hdrTex.SampleLevel(g_linClamp, saturate(uvN), 0.0f).rgb);
        accum += cP * wP + cN * wN;
        wSum  += wP + wN;
    }

    return float4((wSum > 0.5f) ? (accum / wSum) : ReadColor(hdrC.rgb), hdrC.a);
}

// Tier 2: Boundary reconstruction (fully unrolled per pair count, Jimenez Soft-Z + Guertin dual-direction).
float4 PS_Tier2_Boundary(TileQuadVelOut input) : SV_Target0 {
    int2   px      = int2(input.svPos.xy);
    float4 hdrC    = g_hdrTex.Load(int3(px, 0));
    float3 cCenter = ReadColor(hdrC.rgb);
    float2 uv      = input.svPos.xy * g_rcpFrame;
    float2 vC      = EvalClampedVelPxFromMv(g_mvTex.SampleLevel(g_ptClamp, uv, 0.0f), uv);
    float  lenC    = length(vC);

    float  jTileX  = RuInterleavedGradientNoise(input.svPos.xy + float2(17.0f, 31.0f));
    float  jTileY  = RuInterleavedGradientNoise(input.svPos.xy + float2(43.0f, 11.0f));
    int2   jitTile = clamp(int2(floor((input.svPos.xy + (float2(jTileX, jTileY) - 0.5f) * 8.0f) * (1.0f / 16.0f))),
                           int2(0, 0), int2(g_tileDims) - 1);
    float2 vDom    = g_scatterMaxTex.Load(int3(jitTile, 0));
    float  lenDom  = length(vDom);
    if (lenDom < 0.5f) {
        vDom   = input.vMax;
        lenDom = length(vDom);
    }
    if (max(lenC, lenDom) < 0.5f) {
        return hdrC;
    }

    float  zCenter  = ClampDepth(g_linearDepthTex.SampleLevel(g_ptClamp, uv, 0.0f));
    if (any(g_mvDepthJitterStepUv != 0.0f)) {
        float  snapThresh = max(0.05f, 0.02f * zCenter);
        float  bestZ      = zCenter;
        float2 bestUv     = uv;
        float2 jOff[3]    = {
            float2(g_mvDepthJitterStepUv.x, 0.0f),
            float2(0.0f, g_mvDepthJitterStepUv.y),
            g_mvDepthJitterStepUv
        };
        [unroll]
        for (uint ji = 0u; ji < 3u; ++ji) {
            float2 uJ = saturate(uv + jOff[ji]);
            float  zJ = ClampDepth(g_linearDepthTex.SampleLevel(g_ptClamp, uJ, 0.0f));
            if (zJ < bestZ) {
                bestZ  = zJ;
                bestUv = uJ;
            }
        }
        if (bestZ < zCenter - snapThresh) {
            zCenter = bestZ;
            vC      = EvalClampedVelPxFromMv(g_mvTex.SampleLevel(g_ptClamp, bestUv, 0.0f), bestUv);
            lenC    = length(vC);
        }
    }
    float  softZ    = clamp(0.015f * zCenter, 0.04f, 0.40f);
    float  invSoftZ = rcp(softZ);

    bool   splitDir = (lenC > 1.5f) && (lenDom > 1.5f) &&
                      (dot(vC, vDom) < 0.85f * lenC * lenDom || lenC < 0.7f * lenDom);
    float2 mainVec  = (lenC > lenDom) ? vC : vDom;
    float  mainLen  = max(length(mainVec), 1e-4f);
    float2 mainDir  = mainVec / mainLen;

    float       j        = RuInterleavedGradientNoise(input.svPos.xy);
    float3      accum    = float3(0.0f, 0.0f, 0.0f);
    const float rcpPairs = 1.0f / float(PAIR_COUNT);

#if !TRAILING_SHUTTER
    float2 mainHalfUv  = (0.5f * mainVec) * g_rcpFrame;
    float  mainHalfLen = 0.5f * mainLen;
    float2 mainHalfDir = 0.5f * mainDir;
    float  reachCMain  = abs(dot(vC, mainHalfDir));

    if (!splitDir) {
#if PAIR_COUNT == 2u
        [unroll]
#else
        [loop]
#endif
        for (uint k = 0u; k < PAIR_COUNT; ++k) {
            accum += EvalBoundaryPairCentered(
                uv, cCenter, vC, zCenter, invSoftZ,
                mainHalfUv, mainHalfLen, mainHalfDir, reachCMain,
                (float(k) + j) * rcpPairs);
        }
    } else {
        float  altLen     = max(lenC, 1e-4f);
        float2 altDir     = vC / altLen;
        float2 altHalfUv  = (0.5f * vC) * g_rcpFrame;
        float  altHalfLen = 0.5f * altLen;
        float2 altHalfDir = 0.5f * altDir;
        float  reachCAlt  = 0.5f * lenC;
#if PAIR_COUNT == 2u
        [unroll]
#else
        [loop]
#endif
        for (uint k = 0u; k < PAIR_COUNT; k += 2u) {
            accum += EvalBoundaryPairCentered(
                uv, cCenter, vC, zCenter, invSoftZ,
                mainHalfUv, mainHalfLen, mainHalfDir, reachCMain,
                (float(k) + j) * rcpPairs);
            accum += EvalBoundaryPairCentered(
                uv, cCenter, vC, zCenter, invSoftZ,
                altHalfUv, altHalfLen, altHalfDir, reachCAlt,
                (float(k + 1u) + j) * rcpPairs);
        }
    }
#else
    float  reachCMain = VelocityReachAlongDir(vC, mainDir, true);
    float2 altVec     = splitDir ? vC : mainVec;
    float  altLen     = splitDir ? max(lenC, 1e-4f) : mainLen;
    float2 altDir     = splitDir ? (vC / altLen) : mainDir;
    float  reachCAlt  = splitDir ? lenC : reachCMain;

    [loop]
    for (uint k = 0u; k < PAIR_COUNT; ++k) {
        bool  useAlt = splitDir && ((k & 1u) != 0u);
        float t      = (float(k) + j) * rcpPairs;
        accum += EvalBoundaryPair(
            uv, cCenter, vC, zCenter, invSoftZ,
            useAlt ? altVec : mainVec,
            useAlt ? altLen : mainLen,
            useAlt ? altDir : mainDir,
            useAlt ? reachCAlt : reachCMain,
            true,
            t);
    }
#endif

    return float4(accum * (0.5f * rcpPairs), hdrC.a);
}
)HLSL";

} // namespace ru::display::mb_detail
