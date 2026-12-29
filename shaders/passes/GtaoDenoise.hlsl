cbuffer GtaoCB : register(b0) {
    float2 g_focalLen;
    float2 g_invFocalLen;
    float2 g_resolution;
    float2 g_invResolution;
    float2 g_aoResolution;
    float2 g_invAoResolution;
    float4 g_viewAxisX;
    float4 g_viewAxisY;
    float4 g_viewAxisZ;
    float  g_effectRadius;
    float  g_maxScreenRadiusPx;
    float  g_thickness;
    float  g_thicknessDistScale;
    float  g_normalBias;
    float  g_powerExponent;
    float  g_contrast;
    float  g_multiBounceStrength;
    float  g_mipBias;
    float  g_depthSharpness;
    uint2  g_fullResInt;
    uint2  g_aoResInt;
    float  g_maxThickness;
    uint   g_discardSky;
    uint   g_temporalActive;
    uint   g_temporalFrameIndex;
    uint   g_temporalReset;
    float  g_temporalPad;
};

Texture2D<float>   tAoRaw     : register(t0);
Texture2D<float>   tDepthFull : register(t1);
Texture2D<float4>  tGB0       : register(t2);
Texture2D<float>   tDepthPyr  : register(t3);
#if RU_GTAO_TEMPORAL
Texture2D<float2>  tMv        : register(t4);
Texture2D<float>   tPrevAo    : register(t5);
Texture2D<uint>    tPrevGuide : register(t6);
SamplerState       sLinearClamp : register(s0);
SamplerState       sPointClamp  : register(s1);
#endif

RWTexture2D<float> uOutAo     : register(u0);
#if RU_GTAO_TEMPORAL
RWTexture2D<uint>  uOutGuide  : register(u1);
#endif

#if RU_GTAO_TEMPORAL
uint PackPrevGuide(float z, float3 n) {
    uint z16 = f32tof16(clamp(z, 0.0, 65000.0));
    float3 sn = saturate(n * 0.5 + 0.5);
    uint qx = uint(sn.x * 31.0 + 0.5);
    uint qy = uint(sn.y * 63.0 + 0.5);
    uint qz = uint(sn.z * 31.0 + 0.5);
    return z16 | (qx << 16u) | (qy << 21u) | (qz << 27u);
}

void UnpackPrevGuideDot(uint packed, float3 nC, out float z, out float ndot) {
    z = f16tof32(packed & 0xFFFFu);
    float3 pn = float3(
        float((packed >> 16u) & 31u) * (2.0 / 31.0) - 1.0,
        float((packed >> 21u) & 63u) * (2.0 / 63.0) - 1.0,
        float((packed >> 27u) & 31u) * (2.0 / 31.0) - 1.0);
    ndot = dot(nC, pn);
}
#endif

static const int kTileW = 16;
#if RU_GTAO_TEMPORAL
static const int kHalo  = 1;
#else
static const int kHalo  = 2;
#endif
static const int kBufW  = kTileW + 2 * kHalo; // 18 when temporal (3x3), 20 when static (5x5)

groupshared float  gs_ao[kBufW][kBufW];
groupshared float  gs_z[kBufW][kBufW];
groupshared float3 gs_n[kBufW][kBufW];
groupshared float  gs_aoH[kBufW][kTileW];

