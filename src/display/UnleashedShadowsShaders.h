// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display::shadows_detail {

// ============================================================================
// Embedded DX11 SM 5.0 HLSL Shaders (Tiered Sun-Disc PCSS + Stock Fast Path)
//   - Split into < 12 KB chunks to stay well under MSVC C2026 literal limits.
//   - Two SRV layouts controlled by RU_HAS_TRANS_SLOT (0 or 1):
//       1: t0=shadow, t1=trans, t2=depth, s0=cmp, s1=transSampler
//       0: t0=shadow, t1=depth,           s0=cmp
//     Intermediate targets live at t3..t5 and point sampler at s2 (zero conflict).
//   - Cascade 3 (far, ~950m):  PS_FastC3_1Tap (1x hardware bilinear SampleCmpLevelZero)
//   - Cascade 2 (~262m):       PS_FastC2_4Tap (unrotated 4-tap RGSS SampleCmpLevelZero)
//   - Cascade 1 (~114m):       PS_FastC1_GatePcss (5-tap coherent gate -> unrotated 3x3 blocker + 4x4 tent PCF)
//   - Cascade 0 (near, ~16m):  Quarter-res 16x16 Core/Penumbra Tile Classifier + 3x3 Dilation
//                              -> Half-res TGSM 16x24 PCSS + R16F linear camera distance
//                              -> Half-res TGSM 5-tap cross tight-depth bilateral denoise
//                              -> Full-res PS_C0_Reconstruct (0-load Core Lit/Umbra bypass,
//                                 0.000-px aligned Gather bilateral upsample, full-res 5-tap contact PCF)
// ============================================================================

inline constexpr char kPcssCommonHlsl[] = R"HLSL(
cbuffer FrostbiteGlobals : register(b0) {
    float3 g_cameraPos;                        // +0
    float  _pad0;
    float2 g_invScreenSize;                    // +16
    float2 _pad1;
    row_major float4x4 g_invViewProjMatrix;    // +32
    row_major float4x4 g_viewToShadowMatrix;   // +96
    float4 g_shadowmapHalfSizeAndInvHalfSize;  // +160
    float4 g_shadowmapPoissonScale;            // +176
    float4 g_shadowmapNoiseTilingFactor;       // +192
    float3 g_shadowBoxSize;                    // +208
    float  _pad2;
    float3 g_shadowBoxHalfSize;                // +224
    float  _pad3;
    float3 g_shadowFadeOffset;                 // +240
    float  g_shadowFadeSlope;                  // +252
    float3 g_lightDir;                         // +256
    float  _pad4;
    row_major float4x4 g_shadowmapTransform;   // +272
    uint4  g_shadowmapDimensions;              // +336
};

cbuffer PcssParams : register(b4) {
    uint  g_sliceIndex;
    uint  g_sliceCount;
    uint  g_flags;             // bit0 = sample transparency shadowmap, bit1 = multi-frame TAA active
    float g_tanHalfSunAngle;   // tan(0.533 deg / 2) = 0.0046513
    float g_maxBlockerDistM;
    float g_maxFilterPx;       // calibrated at 4096 (24.0 -> 18.0 at 3072)
    float g_minFilterPx;
    uint  g_temporalPhase;
};

Texture2D<float> g_shadowmapTexture : register(t0);
#if RU_HAS_TRANS_SLOT
Texture2D<float4> g_transShadowmapTexture : register(t1);
Texture2D<float>  g_depthTexture          : register(t2);
SamplerState      g_transShadowmapSampler : register(s1);
#else
Texture2D<float>  g_depthTexture          : register(t1);
#endif

Texture2D<float2> g_halfShadowTex  : register(t3); // half-res R8G8_UNORM (vis, normFilterPx)
Texture2D<float>  g_halfLinDistTex : register(t4); // half-res R16_FLOAT (camera distance in meters)
Texture2D<uint>   g_tileTex        : register(t5); // 16x16 tile state R8_UINT

SamplerComparisonState g_shadowmapSampler  : register(s0);
SamplerState           g_pointClampSampler : register(s2);

struct PSIn {
    float4 svPos : SV_Position;
};

float GetEffectiveMaxFilterPx(float shadowRes) {
    return clamp(g_maxFilterPx * (shadowRes * (1.0 / 4096.0)), 10.0, 24.0);
}

float ComputeCascadeAlpha(float3 shadowPos) {
    float3 dist = abs(shadowPos * g_shadowBoxSize + g_shadowBoxHalfSize);
    float3 fade = saturate(dist * g_shadowFadeSlope + g_shadowFadeOffset);
    return min(fade.z, min(fade.x, fade.y));
}

float InterleavedGradientNoise(float2 px) {
    return frac(52.9829189 * frac(dot(px, float2(0.06711056, 0.00583715))));
}

float TemporalIgnPhase(float2 px) {
#if RU_TEMPORAL_TAA
    return frac(InterleavedGradientNoise(px) + float(g_temporalPhase & 15u) * 0.61803399);
#else
    return InterleavedGradientNoise(px);
#endif
}

float2 Rot2(float2 v, float s, float c) {
    return float2(v.x * c - v.y * s, v.x * s + v.y * c);
}

static const float2 kBlocker10[10] = {
    float2( 0.0000000,  0.0000000), float2(-0.2855817,  0.2616163),
    float2( 0.0437129, -0.4980855), float2( 0.3599573,  0.4695005),
    float2(-0.6605659, -0.1168448), float2( 0.6257457, -0.3980482),
    float2(-0.2092997,  0.7785844), float2(-0.3991572, -0.7685529),
    float2( 0.8660114,  0.3162660), float2(-0.9009406,  0.3718952)
};

static const float2 kVogel14[14] = {
    float2( 0.1889822,  0.0000000), float2(-0.2413606,  0.2211061),
    float2( 0.0369441, -0.4209591), float2( 0.3042194,  0.3968004),
    float2(-0.5582801, -0.0987519), float2( 0.5288516, -0.3364121),
    float2(-0.1768905,  0.6580239), float2(-0.3373494, -0.6495457),
    float2( 0.7319133,  0.2672935), float2(-0.7614338,  0.3143088),
    float2( 0.3670614, -0.7843889), float2( 0.2712490,  0.8647847),
    float2(-0.8175477, -0.4737856), float2( 0.9590766, -0.2108503)
};

static const float2 kVogel9[9] = {
    float2( 0.2357023,  0.0000000), float2(-0.3010296,  0.2757678),
    float2( 0.0460774, -0.5250282), float2( 0.3794283,  0.4948970),
    float2(-0.6962976, -0.1231652), float2( 0.6595939, -0.4195796),
    float2(-0.2206212,  0.8207000), float2(-0.4207486, -0.8101259),
    float2( 0.9128562,  0.3333736)
};

static const float2 kBlocker16[16] = {
    float2( 0.0000000,  0.0000000), float2(-0.0643462,  0.0589464),
    float2( 0.0168268, -0.1917271), float2( 0.1691601,  0.2206411),
    float2(-0.3488233, -0.0617025), float2( 0.3581767, -0.2278419),
    float2(-0.1273377,  0.4736723), float2(-0.2549643, -0.4909159),
    float2( 0.5760072,  0.2103568), float2(-0.6202700,  0.2560413),
    float2( 0.3081353, -0.6584579), float2( 0.2338343,  0.7455079),
    float2(-0.7524921, -0.3712880), float2( 0.8588937, -0.1636449),
    float2(-0.4981192,  0.7798377), float2(-0.1257021, -0.9460878)
};

