#include "common/Noise.hlsli"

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

float TemporalIgnPhase(float2 px) {
#if RU_TEMPORAL_TAA
    return frac(RuInterleavedGradientNoise(px) + float(g_temporalPhase & 15u) * 0.61803399);
#else
    return RuInterleavedGradientNoise(px);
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
