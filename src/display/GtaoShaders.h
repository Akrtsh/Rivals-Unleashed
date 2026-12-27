// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display::gtao_detail {

// ---------------------------------------------------------------------------
// Embedded DX11 SM 5.0 HLSL Shaders (Full-Res Analytical XeGTAO)
//   Pass 1 (CS): 1-dispatch 4-mip half-res R32F depth pyramid prefilter (1/2..1/16)
//   Pass 2 (CS): Full-res 3x4 temporal / 4x4 static XeGTAO horizon integration
//   Pass 3 (CS): Single-dispatch full-res LDS bilateral denoiser (fused temporal under TAA/FSR)
//   Pass 4 (PS): Full-res Jimenez GB1 multi-bounce composite
// ---------------------------------------------------------------------------

inline constexpr char kHlslGtaoVs[] = R"HLSL(
struct VSOut {
    float4 pos : SV_Position;
};

VSOut VS_GtaoFullscreen(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    return o;
}
)HLSL";

inline constexpr char kHlslGtaoPrefilterCs[] = R"HLSL(
cbuffer PrefilterCB : register(b0) {
    uint2  g_fullRes;
    float2 g_invFullRes;
};

Texture2D<float>   tLinearDepth : register(t0);
SamplerState       sPoint       : register(s0);
RWTexture2D<float> uMip1        : register(u0);
RWTexture2D<float> uMip2        : register(u1);
RWTexture2D<float> uMip3        : register(u2);
RWTexture2D<float> uMip4        : register(u3);

groupshared float gs_d[8][8];

float DepthMipFilter(float d0, float d1, float d2, float d3) {
    float minD = min(min(d0, d1), min(d2, d3));
    float maxD = max(max(d0, d1), max(d2, d3));
    float range = max(0.08 * minD, 0.25);
    if ((maxD - minD) <= range) {
        return 0.25 * (d0 + d1 + d2 + d3);
    }
    float invRange = rcp(range);
    float w0 = saturate(1.0 - (d0 - minD) * invRange); w0 *= w0;
    float w1 = saturate(1.0 - (d1 - minD) * invRange); w1 *= w1;
    float w2 = saturate(1.0 - (d2 - minD) * invRange); w2 *= w2;
    float w3 = saturate(1.0 - (d3 - minD) * invRange); w3 *= w3;
    float invW = rcp(max(w0 + w1 + w2 + w3, 1e-6));
    return (d0 * w0 + d1 * w1 + d2 * w2 + d3 * w3) * invW;
}

float ClampDepth(float d) {
    return (d > 0.001 && d < 65000.0) ? d : 65000.0;
}

[numthreads(8, 8, 1)]
void CS_GtaoPrefilterDepth(uint3 gtid : SV_GroupThreadID, uint3 dtid : SV_DispatchThreadID) {
    uint2 base = dtid.xy * 2u;
    float4 d4 = tLinearDepth.GatherRed(sPoint, (float2(base) + 1.0) * g_invFullRes);
    float d00 = ClampDepth(d4.w);
    float d10 = ClampDepth(d4.z);
    float d01 = ClampDepth(d4.x);
    float d11 = ClampDepth(d4.y);

    float dm1 = DepthMipFilter(d00, d10, d01, d11);
    uint2 dim1 = max(g_fullRes >> 1u, 1u);
    if (dtid.x < dim1.x && dtid.y < dim1.y) {
        uMip1[dtid.xy] = dm1;
    }
    gs_d[gtid.y][gtid.x] = dm1;
    GroupMemoryBarrierWithGroupSync();

    if (((gtid.x | gtid.y) & 1u) == 0u) {
        float dm2 = DepthMipFilter(
            gs_d[gtid.y][gtid.x],
            gs_d[gtid.y][gtid.x + 1u],
            gs_d[gtid.y + 1u][gtid.x],
            gs_d[gtid.y + 1u][gtid.x + 1u]);
        uint2 c2 = dtid.xy >> 1u;
        uint2 dim2 = max(dim1 >> 1u, 1u);
        if (c2.x < dim2.x && c2.y < dim2.y) uMip2[c2] = dm2;
        gs_d[gtid.y][gtid.x] = dm2;
    }
    GroupMemoryBarrierWithGroupSync();

    if (((gtid.x | gtid.y) & 3u) == 0u) {
        float dm3 = DepthMipFilter(
            gs_d[gtid.y][gtid.x],
            gs_d[gtid.y][gtid.x + 2u],
            gs_d[gtid.y + 2u][gtid.x],
            gs_d[gtid.y + 2u][gtid.x + 2u]);
        uint2 c3 = dtid.xy >> 2u;
        uint2 dim3 = max(max(dim1 >> 1u, 1u) >> 1u, 1u);
        if (c3.x < dim3.x && c3.y < dim3.y) uMip3[c3] = dm3;
        gs_d[gtid.y][gtid.x] = dm3;
    }
    GroupMemoryBarrierWithGroupSync();

    if (gtid.x == 0u && gtid.y == 0u) {
        float dm4 = DepthMipFilter(gs_d[0][0], gs_d[0][4], gs_d[4][0], gs_d[4][4]);
        uint2 c4 = dtid.xy >> 3u;
        uint2 dim4 = max(max(max(dim1 >> 1u, 1u) >> 1u, 1u) >> 1u, 1u);
        if (c4.x < dim4.x && c4.y < dim4.y) uMip4[c4] = dm4;
    }
}
)HLSL";