static const float2 kVogel24[24] = {
    float2( 0.0615830,  0.1305407), float2(-0.2313819, -0.0946702),
    float2( 0.3028190, -0.1116572), float2(-0.1749573,  0.3394455),
    float2(-0.1137115, -0.4178154), float2( 0.4047140,  0.2556820),
    float2(-0.5121769,  0.0922400), float2( 0.3387470, -0.4446917),
    float2( 0.0538715,  0.5926758), float2(-0.4652367, -0.4235423),
    float2( 0.6614348, -0.0020563), float2(-0.5089644,  0.4691715),
    float2( 0.1158901, -0.7111010), float2( 0.3699026,  0.6606506),
    float2(-0.7481782, -0.2110603), float2( 0.7012735, -0.4037633),
    float2(-0.2547916,  0.7931157), float2(-0.3318508, -0.7830082),
    float2( 0.8364011,  0.2899004), float2(-0.8772971,  0.2647080),
    float2( 0.4369964, -0.8286122), float2( 0.2556358,  0.9102188),
    float2(-0.8229771, -0.5262695), float2( 0.9711161, -0.1328337)
};

static const float2 kRgss4[4] = {
    float2( 0.75,  0.25), float2(-0.75, -0.25),
    float2(-0.25,  0.75), float2( 0.25, -0.75)
};

void PlaneFromDerivs(
    float3 relWorldC,
    float3 dPdx,
    float3 dPdy,
    out float3 geoNormal,
    out float2 dz_duv,
    out float  sinTheta)
{
    float3 crossN = cross(dPdy, dPdx);
    float  lenSq  = dot(crossN, crossN);

    // Derive shadow projection direction from g_shadowmapTransform[2] (NOT g_lightDir,
    // which diverges whenever SunShadowHeightScale != 1.0, especially at night).
    float3 row0           = g_shadowmapTransform[0].xyz;
    float3 row1           = g_shadowmapTransform[1].xyz;
    float3 row2           = g_shadowmapTransform[2].xyz;
    float3 shadowLightDir = normalize(-row2);

    geoNormal = shadowLightDir;
    dz_duv    = float2(0.0, 0.0);
    sinTheta  = 0.0;

    if (lenSq > 1e-12) {
        float3 N = crossN * rsqrt(lenSq);
        if (dot(N, relWorldC) > 0.0) {
            N = -N;
        }
        geoNormal   = N;
        float NdotL = dot(N, shadowLightDir);
        sinTheta    = sqrt(saturate(1.0 - NdotL * NdotL));

        float nx    = dot(N, row0 * g_shadowBoxSize.x);
        float ny    = dot(N, row1 * g_shadowBoxSize.y);
        float nz    = dot(N, row2 * g_shadowBoxSize.z);
        float absNz = abs(nz);
        float fade  = smoothstep(0.10, 0.35, absNz);
        if (fade > 0.0) {
            float invNz    = rcp(max(absNz, 0.15)) * (nz < 0.0 ? -1.0 : 1.0);
            float zScaleX  = g_shadowBoxSize.x * rcp(max(g_shadowBoxSize.z, 1.0));
            float zScaleY  = g_shadowBoxSize.y * rcp(max(g_shadowBoxSize.z, 1.0));
            dz_duv.x       = -(nx * invNz) * zScaleX;
            dz_duv.y       = -(ny * invNz) * zScaleY;
            float maxSlope = 2.0 * zScaleX;
            dz_duv         = clamp(dz_duv, -maxSlope, maxSlope) * fade;
        }
    }
}

void ComputePlane1Sided(
    int2   px,
    float  zC,
    float4 relW4C,
    float3 relWorldC,
    out float3 geoNormal,
    out float2 dz_duv,
    out float  sinTheta)
{
    float zL = g_depthTexture.Load(int3(px + int2(-1,  0), 0)).r;
    float zR = g_depthTexture.Load(int3(px + int2( 1,  0), 0)).r;
    float zU = g_depthTexture.Load(int3(px + int2( 0, -1), 0)).r;
    float zD = g_depthTexture.Load(int3(px + int2( 0,  1), 0)).r;

    bool useR = abs(zR - zC) < abs(zC - zL);
    bool useD = abs(zD - zC) < abs(zC - zU);

    float4 col0 = float4(g_invViewProjMatrix._m00, g_invViewProjMatrix._m10, g_invViewProjMatrix._m20, g_invViewProjMatrix._m30);
    float4 col1 = float4(g_invViewProjMatrix._m01, g_invViewProjMatrix._m11, g_invViewProjMatrix._m21, g_invViewProjMatrix._m31);
    float4 col2 = float4(g_invViewProjMatrix._m02, g_invViewProjMatrix._m12, g_invViewProjMatrix._m22, g_invViewProjMatrix._m32);

    float  sX   = useR ? 1.0 : -1.0;
    float4 w4X  = relW4C + col0 * (sX * 2.0 * g_invScreenSize.x) + col2 * ((useR ? zR : zL) - zC);
    float3 dPdx = (w4X.xyz * rcp(w4X.w) - relWorldC) * sX;

    float  sY   = useD ? 1.0 : -1.0;
    float4 w4Y  = relW4C + col1 * (-sY * 2.0 * g_invScreenSize.y) + col2 * ((useD ? zD : zU) - zC);
    float3 dPdy = (w4Y.xyz * rcp(w4Y.w) - relWorldC) * sY;

    PlaneFromDerivs(relWorldC, dPdx, dPdy, geoNormal, dz_duv, sinTheta);
}

float ApplyTransShadow(float vis, float2 spUv) {
#if RU_HAS_TRANS_SLOT
    if ((g_flags & 1u) != 0u) {
        float transA = g_transShadowmapTexture.SampleLevel(g_transShadowmapSampler, spUv, 0.0).a;
        vis *= (1.0 - transA);
    }
#endif
    return vis;
}
)HLSL";

inline constexpr char kPcssPixelShadersHlsl[] = R"HLSL(
float4 PS_FastC3_1Tap(PSIn inp) : SV_Target0 {
    int2   px  = int2(inp.svPos.xy);
    float  z   = g_depthTexture.Load(int3(px, 0)).r;
    float2 uv  = inp.svPos.xy * g_invScreenSize;
    float4 rw4 = mul(g_invViewProjMatrix, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), z, 1.0));
    float3 rw  = rw4.xyz * rcp(rw4.w);
    float3 sp  = mul(g_shadowmapTransform, float4(rw, 1.0)).xyz;
    float alpha = ComputeCascadeAlpha(sp);
    if (alpha <= 0.0 || any(sp <= 0.0) || any(sp >= 1.0)) {
        discard;
    }
    float invRes = rcp(max((float)g_shadowmapDimensions.x, 1.0));
    float biasZ  = (0.45 * g_shadowBoxSize.x * invRes) * rcp(max(g_shadowBoxSize.z, 1.0));
    float vis    = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy, sp.z - biasZ);
    vis = ApplyTransShadow(vis, sp.xy);
    return float4(vis, vis, vis, alpha);
}

