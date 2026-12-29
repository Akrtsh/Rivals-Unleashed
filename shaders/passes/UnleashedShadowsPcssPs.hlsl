#include "passes/UnleashedShadowsCommon.hlsli"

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