[numthreads(16, 16, 1)]
void CS_GtaoDenoise(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint3 dtid : SV_DispatchThreadID) {
    // Conservative 16x16 pure-sky tile early-out checking the 3x3 mip-3 neighborhood so halo reads
    // across sky/geometry boundaries never skip.
    uint2 dim4 = g_fullResInt >> 4u;
    if (gid.x < dim4.x && gid.y < dim4.y &&
        ((gid.x + 1u) * 16u <= g_fullResInt.x) &&
        ((gid.y + 1u) * 16u <= g_fullResInt.y) &&
        (gid.x + 1u < dim4.x || (g_fullResInt.x & 15u) == 0u) &&
        (gid.y + 1u < dim4.y || (g_fullResInt.y & 15u) == 0u)) {
        if (tDepthPyr.Load(int3(gid.xy, 3)) > 60000.0) {
            int2 maxTile = int2(dim4) - 1;
            int2 g = int2(gid.xy);
            bool allSky = true;
            [unroll]
            for (int ty = -1; ty <= 1; ++ty) {
                [unroll]
                for (int tx = -1; tx <= 1; ++tx) {
                    if (tx == 0 && ty == 0) continue;
                    int2 nt = clamp(g + int2(tx, ty), int2(0, 0), maxTile);
                    if (tDepthPyr.Load(int3(nt, 3)) <= 60000.0) {
                        allSky = false;
                    }
                }
            }
            if (allSky) {
                if (dtid.x < g_aoResInt.x && dtid.y < g_aoResInt.y) {
#if RU_GTAO_TEMPORAL
                    uOutGuide[dtid.xy] = PackPrevGuide(65000.0, float3(0.0, 1.0, 0.0));
#endif
                    uOutAo[dtid.xy] = 1.0;
                }
                return;
            }
        }
    }

    int2 tileOrigin = int2(gid.xy) * kTileW - int2(kHalo, kHalo);
    int2 maxAoCoord = int2(g_aoResInt) - 1;

    uint flatId = gtid.y * 16u + gtid.x;
    [unroll]
    for (uint idx = flatId; idx < uint(kBufW * kBufW); idx += 256u) {
        int ly = int(idx / uint(kBufW));
        int lx = int(idx - uint(ly * kBufW));
        int2 ac = clamp(tileOrigin + int2(lx, ly), int2(0, 0), maxAoCoord);
        float zIn = tDepthFull.Load(int3(ac, 0));
        float aoIn = tAoRaw.Load(int3(ac, 0));
        float3 gbN = tGB0.Load(int3(ac, 0)).xyz * 2.0 - 1.0;
        float gbLenSq = dot(gbN, gbN);
        float3 nIn = (gbLenSq > 1e-6) ? (gbN * rsqrt(gbLenSq)) : float3(0.0, 1.0, 0.0);
        gs_z[ly][lx]  = zIn;
        gs_ao[ly][lx] = aoIn;
        gs_n[ly][lx]  = nIn;
    }
    GroupMemoryBarrierWithGroupSync();

#if !RU_GTAO_TEMPORAL
    static const float kG[3] = { 1.0, 0.85, 0.45 };
#endif

    // Stage 1: Horizontal plane-compensated depth-chained + raindrop-safe normal bilateral blur
    [unroll]
    for (uint idx2 = flatId; idx2 < uint(kBufW * kTileW); idx2 += 256u) {
        int ly = int(idx2 / uint(kTileW));
        int ox = int(idx2 - uint(ly * kTileW));
        int lx = ox + kHalo;
        float zC  = gs_z[ly][lx];
        float aoC = gs_ao[ly][lx];
        if (!isfinite(zC) || zC <= 0.01 || zC > 10000.0) {
            gs_aoH[ly][ox] = 1.0;
        } else {
            float3 nC = gs_n[ly][lx];
            float sharp = g_depthSharpness * rcp(max(zC, 0.5));
            float dzL = zC - gs_z[ly][lx - 1];
            float dzR = gs_z[ly][lx + 1] - zC;
            float slopeX = (abs(dzL) < abs(dzR)) ? dzL : dzR;
            if (abs(slopeX) > 0.08 * zC) slopeX = 0.0;
            float aoSum = aoC;
            float wSum  = 1.0;
            [unroll]
            for (int side = -1; side <= 1; side += 2) {
#if RU_GTAO_TEMPORAL
                int sx = lx + side;
                float zExp = zC + slopeX * float(side);
                float dz = abs(gs_z[ly][sx] - zExp) * sharp;
                float wZ = exp2(-dz * dz * 16.0);
                float wN = saturate((dot(nC, gs_n[ly][sx]) - 0.35) * (1.0 / 0.45));
                float w = 0.75 * wZ * wN;
                aoSum += gs_ao[ly][sx] * w;
                wSum  += w;
#else
                float chainZ = 1.0;
                [unroll]
                for (int r = 1; r <= kHalo; ++r) {
                    int sx = lx + side * r;
                    float zExp = zC + slopeX * float(side * r);
                    float dz = abs(gs_z[ly][sx] - zExp) * sharp;
                    float wZ = exp2(-dz * dz * 16.0);
                    float wN = saturate((dot(nC, gs_n[ly][sx]) - 0.35) * (1.0 / 0.45));
                    chainZ = min(chainZ, wZ);
                    float w = kG[r] * chainZ * wN;
                    aoSum += gs_ao[ly][sx] * w;
                    wSum  += w;
                }
#endif
            }
            gs_aoH[ly][ox] = aoSum * rcp(wSum);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (dtid.x >= g_aoResInt.x || dtid.y >= g_aoResInt.y) return;

    // Stage 2: Vertical plane-compensated depth-chained + raindrop-safe normal bilateral blur
    int ox = int(gtid.x);
    int ly = int(gtid.y) + kHalo;
    int lx = ox + kHalo;
    float zC = gs_z[ly][lx];
    if (!isfinite(zC) || zC <= 0.01 || zC > 10000.0) {
#if RU_GTAO_TEMPORAL
        uOutGuide[dtid.xy] = PackPrevGuide(65000.0, float3(0.0, 1.0, 0.0));
#endif
        uOutAo[dtid.xy] = 1.0;
        return;
    }

#if RU_GTAO_TEMPORAL
    // Issue tMv early so its latency overlaps with Stage 2 vertical blur and uOutGuide write.
    float2 mv = (g_temporalReset == 0u) ? tMv.Load(int3(dtid.xy, 0)) : float2(0.0, 0.0);
#endif

    float3 nC = gs_n[ly][lx];
    float sharp = g_depthSharpness * rcp(max(zC, 0.5));
    float dzU = zC - gs_z[ly - 1][lx];
    float dzD = gs_z[ly + 1][lx] - zC;
    float slopeY = (abs(dzU) < abs(dzD)) ? dzU : dzD;
    if (abs(slopeY) > 0.08 * zC) slopeY = 0.0;
    float aoSum = gs_aoH[ly][ox];
    float wSum  = 1.0;
    [unroll]
    for (int side = -1; side <= 1; side += 2) {
#if RU_GTAO_TEMPORAL
        int sy = ly + side;
        float zExp = zC + slopeY * float(side);
        float dz = abs(gs_z[sy][lx] - zExp) * sharp;
        float wZ = exp2(-dz * dz * 16.0);
        float wN = saturate((dot(nC, gs_n[sy][lx]) - 0.35) * (1.0 / 0.45));
        float w = 0.75 * wZ * wN;
        aoSum += gs_aoH[sy][ox] * w;
        wSum  += w;
#else
        float chainZ = 1.0;
        [unroll]
        for (int r = 1; r <= kHalo; ++r) {
            int sy = ly + side * r;
            float zExp = zC + slopeY * float(side * r);
            float dz = abs(gs_z[sy][lx] - zExp) * sharp;
            float wZ = exp2(-dz * dz * 16.0);
            float wN = saturate((dot(nC, gs_n[sy][lx]) - 0.35) * (1.0 / 0.45));
            chainZ = min(chainZ, wZ);
            float w = kG[r] * chainZ * wN;
            aoSum += gs_aoH[sy][ox] * w;
            wSum  += w;
        }
#endif
    }
    float denoisedAo = saturate(aoSum * rcp(wSum));

#if RU_GTAO_TEMPORAL
    uOutGuide[dtid.xy] = PackPrevGuide(zC, nC);
    if (g_temporalReset != 0u || !all(isfinite(mv))) {
        uOutAo[dtid.xy] = denoisedAo;
        return;
    }

    float2 uv = (float2(dtid.xy) + 0.5) * g_invResolution;
    float2 prevUv = uv + mv;
    if (any(prevUv < 0.0) || any(prevUv > 1.0)) {
        uOutAo[dtid.xy] = denoisedAo;
        return;
    }

    // Issue both history reads in parallel before the branchless 3x3 LDS variance clamp.
    uint4 pg4 = tPrevGuide.GatherRed(sPointClamp, prevUv);
    float prevAo = tPrevAo.SampleLevel(sLinearClamp, prevUv, 0.0);

    float minAo = denoisedAo;
    float maxAoVal = denoisedAo;
    float m1 = denoisedAo;
    float m2 = denoisedAo * denoisedAo;
    float cnt = 1.0;
    float zTol = 0.08 * zC;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            float nz = gs_z[ly + dy][lx + dx];
            bool ok = isfinite(nz) && (nz > 0.01) && (nz <= 10000.0) && (abs(nz - zC) <= zTol);
            float v = gs_ao[ly + dy][lx + dx];
            float keep = ok ? 1.0 : 0.0;
            minAo    = ok ? min(minAo, v)    : minAo;
            maxAoVal = ok ? max(maxAoVal, v) : maxAoVal;
            m1  += v * keep;
            m2  += (v * v) * keep;
            cnt += keep;
        }
    }
    float invCnt = rcp(cnt);
    float mean = m1 * invCnt;
    float sigma = sqrt(max(m2 * invCnt - mean * mean, 0.0));
    float clampMin = max(minAo, mean - 1.25 * sigma);
    float clampMax = min(maxAoVal, mean + 1.25 * sigma);

    uint pgVals[4] = { pg4.x, pg4.y, pg4.z, pg4.w };
    float minRelDz = 10.0;
    float maxNdot = -1.0;
    float invZ = rcp(max(zC, 0.25));
    [unroll]
    for (int gi = 0; gi < 4; ++gi) {
        float pz;
        float nd;
        UnpackPrevGuideDot(pgVals[gi], nC, pz, nd);
        bool valid = (pz > 0.01) && (pz <= 10000.0);
        float relDz = abs(pz - zC) * invZ;
        minRelDz = valid ? min(minRelDz, relDz) : minRelDz;
        maxNdot  = valid ? max(maxNdot, nd)     : maxNdot;
    }

    float depthReject = saturate((minRelDz - 0.035) * 10.0);
    float normalReject = saturate((0.82 - maxNdot) * 4.5);
    float reject = saturate(max(depthReject, normalReject));

    float clampedPrev = clamp(prevAo, clampMin, clampMax);

    float mvPxLen = length(mv * g_resolution);
    float motionReject = saturate(mvPxLen * 0.04);
    float baseAlpha = lerp(0.18, 0.42, motionReject);
    float alpha = lerp(baseAlpha, 1.0, reject);

    uOutAo[dtid.xy] = saturate(lerp(clampedPrev, denoisedAo, alpha));
#else
    uOutAo[dtid.xy] = denoisedAo;
#endif
}