float4 PS_FastC2_4Tap(PSIn inp) : SV_Target0 {
    int2   px  = int2(inp.svPos.xy);
    float  z   = g_depthTexture.Load(int3(px, 0)).r;
    float2 uv  = inp.svPos.xy * g_invScreenSize;
    float4 rw4 = mul(g_invViewProjMatrix, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), z, 1.0));
    float3 rw  = rw4.xyz * rcp(rw4.w);
    float3 sp  = mul(g_shadowmapTransform, float4(rw, 1.0)).xyz;
    float alpha = ComputeCascadeAlpha(sp);
    if (alpha <= 0.0 || any(sp <= 0.0) || any(sp >= 1.0)) {
        discard;
    }
    float invRes = rcp(max((float)g_shadowmapDimensions.x, 1.0));
    float biasZ  = (0.45 * g_shadowBoxSize.x * invRes) * rcp(max(g_shadowBoxSize.z, 1.0));
    float rad = 1.15 * invRes;
    float acc = 0.0;
#if RU_TEMPORAL_TAA
    float  phi = TemporalIgnPhase(inp.svPos.xy) * 6.28318530718;
    float  sPhi, cPhi;
    sincos(phi, sPhi, cPhi);
    float2 rX = float2(cPhi, sPhi) * rad;
    float2 rY = float2(-sPhi, cPhi) * rad;
    [unroll] for (int i = 0; i < 4; ++i) {
        float2 off = kRgss4[i].x * rX + kRgss4[i].y * rY;
        acc += g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + off, sp.z - biasZ);
    }
#else
    // Unrotated 4-tap RGSS hardware-bilinear PCF: zero screen-space flicker under motion/SMAA T2x.
    [unroll] for (int i = 0; i < 4; ++i) {
        float2 off = kRgss4[i] * rad;
        acc += g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + off, sp.z - biasZ);
    }
#endif
    float vis = ApplyTransShadow(acc * 0.25, sp.xy);
    return float4(vis, vis, vis, alpha);
}

float4 PS_FastC1_GatePcss(PSIn inp) : SV_Target0 {
    int2   px       = int2(inp.svPos.xy);
    float  zNdc     = g_depthTexture.Load(int3(px, 0)).r;
    float2 screenUv = inp.svPos.xy * g_invScreenSize;
    float4 relW4    = mul(g_invViewProjMatrix, float4(screenUv * float2(2.0, -2.0) + float2(-1.0, 1.0), zNdc, 1.0));
    float3 relWorld = relW4.xyz * rcp(relW4.w);
    float3 sp       = mul(g_shadowmapTransform, float4(relWorld, 1.0)).xyz;
    float  alpha    = ComputeCascadeAlpha(sp);
    if (alpha <= 0.0 || any(sp <= 0.0) || any(sp >= 1.0)) {
        discard;
    }

    // Frostbite's shadow rasterizer already bakes DepthBias=+1000 & SlopeScaledDepthBias=2.4f
    // into D24S8. Skipping extra normal-offset/slope-bias on C1 (max filter <= 5.5 px) eliminates
    // peter-panning sawteeth on overhanging roofs while keeping 0% shadow acne across all scenes.
    float  shadowRes       = max((float)g_shadowmapDimensions.x, 1.0);
    float  invRes          = rcp(shadowRes);
    float  texelWorld      = g_shadowBoxSize.x * invRes;
    float  invBoxZ         = rcp(max(g_shadowBoxSize.z, 1.0));
    float  maxFPx          = min(GetEffectiveMaxFilterPx(shadowRes), 5.5);
    float  searchPx        = (g_maxBlockerDistM * g_tanHalfSunAngle) * (shadowRes * rcp(max(g_shadowBoxSize.x, 1.0)));
    float  clampedSearchPx = min(searchPx, maxFPx);
    float2 searchUv        = clampedSearchPx * invRes;

    float2 r  = searchUv * 0.80;
    float  c0 = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy,                  sp.z);
    float  c1 = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + float2( r.x, 0), sp.z);
    float  c2 = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + float2(-r.x, 0), sp.z);
    float  c3 = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + float2(0,  r.y), sp.z);
    float  c4 = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + float2(0, -r.y), sp.z);
    float  s5 = c0 + c1 + c2 + c3 + c4;
    if (s5 >= 4.999) {
        float vis = ApplyTransShadow(1.0, sp.xy);
        return float4(vis, vis, vis, alpha);
    }
    if (s5 <= 0.001) {
        return float4(0.0, 0.0, 0.0, alpha);
    }

    // Do NOT early-return 1.0 when blockerCnt == 0: s5 < 4.999 already proved an edge is present,
    // and close contact shadows (< blockerEps) must fall through to minC1Px PCF rather than clipping white.
    float  blockerEps = (1.15 * texelWorld) * invBoxZ;
    float  blockerSum = 0.0;
    int    blockerCnt = 0;
    float2 bStep      = searchUv * 0.62;
#if RU_TEMPORAL_TAA
    float  phi = TemporalIgnPhase(inp.svPos.xy) * 6.28318530718;
    float  sPhi, cPhi;
    sincos(phi, sPhi, cPhi);
    float2 bRotX = float2(cPhi, sPhi) * bStep;
    float2 bRotY = float2(-sPhi, cPhi) * bStep;
    float  spZB  = sp.z - blockerEps;
    [unroll] for (int by = -1; by <= 1; ++by) {
        [unroll] for (int bx = -1; bx <= 1; ++bx) {
            float2 off = (float)bx * bRotX + (float)by * bRotY;
            float  zS  = g_shadowmapTexture.SampleLevel(g_pointClampSampler, sp.xy + off, 0.0);
            bool   hit = (zS < spZB);
            blockerSum += hit ? zS : 0.0;
            blockerCnt += hit ? 1 : 0;
        }
    }
#else
    float spZB = sp.z - blockerEps;
    [unroll] for (int by = -1; by <= 1; ++by) {
        [unroll] for (int bx = -1; bx <= 1; ++bx) {
            float2 off = float2((float)bx, (float)by) * bStep;
            float  zS  = g_shadowmapTexture.SampleLevel(g_pointClampSampler, sp.xy + off, 0.0);
            bool   hit = (zS < spZB);
            blockerSum += hit ? zS : 0.0;
            blockerCnt += hit ? 1 : 0;
        }
    }
#endif

    float minC1Px  = (g_sliceIndex == 0u) ? g_minFilterPx : max(g_minFilterPx, 2.25);
    float filterPx = minC1Px;
    if (blockerCnt > 0) {
        float avgB = blockerSum * rcp((float)blockerCnt);
        filterPx   = clamp(max(0.0, (sp.z - avgB) * g_shadowBoxSize.z) * g_tanHalfSunAngle * (shadowRes * rcp(max(g_shadowBoxSize.x, 1.0))), minC1Px, maxFPx);
    }

#if RU_TEMPORAL_TAA
    float2 filterUv = filterPx * invRes;
    float2 fRotX    = float2(cPhi, sPhi) * filterUv;
    float2 fRotY    = float2(-sPhi, cPhi) * filterUv;
    float  acc      = 0.0;
    [unroll] for (int p = 0; p < 9; ++p) {
        float2 off = kVogel9[p].x * fRotX + kVogel9[p].y * fRotY;
        acc += g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + off, sp.z);
    }
    float vis = ApplyTransShadow(acc * (1.0 / 9.0), sp.xy);