inline constexpr char kHlslGtaoMainCs[] = R"HLSL(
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

#if RU_GTAO_TEMPORAL
#define GTAO_SLICE_COUNT  3
#define GTAO_STEP_COUNT   4
#define GTAO_INV_SLICES   (1.0 / 3.0)
#define GTAO_INV_STEPS    0.25
#define GTAO_STEP_COS     0.5
#define GTAO_STEP_SIN     0.86602540378
#else
#define GTAO_SLICE_COUNT  4
#define GTAO_STEP_COUNT   4
#define GTAO_INV_SLICES   0.25
#define GTAO_INV_STEPS    0.25
#define GTAO_STEP_COS     0.70710678119
#define GTAO_STEP_SIN     0.70710678119
#endif

Texture2D<float>   tDepthFull  : register(t0);
Texture2D<float>   tDepthPyr   : register(t1);
Texture2D<float4>  tGB0        : register(t2);
Texture2D<uint>    tHilbertLut : register(t3);
SamplerState       sPoint      : register(s0);
RWTexture2D<float> uAoRaw      : register(u0);

static const float kPi = 3.14159265359;

float2 SpatioNoise(uint2 pix) {
    uint h = tHilbertLut.Load(int3(pix & 63u, 0));
    float2 n = frac(0.5 + float(h) * float2(0.75487766624669276005, 0.56984029099805326591));
    if (g_temporalActive != 0u) {
        n = frac(n + float(g_temporalFrameIndex & 63u) * float2(0.75487766624669276005, 0.56984029099805326591));
    }
    return n;
}

float ClampDepth(float d) {
    return (d > 0.001 && d < 65000.0) ? d : 65000.0;
}

float FastAcos(float x) {
    float a = abs(x);
    float r = ((-0.0187293 * a + 0.0742610) * a - 0.2121144) * a + 1.5707288;
    r *= sqrt(saturate(1.0 - a));
    return (x >= 0.0) ? r : (kPi - r);
}

