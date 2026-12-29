#include "passes/MotionBlurCommon.hlsli"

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