#else
    // Unrotated 4x4 smooth tent-weighted hardware-bilinear PCF: 0% IGN shimmer, coherent L1 cache,
    // softens C1 shadowmap rasterization staircases better than Stock 5x5 tent while keeping real PCSS.
    float2 stepUv = (filterPx * 0.58) * invRes;
    static const float kOff4[4] = { -1.5, -0.5, 0.5, 1.5 };
    static const float kWt4[4]  = {  1.0,  2.0, 2.0, 1.0 };
    float acc = 0.0;
    [unroll] for (int py = 0; py < 4; ++py) {
        [unroll] for (int px2 = 0; px2 < 4; ++px2) {
            float2 off = float2(kOff4[px2], kOff4[py]) * stepUv;
            acc += g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + off, sp.z) * (kWt4[px2] * kWt4[py]);
        }
    }
    float vis = ApplyTransShadow(acc * (1.0 / 36.0), sp.xy);
#endif
    return float4(vis, vis, vis, alpha);
}

float4 PS_C0_Reconstruct(PSIn inp) : SV_Target0 {
    int2 px = int2(inp.svPos.xy);
    uint st = g_tileTex.Load(int3(px >> 4, 0));
    if (st == 3u) {
        discard;
    }
    if (st == 4u) {
        return float4(1.0, 1.0, 1.0, 1.0);
    }
    if (st == 5u) {
        return float4(0.0, 0.0, 0.0, 1.0);
    }

    float  zNdc     = g_depthTexture.Load(int3(px, 0)).r;
    float2 screenUv = inp.svPos.xy * g_invScreenSize;
    float4 relW4    = mul(g_invViewProjMatrix, float4(screenUv * float2(2.0, -2.0) + float2(-1.0, 1.0), zNdc, 1.0));
    float3 relWorld = relW4.xyz * rcp(relW4.w);
    float3 spRaw    = mul(g_shadowmapTransform, float4(relWorld, 1.0)).xyz;
    float  alpha    = ComputeCascadeAlpha(spRaw);
    if (alpha <= 0.0 || any(spRaw <= 0.0) || any(spRaw >= 1.0)) {
        discard;
    }

    if (st <= 1u) {
        float vis = ApplyTransShadow((float)st, spRaw.xy);
        return float4(vis, vis, vis, alpha);
    }

    uint hw, hh;
    g_halfShadowTex.GetDimensions(hw, hh);
    float2 hCoord   = (inp.svPos.xy - 0.5) * 0.5;
    float2 hFloor   = floor(hCoord);
    float2 fr       = hCoord - hFloor;
    float2 gatherUv = (hFloor + 1.0) * rcp(float2(hw, hh));

    float4 ds = g_halfLinDistTex.GatherRed(g_pointClampSampler, gatherUv);
    float4 vs = g_halfShadowTex.GatherRed(g_pointClampSampler, gatherUv);
    float4 fs = g_halfShadowTex.GatherGreen(g_pointClampSampler, gatherUv);

    float shadowRes = max((float)g_shadowmapDimensions.x, 1.0);
    float maxFPx    = GetEffectiveMaxFilterPx(shadowRes);

    float dC      = length(relWorld);
    float dThresh = max(dC * 0.015, 0.025);
    float maxDd   = max(max(abs(ds.x - dC), abs(ds.y - dC)), max(abs(ds.z - dC), abs(ds.w - dC)));

    float minV = min(min(vs.x, vs.y), min(vs.z, vs.w));
    float maxV = max(max(vs.x, vs.y), max(vs.z, vs.w));
    float maxF = max(max(fs.x, fs.y), max(fs.z, fs.w)) * maxFPx;

    // Gather order: w=(0,0), z=(1,0), x=(0,1), y=(1,1)
    float upVis;
    if (maxDd < dThresh) {
        float top = lerp(vs.w, vs.z, fr.x);
        float bot = lerp(vs.x, vs.y, fr.x);
        upVis     = lerp(top, bot, fr.y);
    } else {
        float invD = rcp(dThresh);
        float d00  = abs(ds.w - dC) * invD;
        float d10  = abs(ds.z - dC) * invD;
        float d01  = abs(ds.x - dC) * invD;
        float d11  = abs(ds.y - dC) * invD;
        float w00  = (1.0 - fr.x) * (1.0 - fr.y) * rcp(1.0 + d00 * d00);
        float w10  = fr.x         * (1.0 - fr.y) * rcp(1.0 + d10 * d10);
        float w01  = (1.0 - fr.x) * fr.y         * rcp(1.0 + d01 * d01);
        float w11  = fr.x         * fr.y         * rcp(1.0 + d11 * d11);
        upVis      = (vs.w * w00 + vs.z * w10 + vs.x * w01 + vs.y * w11) * rcp(max(w00 + w10 + w01 + w11, 1e-6));
    }

    float vis;
    if ((maxV - minV <= 0.02) || (maxF > 2.4)) {
        vis = upVis;
    } else {
        float invRes     = rcp(shadowRes);
        float texelWorld = g_shadowBoxSize.x * invRes;
        float invBoxZ    = rcp(max(g_shadowBoxSize.z, 1.0));
        float3 geoN;
        float2 dz_duv;
        float  sinTheta;
        ComputePlane1Sided(px, zNdc, relW4, relWorld, geoN, dz_duv, sinTheta);
        float3 sp         = mul(g_shadowmapTransform, float4(relWorld + geoN * ((0.55 * texelWorld) * sinTheta), 1.0)).xyz;
        float  slopeBiasZ = (0.30 * texelWorld * sinTheta + 0.15 * texelWorld) * invBoxZ;
        float2 qOff = (max(maxF, g_minFilterPx) * 0.58) * invRes;
#if RU_TEMPORAL_TAA
        float  phiQ = TemporalIgnPhase(inp.svPos.xy) * 6.28318530718;
        float  sQ, cQ;
        sincos(phiQ, sQ, cQ);
        float2 qX  = float2(cQ, sQ) * qOff;
        float2 qY  = float2(-sQ, cQ) * qOff;
        float2 o00 = -qX - qY;
        float2 o10 =  qX - qY;
        float2 o01 = -qX + qY;
        float2 o11 =  qX + qY;
#else
        // Unrotated 5-tap quincunx hardware-bilinear contact PCF: zero IGN flicker under SMAA T2x.
        float2 o00 = float2(-qOff.x, -qOff.y);
        float2 o10 = float2( qOff.x, -qOff.y);
        float2 o01 = float2(-qOff.x,  qOff.y);
        float2 o11 = float2( qOff.x,  qOff.y);
#endif
        float  cC   = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy,       sp.z - slopeBiasZ);
        float  c00  = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + o00, sp.z + min(dot(o00, dz_duv), 0.0) - slopeBiasZ);
        float  c10  = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + o10, sp.z + min(dot(o10, dz_duv), 0.0) - slopeBiasZ);
        float  c01  = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + o01, sp.z + min(dot(o01, dz_duv), 0.0) - slopeBiasZ);
        float  c11  = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + o11, sp.z + min(dot(o11, dz_duv), 0.0) - slopeBiasZ);
        vis = cC * 0.24 + (c00 + c10 + c01 + c11) * 0.19;
    }

    vis = ApplyTransShadow(vis, spRaw.xy);
    return float4(vis, vis, vis, alpha);
}
)HLSL";

inline constexpr char kPcssTileCsHlsl[] = R"HLSL(
RWTexture2D<uint>        u_tileOut       : register(u0);
RWStructuredBuffer<uint> u_penumbraTiles : register(u1);
RWStructuredBuffer<uint> u_solidTiles    : register(u2);
RWBuffer<uint>           u_indirectArgs  : register(u3);