// Evaluates both + and - sides of a radial step, sharing c*ndcDir, c*uDotV, c*uDotT, and c*uDotG.
void EvalGtaoPair(
    bool inRadius, float c,
    float2 sampleNdc, float2 ndcDir, float3 P_biased,
    float r0DotV, float uDotV, float pbDotV,
    float uDotT, float pbDotT,
    float r0DotG, float uDotG, float pbDotG,
    float falloffMul, float falloffAdd, float thinDeltaSq,
    float lowH1, float lowH2,
    float rawDP, float rawDN,
    inout float horizonCos1, inout float horizonCos2) {
    float2 nOff = c * ndcDir;
    float cUdotV = c * uDotV;
    float cUdotT = c * uDotT;
    float cUdotG = c * uDotG;
    float zBias = -P_biased.z;

    // Positive side (+1)
    {
        float3 D;
        D.xy = (sampleNdc + nOff) * rawDP - P_biased.xy;
        D.z  = zBias - rawDP;
        float distSq = dot(D, D);
        bool valid = inRadius && (distSq > 1e-8) &&
                     (rawDP * cUdotT > pbDotT) &&
                     (rawDP * (r0DotG + cUdotG) > pbDotG);
        float invDist = rsqrt(max(distSq, 1e-8));
        float shc = (rawDP * (r0DotV + cUdotV) - pbDotV) * invDist;
        // Apply thin-occluder distance bias only to foreground samples (D.z > 0 in RH view space)
        // so floating spoilers/grass soften without weakening recessed concave crevices (D.z < 0).
        float dzPos = max(D.z, 0.0);
        float falloffBase = sqrt(distSq + dzPos * dzPos * thinDeltaSq);
        float weight = saturate(falloffBase * falloffMul + falloffAdd);
        shc = lerp(lowH1, shc, weight);
        horizonCos1 = valid ? max(horizonCos1, shc) : horizonCos1;
    }
    // Negative side (-1)
    {
        float3 D;
        D.xy = (sampleNdc - nOff) * rawDN - P_biased.xy;
        D.z  = zBias - rawDN;
        float distSq = dot(D, D);
        bool valid = inRadius && (distSq > 1e-8) &&
                     (rawDN * cUdotT > -pbDotT) &&
                     (rawDN * (r0DotG - cUdotG) > pbDotG);
        float invDist = rsqrt(max(distSq, 1e-8));
        float shc = (rawDN * (r0DotV - cUdotV) - pbDotV) * invDist;
        float dzPos = max(D.z, 0.0);
        float falloffBase = sqrt(distSq + dzPos * dzPos * thinDeltaSq);
        float weight = saturate(falloffBase * falloffMul + falloffAdd);
        shc = lerp(lowH2, shc, weight);
        horizonCos2 = valid ? max(horizonCos2, shc) : horizonCos2;
    }
}

