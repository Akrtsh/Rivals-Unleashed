#include "passes/UnleashedShadowsCommon.hlsli"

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
