#include "passes/UnleashedShadowsCommon.hlsli"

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