[numthreads(16, 16, 1)]
void CS_GtaoMain(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint3 dtid : SV_DispatchThreadID) {
    // Conservative 16x16 pure-sky tile early-out using mip 3 of tDepthPyr (zero extra buffers).
    if (gid.x < (g_fullResInt.x >> 4u) && gid.y < (g_fullResInt.y >> 4u)) {
        if (tDepthPyr.Load(int3(gid.xy, 3)) > 60000.0) {
            if (dtid.x < g_fullResInt.x && dtid.y < g_fullResInt.y) {
                uAoRaw[dtid.xy] = 1.0;
            }
            return;
        }
    }

    // Swizzle each 16x16 group into 8x4 Wave32 tiles for 2D L0/L1 depth cache locality.
    uint flatId = gtid.y * 16u + gtid.x;
    uint waveId = flatId >> 5u;
    uint laneId = flatId & 31u;
    uint2 fullPix = gid.xy * 16u + uint2(
        ((waveId & 1u) << 3u) | (laneId & 7u),
        ((waveId >> 1u) << 2u) | (laneId >> 3u));
    if (fullPix.x >= g_fullResInt.x || fullPix.y >= g_fullResInt.y) return;

    float2 sampleUv = (float2(fullPix) + 0.5) * g_invResolution;
    float zC = tDepthFull.Load(int3(fullPix, 0));
    if (!isfinite(zC) || zC <= 0.01 || zC > 10000.0) {
        uAoRaw[fullPix] = 1.0;
        return;
    }

    float invZC = rcp(zC);
    float radiusPxFull = 0.5 * g_focalLen.x * g_effectRadius * invZC * g_resolution.x;
    if (radiusPxFull < 1.25) {
        uAoRaw[fullPix] = 1.0;
        return;
    }

    float effectiveRadiusPx = min(radiusPxFull, g_maxScreenRadiusPx);

    float2 ndcScale  = float2(2.0, -2.0) * g_invFocalLen;
    float2 ndcBias   = float2(-1.0, 1.0) * g_invFocalLen;
    float2 sampleNdc = sampleUv * ndcScale + ndcBias;
    float3 R0 = float3(sampleNdc, -1.0);
    float3 P = R0 * zC;
    float r0LenSq = dot(R0, R0);
    float invR0Len = rsqrt(r0LenSq);
    float3 V = -R0 * invR0Len;
    float r0DotV = -(r0LenSq * invR0Len);

    float3 nw = tGB0.Load(int3(fullPix, 0)).xyz * 2.0 - 1.0;
    float nwLenSq = dot(nw, nw);
    float3 N = float3(0.0, 0.0, 1.0);
    if (nwLenSq > 1e-5) {
        nw *= rsqrt(nwLenSq);
        // Orthonormal camera rotation preserves unit length.
        N = float3(
            dot(nw, g_viewAxisX.xyz),
            dot(nw, g_viewAxisY.xyz),
            dot(nw, g_viewAxisZ.xyz));
    }

    // Reconstruct geometric face normal from closer +/-1 depth neighbors via L0-cached loads to
    // guard against unlit/emissive panels and double-sided backfaces with flipped or skewed GB0 normals.
    int2 maxF = int2(g_fullResInt) - 1;
    int2 fp = int2(fullPix);
    float zL = tDepthFull.Load(int3(max(fp.x - 1, 0), fp.y, 0));
    float zR = tDepthFull.Load(int3(min(fp.x + 1, maxF.x), fp.y, 0));
    float zU = tDepthFull.Load(int3(fp.x, max(fp.y - 1, 0), 0));
    float zD = tDepthFull.Load(int3(fp.x, min(fp.y + 1, maxF.y), 0));
    float dzL = abs(zC - zL);
    float dzR = abs(zR - zC);
    float dzU = abs(zC - zU);
    float dzD = abs(zD - zC);
    float minDzX = min(dzL, dzR);
    float minDzY = min(dzU, dzD);
    float3 nGeomSaved = N;
    bool hasGeom = false;
    float curvX = abs((zL + zR) - 2.0 * zC);
    float curvY = abs((zU + zD) - 2.0 * zC);
    float planarThresh = 0.0025 * zC;
    if (max(minDzX, minDzY) < 0.04 * zC && curvX < planarThresh && curvY < planarThresh) {
        float dzX = (dzR < dzL) ? (zR - zC) : (zC - zL);
        float dzY = (dzD < dzU) ? (zD - zC) : (zC - zU);
        float zX  = (dzR < dzL) ? zR : zL;
        float zY  = (dzD < dzU) ? zD : zU;
        // Exact analytic cross(dPdy, dPdx) scaled identically to g_resolution.y / max(zC, 0.05).
        float invScale = g_resolution.y * rcp(max(zC, 0.05));
        float aX  = ndcScale.x * g_invResolution.x * (zX * invScale);
        float aY  = ndcScale.y * g_invResolution.y * (zY * invScale);
        float dxS = dzX * invScale;
        float dyS = dzY * invScale;
        float3 nGeomRaw = float3(
            -aY * dxS,
            -aX * dyS,
            -(aX * sampleNdc.y * dyS + aY * sampleNdc.x * dxS + aX * aY));
        float ngLenSq = dot(nGeomRaw, nGeomRaw);
        if (ngLenSq > 1e-8) {
            float3 nGeom = nGeomRaw * rsqrt(ngLenSq);
            if (dot(nGeom, V) < 0.0) nGeom = -nGeom;
            nGeomSaved = nGeom;
            hasGeom = true;
            // Spherical cone-clamp GB0 normal to within ~16 deg of nGeom up close (widening to 30 deg
            // past 24 m): smooth Phong vertex normals on curved fenders stay intact with zero polygon
            // faceting, while steep wet raindrop spikes (25-45 deg) and backfaces clamp cleanly.
            float nDotG = dot(N, nGeom);
            float backTrust = saturate((nDotG - 0.25) * (1.0 / 0.35));
            float3 tVec = N - nGeom * nDotG;
            float tLenSq = dot(tVec, tVec);
            float maxSin = lerp(0.28, 0.50, saturate((zC - 12.0) * (1.0 / 12.0)));
            float maxSinSq = maxSin * maxSin;
            if (tLenSq > maxSinSq) {
                tVec *= maxSin * rsqrt(tLenSq);
                tLenSq = maxSinSq;
            }
            float3 clampedN = nGeom * sqrt(max(1.0 - tLenSq, 0.01)) + tVec;
            N = normalize(lerp(nGeom, clampedN, backTrust));
        }
    }

    float NdotV = dot(N, V);
    if (NdotV < 0.05) {
        N = normalize(N + V * (0.05 - NdotV));
        NdotV = 0.05;
    }

    // Bias along the geometric surface normal with a tight cap so the ray origin stays anchored
    // right at tire-to-road contact patches without self-intersecting flat wet panels.
    float3 P_biased = P + (hasGeom ? nGeomSaved : N) * min(zC * g_normalBias, 0.06) + V * (zC * 0.0008);
    float pbDotV = dot(P_biased, V);
    float3 nGeomEff = hasGeom ? nGeomSaved : float3(0.0, 0.0, 0.0);
    float r0DotG = dot(R0, nGeomEff);
    float pbDotG = hasGeom ? dot(P_biased, nGeomSaved) : -1.0;

    float2 noise = SpatioNoise(fullPix);
    float sliceJitter = noise.x;
    float stepJitter  = noise.y;

    float falloffRange = max(g_effectRadius * g_thicknessDistScale, 1e-4);
    float falloffFrom  = g_effectRadius - falloffRange;
    float invFalloffRange = rcp(falloffRange);
    float falloffMul   = -invFalloffRange;
    float falloffAdd   = falloffFrom * invFalloffRange + 1.0;
    float thinScale    = 1.0 + g_thickness;
    float thinDeltaSq  = thinScale * thinScale - 1.0;

    float phi0 = sliceJitter * (GTAO_INV_SLICES * kPi);
    float cosPhi, sinPhi;
    sincos(phi0, sinPhi, cosPhi);

    float visSum = 0.0;
    float weightSum = 0.0;

    // Hemisphere slices x 2 sides x steps (3x4 = 24 taps temporal, 4x4 = 32 taps static).
    [loop]
    for (int slice = 0; slice < GTAO_SLICE_COUNT; ++slice) {
        float2 uvDir  = float2(cosPhi, -sinPhi) * g_invResolution;
        float2 ndcDir = uvDir * ndcScale;

        float dirDotV = cosPhi * V.x + sinPhi * V.y;
        float3 orthoDir = float3(cosPhi, sinPhi, 0.0) - dirDotV * V;
        float3 T_slice  = orthoDir * rsqrt(max(1.0 - dirDotV * dirDotV, 1e-8));

        // Orthonormal basis {V, T_slice, axis}: projN lies in span(V, T_slice).
        float NdotT = dot(N, T_slice);
        float projNLenSq = NdotV * NdotV + NdotT * NdotT;
        float invProjNLen = rsqrt(max(projNLenSq, 1e-10));
        float projNLen = projNLenSq * invProjNLen;

        float cosN   = saturate(NdotV * invProjNLen);
        float sinN   = NdotT * invProjNLen;
        float nAbs   = FastAcos(cosN);
        float nAngle = (sinN >= 0.0) ? nAbs : -nAbs;

        float uDotV  = ndcDir.x * V.x + ndcDir.y * V.y;
        float uDotT  = ndcDir.x * T_slice.x + ndcDir.y * T_slice.y;
        float pbDotT = dot(P_biased, T_slice);
        float uDotG  = ndcDir.x * nGeomEff.x + ndcDir.y * nGeomEff.y;

        float lowHorizonCos1 = -sinN;
        float lowHorizonCos2 =  sinN;
        float horizonCos1    = lowHorizonCos1;
        float horizonCos2    = lowHorizonCos2;
        float sJit = frac(stepJitter + float(slice) * 0.61803398875);

        {
            float t0 = sJit * GTAO_INV_STEPS;
            float t1 = t0 + 0.25;
            float t2 = t0 + 0.50;
            float t3 = t0 + 0.75;
            float d0 = max(1.0,  (t0 * t0) * effectiveRadiusPx);
            float d1 = max(1.75, (t1 * t1) * effectiveRadiusPx);
            float d2 = max(2.50, (t2 * t2) * effectiveRadiusPx);
            float d3 = max(3.25, (t3 * t3) * effectiveRadiusPx);
            float c1 = min(d1, effectiveRadiusPx);
            float c2 = min(d2, effectiveRadiusPx);
            float c3 = min(d3, effectiveRadiusPx);
            float3 m123 = clamp(log2(max(float3(d1, d2, d3) * 0.123743685, 1.0)), 0.0, 3.0);
            float2 off0 = d0 * uvDir;
            float2 off1 = c1 * uvDir;
            float2 off2 = c2 * uvDir;
            float2 off3 = c3 * uvDir;
            float sd0P = ClampDepth(tDepthFull.SampleLevel(sPoint, sampleUv + off0, 0.0));
            float sd0N = ClampDepth(tDepthFull.SampleLevel(sPoint, sampleUv - off0, 0.0));
            float sd1P = tDepthPyr.SampleLevel(sPoint, sampleUv + off1, m123.x);
            float sd1N = tDepthPyr.SampleLevel(sPoint, sampleUv - off1, m123.x);
            float sd2P = tDepthPyr.SampleLevel(sPoint, sampleUv + off2, m123.y);
            float sd2N = tDepthPyr.SampleLevel(sPoint, sampleUv - off2, m123.y);
            float sd3P = tDepthPyr.SampleLevel(sPoint, sampleUv + off3, m123.z);
            float sd3N = tDepthPyr.SampleLevel(sPoint, sampleUv - off3, m123.z);
            EvalGtaoPair(true, d0, sampleNdc, ndcDir, P_biased, r0DotV, uDotV, pbDotV, uDotT, pbDotT, r0DotG, uDotG, pbDotG, falloffMul, falloffAdd, thinDeltaSq, lowHorizonCos1, lowHorizonCos2, sd0P, sd0N, horizonCos1, horizonCos2);
            EvalGtaoPair(d1 <= effectiveRadiusPx, c1, sampleNdc, ndcDir, P_biased, r0DotV, uDotV, pbDotV, uDotT, pbDotT, r0DotG, uDotG, pbDotG, falloffMul, falloffAdd, thinDeltaSq, lowHorizonCos1, lowHorizonCos2, sd1P, sd1N, horizonCos1, horizonCos2);
            EvalGtaoPair(d2 <= effectiveRadiusPx, c2, sampleNdc, ndcDir, P_biased, r0DotV, uDotV, pbDotV, uDotT, pbDotT, r0DotG, uDotG, pbDotG, falloffMul, falloffAdd, thinDeltaSq, lowHorizonCos1, lowHorizonCos2, sd2P, sd2N, horizonCos1, horizonCos2);
            EvalGtaoPair(d3 <= effectiveRadiusPx, c3, sampleNdc, ndcDir, P_biased, r0DotV, uDotV, pbDotV, uDotT, pbDotT, r0DotG, uDotG, pbDotG, falloffMul, falloffAdd, thinDeltaSq, lowHorizonCos1, lowHorizonCos2, sd3P, sd3N, horizonCos1, horizonCos2);
        }

        float halfPi = 0.5 * kPi;
        float h1 = min( FastAcos(clamp(horizonCos1, -1.0, 1.0)), nAngle + halfPi);
        float h2 = max(-FastAcos(clamp(horizonCos2, -1.0, 1.0)), nAngle - halfPi);

        float sliceVis = (2.0 * cosN + 2.0 * (h1 + h2) * sinN - cos(2.0 * h1 - nAngle) - cos(2.0 * h2 - nAngle)) * 0.25;
        float sliceMax = cosN + nAngle * sinN;

        visSum    += projNLen * sliceVis;
        weightSum += projNLen * sliceMax;

        float nextCos = cosPhi * GTAO_STEP_COS - sinPhi * GTAO_STEP_SIN;
        float nextSin = sinPhi * GTAO_STEP_COS + cosPhi * GTAO_STEP_SIN;
        cosPhi = nextCos;
        sinPhi = nextSin;
    }

    float ao = saturate(visSum * rcp(max(weightSum, 1e-5)));
    uAoRaw[fullPix] = ao;
}
)HLSL";

