#include "passes/MotionBlurCommon.hlsli"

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
