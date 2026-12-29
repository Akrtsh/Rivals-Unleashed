#include "passes/GtaoCommon.hlsli"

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