inline constexpr char kHlslGtaoDenoiseCs[] = R"HLSL(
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
)HLSL";

inline constexpr char kHlslGtaoCompositePs[] = R"HLSL(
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

Texture2D<float>  tAo  : register(t0);
Texture2D<float4> tGB1 : register(t1);

float3 MultiBounceAO(float vis, float3 albedo) {
    float3 a =  2.0404 * albedo - 0.3324;
    float3 b = -4.7951 * albedo + 0.6417;
    float3 c =  2.7552 * albedo + 0.6903;
    return saturate(max(vis, ((vis * a + b) * vis + c) * vis));
}

float4 PS_GtaoComposite(float4 pos : SV_Position) : SV_Target0 {
    int2 fp = int2(pos.xy);
    float rawVis = tAo.Load(int3(fp, 0));
    if (rawVis >= 1.0) {
        if (g_discardSky != 0u) {
            discard;
        }
        return float4(1.0, 1.0, 1.0, 1.0);
    }

    float3 aoRgb = rawVis.xxx;
    if (g_multiBounceStrength > 0.0) {
        float3 gb1 = tGB1.Load(int3(fp, 0)).rgb;
        float3 mb = MultiBounceAO(rawVis, gb1 * gb1);
        aoRgb = lerp(aoRgb, mb, g_multiBounceStrength);
    }
    aoRgb = pow(max(aoRgb, 1e-5), g_powerExponent);
    return float4(aoRgb, 1.0);
}
)HLSL";

} // namespace ru::display::gtao_detail
