#include "passes/UnleashedShadowsCommon.hlsli"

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