groupshared uint gs_bits[4];
groupshared uint gs_penCount;
groupshared uint gs_solCount;
groupshared uint gs_penBase;
groupshared uint gs_solBase;

[numthreads(8, 8, 1)]
void CS_ClassifyQtr5_Core(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    if (gtid.y == 0u && gtid.x < 4u) {
        gs_bits[gtid.x] = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    uint tw, th;
    u_tileOut.GetDimensions(tw, th);
    uint  subX      = gtid.x >> 2u;
    uint  subY      = gtid.y >> 2u;
    uint  subIdx    = subY * 2u + subX;
    uint2 tileCoord = gid.xy * 2u + uint2(subX, subY);
    uint2 subGtid   = gtid.xy & 3u;
    bool  validTile = (tileCoord.x < tw && tileCoord.y < th);

    uint bits = 0u;
    if (validTile) {
        uint dw, dh;
        g_depthTexture.GetDimensions(dw, dh);
        uint2 fullPx = min(tileCoord * 16u + subGtid * 4u + 2u, uint2(dw - 1u, dh - 1u));
        float z      = g_depthTexture.Load(int3(fullPx, 0)).r;
        if (z >= 0.999999) {
            bits |= 4u;
        } else {
            float2 uv    = (float2(fullPx) + 0.5) * g_invScreenSize;
            float4 rw4   = mul(g_invViewProjMatrix, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), z, 1.0));
            float3 rw    = rw4.xyz * rcp(rw4.w);
            float3 sp    = mul(g_shadowmapTransform, float4(rw, 1.0)).xyz;
            float  alpha = (all(sp > 0.0) && all(sp < 1.0)) ? ComputeCascadeAlpha(sp) : 0.0;
            if (alpha <= 0.0) {
                bits |= 4u;
            } else {
                bits |= 8u;
                if (alpha < 0.999) {
                    bits |= 4u;
                }
                float shadowRes  = max((float)g_shadowmapDimensions.x, 1.0);
                float invRes     = rcp(shadowRes);
                float texelWorld = g_shadowBoxSize.x * invRes;
                float invBoxZ    = rcp(max(g_shadowBoxSize.z, 1.0));
                float maxFPx     = GetEffectiveMaxFilterPx(shadowRes);
                float bias       = (1.5 * texelWorld) * invBoxZ;
                float c0         = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy, sp.z - bias);
                float searchPx   = (g_maxBlockerDistM * g_tanHalfSunAngle) * (shadowRes * rcp(max(g_shadowBoxSize.x, 1.0)));
                float r          = min(searchPx, maxFPx) * invRes;
                float sBias      = (2.5 * texelWorld) * invBoxZ;
                float c1         = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + float2( r,  0), sp.z - sBias);
                float c2         = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + float2(-r,  0), sp.z - sBias);
                float c3         = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + float2( 0,  r), sp.z - sBias);
                float c4         = g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + float2( 0, -r), sp.z - sBias);
                float mn         = min(c0, min(min(c1, c2), min(c3, c4)));
                float mx         = max(c0, max(max(c1, c2), max(c3, c4)));
                if (mx > 0.001) {
                    bits |= 1u;
                }
                if (mn < 0.999) {
                    bits |= 2u;
                }
#if RU_HAS_TRANS_SLOT
                if ((g_flags & 1u) != 0u) {
                    float transA = g_transShadowmapTexture.SampleLevel(g_transShadowmapSampler, sp.xy, 0.0).a;
                    if (transA > 0.001) {
                        bits |= 3u;
                    }
                }
#endif
            }
        }
        if (bits != 0u) {
            InterlockedOr(gs_bits[subIdx], bits);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (validTile && subGtid.x == 0u && subGtid.y == 0u) {
        uint b = gs_bits[subIdx];
        if ((b & 8u) == 0u) {
            u_tileOut[tileCoord] = 3u;
        } else {
            uint visBits = b & 3u;
            bool isCore  = ((b & 4u) == 0u);
            if (visBits == 1u) {
                u_tileOut[tileCoord] = isCore ? 4u : 1u;
            } else if (visBits == 2u) {
                u_tileOut[tileCoord] = isCore ? 5u : 0u;
            } else {
                u_tileOut[tileCoord] = 2u;
            }
        }
    }
}

[numthreads(8, 8, 1)]
void CS_DilateTile3x3_Core(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID) {
    if (gtid.x == 0u && gtid.y == 0u) {
        gs_penCount = 0u;
        gs_solCount = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    uint w, h;
    g_tileTex.GetDimensions(w, h);
    bool inBounds = (dtid.x < w && dtid.y < h);
    bool isPen    = false;
    bool isSol    = false;
    uint localOff = 0u;

    if (inBounds) {
        uint c     = g_tileTex.Load(int3(dtid.xy, 0));
        uint outSt = 2u;
        if (c != 2u) {
            uint baseKind    = (c == 4u) ? 1u : (c == 5u) ? 0u : c;
            bool anyDiffVis  = false;
            bool allCoreSame = (c == 4u || c == 5u);
            bool anyInside   = (c != 3u);
            int2 tMax        = int2((int)w - 1, (int)h - 1);
            [unroll] for (int dy = -1; dy <= 1; ++dy) {
                [unroll] for (int dx = -1; dx <= 1; ++dx) {
                    int2 p     = clamp(int2(dtid.xy) + int2(dx, dy), int2(0, 0), tMax);
                    uint s     = g_tileTex.Load(int3(p, 0));
                    if (s != 3u) {
                        anyInside = true;
                    }
                    if (s != c) {
                        allCoreSame = false;
                    }
                    uint sKind = (s == 4u) ? 1u : (s == 5u) ? 0u : s;
                    if (sKind != 3u && baseKind != 3u && sKind != baseKind) {
                        anyDiffVis = true;
                    }
                    if (s == 2u) {
                        anyDiffVis = true;
                    }
                }
            }
            if (!anyInside) {
                outSt = 3u;
            } else if (baseKind == 3u || anyDiffVis) {
                outSt = 2u;
            } else if (allCoreSame) {
                outSt = c;
            } else {
                outSt = baseKind;
            }
        }
        u_tileOut[dtid.xy] = outSt;

        isPen = (outSt == 2u);
        isSol = (outSt != 2u && outSt != 3u);
        if (isPen) {
            InterlockedAdd(gs_penCount, 1u, localOff);
        } else if (isSol) {
            InterlockedAdd(gs_solCount, 1u, localOff);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (gtid.x == 0u && gtid.y == 0u) {
        if (gs_penCount > 0u) {
            InterlockedAdd(u_indirectArgs[0], gs_penCount, gs_penBase);
        }
        if (gs_solCount > 0u) {
            InterlockedAdd(u_indirectArgs[3], gs_solCount, gs_solBase);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (inBounds) {
        uint packed = (dtid.x & 0xFFFFu) | ((dtid.y & 0xFFFFu) << 16u);
        if (isPen) {
            u_penumbraTiles[gs_penBase + localOff] = packed;
        } else if (isSol) {
            u_solidTiles[gs_solBase + localOff] = packed;
        }
    }
}
)HLSL";

inline constexpr char kPcssSolidBorderCsHlsl[] = R"HLSL(
StructuredBuffer<uint>    g_tileList : register(t6);
RWTexture2D<unorm float2> u_halfOutA : register(u0);
RWTexture2D<unorm float2> u_halfOutB : register(u1);
RWTexture2D<float>        u_halfDOut : register(u2);

[numthreads(32, 1, 1)]
void CS_C0_SolidBorder(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    uint tid = gtid.x;
    if (tid >= 28u) {
        return;
    }

    uint  packed    = g_tileList[gid.x];
    uint2 tileCoord = uint2(packed & 0xFFFFu, packed >> 16u);
    uint  lx, ly;
    if (tid < 8u) {
        lx = tid;
        ly = 0u;
    } else if (tid < 16u) {
        lx = tid - 8u;
        ly = 7u;
    } else if (tid < 22u) {
        lx = 0u;
        ly = tid - 15u;
    } else {
        lx = 7u;
        ly = tid - 21u;
    }

    uint2 halfPx = tileCoord * 8u + uint2(lx, ly);
    uint  hw, hh;
    u_halfOutA.GetDimensions(hw, hh);
    if (halfPx.x >= hw || halfPx.y >= hh) {
        return;
    }

    uint  st   = g_tileTex.Load(int3(tileCoord, 0));
    float v    = (st == 1u || st == 4u) ? 1.0 : 0.0;
    u_halfOutA[halfPx] = float2(v, 0.0);
    u_halfOutB[halfPx] = float2(v, 0.0);

    uint   dw, dh;
    g_depthTexture.GetDimensions(dw, dh);
    uint2  fullPx = min(halfPx * 2u, uint2(dw - 1u, dh - 1u));
    float  zB     = g_depthTexture.Load(int3(fullPx, 0)).r;
    float2 uvB    = (float2(fullPx) + 0.5) * g_invScreenSize;
    float4 rw4B   = mul(g_invViewProjMatrix, float4(uvB * float2(2.0, -2.0) + float2(-1.0, 1.0), zB, 1.0));
    u_halfDOut[halfPx] = (zB >= 0.999999) ? 65000.0 : min(length(rw4B.xyz * rcp(rw4B.w)), 65000.0);
}
)HLSL";

inline constexpr char kPcssHalfCsHlsl[] = R"HLSL(
StructuredBuffer<uint>    g_tileList : register(t6);
RWTexture2D<unorm float2> u_halfOut  : register(u0);
RWTexture2D<float>        u_halfDOut : register(u1);

groupshared float  gs_z[10][10];
groupshared float2 gs_hv[10][10];
groupshared float  gs_hd[10][10];

[numthreads(8, 8, 1)]
void CS_C0_HalfPcss(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    uint  packed    = g_tileList[gid.x];
    uint2 tileCoord = uint2(packed & 0xFFFFu, packed >> 16u);
    uint2 halfPx    = tileCoord * 8u + gtid.xy;
    uint  hw, hh;
    u_halfOut.GetDimensions(hw, hh);
    uint  dw, dh;
    g_depthTexture.GetDimensions(dw, dh);
    uint2 fullPx = min(halfPx * 2u, uint2(dw - 1u, dh - 1u));

    int2 fullBase = int2(tileCoord * 16u);
    int2 dMax     = int2((int)dw - 1, (int)dh - 1);
    uint lid      = gtid.y * 8u + gtid.x;
    for (uint k = lid; k < 100u; k += 64u) {
        uint ly = k / 10u;
        uint lx = k - ly * 10u;
        int2 fp = clamp(fullBase + (int2((int)lx, (int)ly) - int2(1, 1)) * 2, int2(0, 0), dMax);
        gs_z[ly][lx] = g_depthTexture.Load(int3(fp, 0)).r;
    }
    GroupMemoryBarrierWithGroupSync();
    if (halfPx.x >= hw || halfPx.y >= hh) {
        return;
    }

    uint  lx   = gtid.x + 1u;
    uint  ly   = gtid.y + 1u;
    float zNdc = gs_z[ly][lx];
    if (zNdc >= 0.999999) {
        u_halfOut[halfPx]  = float2(1.0, 0.0);
        u_halfDOut[halfPx] = 65000.0;
        return;
    }

    float2 screenUv = (float2(fullPx) + 0.5) * g_invScreenSize;
    float4 relW4    = mul(g_invViewProjMatrix, float4(screenUv * float2(2.0, -2.0) + float2(-1.0, 1.0), zNdc, 1.0));
    float3 relWorld = relW4.xyz * rcp(relW4.w);
    u_halfDOut[halfPx] = min(length(relWorld), 65000.0);

    float3 spRaw = mul(g_shadowmapTransform, float4(relWorld, 1.0)).xyz;
    if (any(spRaw <= 0.0) || any(spRaw >= 1.0)) {
        u_halfOut[halfPx] = float2(1.0, 0.0);
        return;
    }

    float zL = gs_z[ly][lx - 1u];
    float zR = gs_z[ly][lx + 1u];
    float zU = gs_z[ly - 1u][lx];
    float zD = gs_z[ly + 1u][lx];
    bool useR = abs(zR - zNdc) < abs(zNdc - zL);
    bool useD = abs(zD - zNdc) < abs(zNdc - zU);
    float4 col0 = float4(g_invViewProjMatrix._m00, g_invViewProjMatrix._m10, g_invViewProjMatrix._m20, g_invViewProjMatrix._m30);
    float4 col1 = float4(g_invViewProjMatrix._m01, g_invViewProjMatrix._m11, g_invViewProjMatrix._m21, g_invViewProjMatrix._m31);
    float4 col2 = float4(g_invViewProjMatrix._m02, g_invViewProjMatrix._m12, g_invViewProjMatrix._m22, g_invViewProjMatrix._m32);
    float  sX   = useR ? 1.0 : -1.0;
    float4 w4X  = relW4 + col0 * (sX * 4.0 * g_invScreenSize.x) + col2 * ((useR ? zR : zL) - zNdc);
    float3 dPdx = (w4X.xyz * rcp(w4X.w) - relWorld) * sX;
    float  sY   = useD ? 1.0 : -1.0;
    float4 w4Y  = relW4 + col1 * (-sY * 4.0 * g_invScreenSize.y) + col2 * ((useD ? zD : zU) - zNdc);
    float3 dPdy = (w4Y.xyz * rcp(w4Y.w) - relWorld) * sY;
    float3 geoN;
    float2 dz_duv;
    float  sinTheta;
    PlaneFromDerivs(relWorld, dPdx, dPdy, geoN, dz_duv, sinTheta);

    float  shadowRes       = max((float)g_shadowmapDimensions.x, 1.0);
    float  invRes          = rcp(shadowRes);
    float  texelWorld      = g_shadowBoxSize.x * invRes;
    float  invBoxZ         = rcp(max(g_shadowBoxSize.z, 1.0));
    float  maxFPx          = GetEffectiveMaxFilterPx(shadowRes);
    float3 sp              = mul(g_shadowmapTransform, float4(relWorld + geoN * ((0.55 * texelWorld) * sinTheta), 1.0)).xyz;
    float  slopeBiasZ      = (0.30 * texelWorld * sinTheta + 0.15 * texelWorld) * invBoxZ;
    float  phi             = TemporalIgnPhase(float2(halfPx)) * 6.28318530718;
    float  sPhi, cPhi;
    sincos(phi, sPhi, cPhi);

    float  searchPx        = (g_maxBlockerDistM * g_tanHalfSunAngle) * (shadowRes * rcp(max(g_shadowBoxSize.x, 1.0)));
    float  clampedSearchPx = min(searchPx, maxFPx);
    float2 searchUv        = clampedSearchPx * invRes;
    float  blockerEps      = (0.85 * texelWorld + 0.65 * texelWorld * sinTheta) * invBoxZ;

    float2 bRotX      = float2(cPhi, sPhi) * searchUv;
    float2 bRotY      = float2(-sPhi, cPhi) * searchUv;
    float2 bDz        = float2(dot(bRotX, dz_duv), dot(bRotY, dz_duv));
    float  spZBlocker = sp.z - blockerEps;

    float blockerSum = 0.0;
    int   blockerCnt = 0;
#if RU_TEMPORAL_TAA
    [unroll] for (int b = 0; b < 10; ++b) {
        float2 k   = kBlocker10[b];
        float2 off = k.x * bRotX + k.y * bRotY;
        float  zS  = g_shadowmapTexture.SampleLevel(g_pointClampSampler, sp.xy + off, 0.0);
        bool   hit = (zS < spZBlocker + min(dot(k, bDz), 0.0));
        blockerSum += hit ? zS : 0.0;
        blockerCnt += hit ? 1 : 0;
    }
    if (blockerCnt == 0) {
        u_halfOut[halfPx] = float2(1.0, 0.0);
        return;
    }

    float avgB     = blockerSum * rcp((float)blockerCnt);
    float filterPx = clamp(max(0.0, (sp.z - avgB) * g_shadowBoxSize.z) * g_tanHalfSunAngle * (shadowRes * rcp(max(g_shadowBoxSize.x, 1.0))), g_minFilterPx, maxFPx);
    float normF    = saturate(filterPx * rcp(maxFPx));
    if (blockerCnt == 10 && filterPx <= clampedSearchPx * 0.72) {
        u_halfOut[halfPx] = float2(0.0, normF);
        return;
    }

    float2 filterUv = filterPx * invRes;
    float2 fRotX    = float2(cPhi, sPhi) * filterUv;
    float2 fRotY    = float2(-sPhi, cPhi) * filterUv;
    float2 fDz      = float2(dot(fRotX, dz_duv), dot(fRotY, dz_duv));
    float  spZPcf   = sp.z - slopeBiasZ;
    float  acc      = 0.0;
    [unroll] for (int p = 0; p < 14; ++p) {
        float2 k   = kVogel14[p];
        float2 off = k.x * fRotX + k.y * fRotY;
        acc += g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + off, spZPcf + min(dot(k, fDz), 0.0));
    }
    u_halfOut[halfPx] = float2(acc * (1.0 / 14.0), normF);
#else
    [unroll] for (int b = 0; b < 16; ++b) {
        float2 k   = kBlocker16[b];
        float2 off = k.x * bRotX + k.y * bRotY;
        float  zS  = g_shadowmapTexture.SampleLevel(g_pointClampSampler, sp.xy + off, 0.0);
        bool   hit = (zS < spZBlocker + min(dot(k, bDz), 0.0));
        blockerSum += hit ? zS : 0.0;
        blockerCnt += hit ? 1 : 0;
    }
    if (blockerCnt == 0) {
        u_halfOut[halfPx] = float2(1.0, 0.0);
        return;
    }

    float avgB     = blockerSum * rcp((float)blockerCnt);
    float filterPx = clamp(max(0.0, (sp.z - avgB) * g_shadowBoxSize.z) * g_tanHalfSunAngle * (shadowRes * rcp(max(g_shadowBoxSize.x, 1.0))), g_minFilterPx, maxFPx);
    float normF    = saturate(filterPx * rcp(maxFPx));
    if (blockerCnt == 16 && filterPx <= clampedSearchPx * 0.72) {
        u_halfOut[halfPx] = float2(0.0, normF);
        return;
    }

    float2 filterUv = filterPx * invRes;
    float2 fRotX    = float2(cPhi, sPhi) * filterUv;
    float2 fRotY    = float2(-sPhi, cPhi) * filterUv;
    float2 fDz      = float2(dot(fRotX, dz_duv), dot(fRotY, dz_duv));
    float  spZPcf   = sp.z - slopeBiasZ;
    float  acc      = 0.0;
    [unroll] for (int p = 0; p < 24; ++p) {
        float2 k   = kVogel24[p];
        float2 off = k.x * fRotX + k.y * fRotY;
        acc += g_shadowmapTexture.SampleCmpLevelZero(g_shadowmapSampler, sp.xy + off, spZPcf + min(dot(k, fDz), 0.0));
    }
    u_halfOut[halfPx] = float2(acc * (1.0 / 24.0), normF);
#endif
}

[numthreads(8, 8, 1)]
void CS_C0_HalfBilateral(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    uint  packed    = g_tileList[gid.x];
    uint2 tileCoord = uint2(packed & 0xFFFFu, packed >> 16u);
    uint2 hp        = tileCoord * 8u + gtid.xy;
    uint  hw, hh;
    g_halfShadowTex.GetDimensions(hw, hh);

    int2 base = int2(tileCoord * 8u);
    uint lid  = gtid.y * 8u + gtid.x;
    if (lid < 25u) {
        uint   qy       = lid / 5u;
        uint   qx       = lid - qy * 5u;
        int2   p00      = base + int2((int)qx * 2 - 1, (int)qy * 2 - 1);
        float2 gatherUv = (float2(p00) + 1.0) * rcp(float2(hw, hh));
        float4 vr       = g_halfShadowTex.GatherRed(g_pointClampSampler, gatherUv);
        float4 vg       = g_halfShadowTex.GatherGreen(g_pointClampSampler, gatherUv);
        float4 dd       = g_halfLinDistTex.GatherRed(g_pointClampSampler, gatherUv);
        uint   lx0      = qx * 2u;
        uint   ly0      = qy * 2u;
        gs_hv[ly0][lx0]           = float2(vr.w, vg.w);
        gs_hv[ly0][lx0 + 1u]      = float2(vr.z, vg.z);
        gs_hv[ly0 + 1u][lx0]      = float2(vr.x, vg.x);
        gs_hv[ly0 + 1u][lx0 + 1u] = float2(vr.y, vg.y);
        gs_hd[ly0][lx0]           = dd.w;
        gs_hd[ly0][lx0 + 1u]      = dd.z;
        gs_hd[ly0 + 1u][lx0]      = dd.x;
        gs_hd[ly0 + 1u][lx0 + 1u] = dd.y;
    }
    GroupMemoryBarrierWithGroupSync();
    if (hp.x >= hw || hp.y >= hh) {
        return;
    }

    uint   lx        = gtid.x + 1u;
    uint   ly        = gtid.y + 1u;
    float2 cVal      = gs_hv[ly][lx];
    float  maxFPx    = GetEffectiveMaxFilterPx(max((float)g_shadowmapDimensions.x, 1.0));
    float  filterPx  = cVal.y * maxFPx;
    float  dC        = gs_hd[ly][lx];
#if RU_TEMPORAL_TAA
    float  invDRange = rcp(max(dC * 0.012, 0.020));
    float  minSoftPx = 1.75;
    float  crossWeight = 0.18;
#else
    float  invDRange = rcp(max(dC * 0.015, 0.025));
    float  minSoftPx = 1.35;
    float  crossWeight = 0.30;
#endif

    // Prevent isolated blockerCnt==0 misses (vis=1, filterPx=0) inside soft foliage from skipping denoise
    // and leaving bright white 2x2 stipple dots on curved fenders/roofs.
    float effFilterPx = filterPx;
    if (filterPx <= minSoftPx && cVal.x > 0.99) {
        float nF = 0.0;
        if (abs(gs_hd[ly][lx - 1u] - dC) * invDRange < 1.0) nF = max(nF, gs_hv[ly][lx - 1u].y);
        if (abs(gs_hd[ly][lx + 1u] - dC) * invDRange < 1.0) nF = max(nF, gs_hv[ly][lx + 1u].y);
        if (abs(gs_hd[ly - 1u][lx] - dC) * invDRange < 1.0) nF = max(nF, gs_hv[ly - 1u][lx].y);
        if (abs(gs_hd[ly + 1u][lx] - dC) * invDRange < 1.0) nF = max(nF, gs_hv[ly + 1u][lx].y);
        effFilterPx = max(effFilterPx, nF * maxFPx);
    }

    if (effFilterPx <= minSoftPx) {
        u_halfOut[hp] = cVal;
        return;
    }

    // Crisp 5-tap axial cross bilateral with tight squared depth rejection:
    // eliminates 6x6 diagonal box blotchiness while preserving taillight, exhaust, and fine leaf detail.
    float softBlend = saturate((effFilterPx - minSoftPx) * 0.5);
    float wSum      = 1.0;
    float vSum      = cVal.x;
    float fSum      = cVal.y;

    static const int2 kCross4[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    [unroll] for (int i = 0; i < 4; ++i) {
        float  dn = gs_hd[ly + kCross4[i].y][lx + kCross4[i].x];
        float2 nv = gs_hv[ly + kCross4[i].y][lx + kCross4[i].x];
        float  dW = saturate(1.0 - abs(dn - dC) * invDRange);
        float  w  = crossWeight * (dW * dW) * softBlend;
        vSum += nv.x * w;
        fSum += nv.y * w;
        wSum += w;
    }
    u_halfOut[hp] = float2(vSum * rcp(wSum), fSum * rcp(wSum));
}
)HLSL";

// Bit-exact replacement for Frostbite's retail Quality=1 (5x5 tent) ShadowAccum PS,
// eliminating the retail 25-iteration dynamic icb[25] runtime loop that sums constant 61.0
// on every pixel and discarding outside the cascade volume before the 9x gather4_c taps.
inline constexpr char kStockTentFastHlsl[] = R"HLSL(
cbuffer FrostbiteGlobals : register(b0) {
    float3 g_cameraPos;
    float  _pad0;
    float2 g_invScreenSize;
    float2 _pad1;
    row_major float4x4 g_invViewProjMatrix;
    row_major float4x4 g_viewToShadowMatrix;
    float4 g_shadowmapHalfSizeAndInvHalfSize;
    float4 g_shadowmapPoissonScale;
    float4 g_shadowmapNoiseTilingFactor;
    float3 g_shadowBoxSize;
    float  _pad2;
    float3 g_shadowBoxHalfSize;
    float  _pad3;
    float3 g_shadowFadeOffset;
    float  g_shadowFadeSlope;
    float3 g_lightDir;
    float  _pad4;
    row_major float4x4 g_shadowmapTransform;
    uint4  g_shadowmapDimensions;
};

Texture2D<float> g_shadowmapTexture : register(t0);
#if RU_HAS_TRANS_SLOT
Texture2D<float4> g_transShadowmapTexture : register(t1);
Texture2D<float>  g_depthTexture          : register(t2);
SamplerState      g_transShadowmapSampler : register(s1);
#else
Texture2D<float>  g_depthTexture          : register(t1);
#endif
SamplerComparisonState g_shadowmapSampler : register(s0);

float4 PS_StockTentFast(float4 svPos : SV_Position) : SV_Target0 {
    int2   px   = int2(svPos.xy);
    float  z    = g_depthTexture.Load(int3(px, 0)).r;
    float2 uv   = svPos.xy * g_invScreenSize;
    float4 clip = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), z, 1.0);
    float4 rw4  = mul(g_invViewProjMatrix, clip);
    float3 rw   = rw4.xyz * rcp(rw4.w);
    float3 sp   = mul(g_shadowmapTransform, float4(rw, 1.0)).xyz;

    float3 dist  = abs(sp * g_shadowBoxSize + g_shadowBoxHalfSize);
    float3 fade  = saturate(dist * g_shadowFadeSlope + g_shadowFadeOffset);
    float  alpha = min(fade.z, min(fade.x, fade.y));
    if (alpha <= 0.0) {
        discard;
    }

    float  res    = max((float)g_shadowmapDimensions.x, 1.0);
    float  invRes = rcp(res);
    float2 tc     = sp.xy * res + 0.5;
    float2 base   = floor(tc);
    float2 f      = tc - base;
    float2 uv0    = base * invRes;

    float4 g00 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2(-2, -2));
    float4 g10 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 0, -2));
    float4 g20 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 2, -2));
    float4 g01 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2(-2,  0));
    float4 g11 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 0,  0));
    float4 g21 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 2,  0));
    float4 g02 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2(-2,  2));
    float4 g12 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 0,  2));
    float4 g22 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 2,  2));

    float s[6][6];
    s[0][0]=g00.w; s[1][0]=g00.z; s[2][0]=g10.w; s[3][0]=g10.z; s[4][0]=g20.w; s[5][0]=g20.z;
    s[0][1]=g00.x; s[1][1]=g00.y; s[2][1]=g10.x; s[3][1]=g10.y; s[4][1]=g20.x; s[5][1]=g20.y;
    s[0][2]=g01.w; s[1][2]=g01.z; s[2][2]=g11.w; s[3][2]=g11.z; s[4][2]=g21.w; s[5][2]=g21.z;
    s[0][3]=g01.x; s[1][3]=g01.y; s[2][3]=g11.x; s[3][3]=g11.y; s[4][3]=g21.x; s[5][3]=g21.y;
    s[0][4]=g02.w; s[1][4]=g02.z; s[2][4]=g12.w; s[3][4]=g12.z; s[4][4]=g22.w; s[5][4]=g22.z;
    s[0][5]=g02.x; s[1][5]=g02.y; s[2][5]=g12.x; s[3][5]=g12.y; s[4][5]=g22.x; s[5][5]=g22.y;

    static const float W5[5][5] = {
        {1, 2, 2, 2, 1},
        {2, 3, 4, 3, 2},
        {2, 4, 5, 4, 2},
        {2, 3, 4, 3, 2},
        {1, 2, 2, 2, 1}
    };

    float sum = 0.0;
    [unroll] for (int r = 0; r < 5; ++r) {
        [unroll] for (int c = 0; c < 5; ++c) {
            float b0 = lerp(s[c][r],   s[c+1][r],   f.x);
            float b1 = lerp(s[c][r+1], s[c+1][r+1], f.x);
            sum += lerp(b0, b1, f.y) * W5[r][c];
        }
    }

    float vis = sum * (1.0 / 61.0);
#if RU_HAS_TRANS_SLOT
    float transA = g_transShadowmapTexture.SampleLevel(g_transShadowmapSampler, sp.xy, 0.0).a;
    vis *= (1.0 - transA);
#endif
    return float4(vis, vis, vis, alpha);
}
)HLSL";

} // namespace ru::display::shadows_detail
