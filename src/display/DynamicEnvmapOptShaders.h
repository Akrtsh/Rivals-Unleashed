// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display::envmap_opt_detail {

// ---------------------------------------------------------------------------
// Embedded HLSL: Depth-Guided Parallax Reprojection & Single-Pass Mipgen
// ---------------------------------------------------------------------------

inline constexpr char kHlslEnvOpt[] = R"HLSL(
cbuffer EnvOptCB : register(b0) {
    float4 g_projAndRes;   // x = Kz (far/(far-near)), y = -Kw (near*far/(far-near)), z = invRes, w = 0
    uint4  g_tailParams;   // x = srcMipSize, y = numOutMips, z = activeFace, w = 0
    uint4  g_faces[2];     // packed face indices (up to 6)
    float4 g_faceDelta[6]; // xyz = curPos - faceCapPos[k]
};

TextureCube<float4>      g_rawColorCube   : register(t0);
TextureCube<float>       g_liveDepthCube  : register(t1);
Texture2DArray<float4>   g_rawColorArray  : register(t2);
Texture2DArray<float>    g_liveDepthArray : register(t3);
Texture2DArray<float4>   g_srcMipArray    : register(t0);

SamplerState             g_linearClamp    : register(s0);
SamplerState             g_pointClamp     : register(s1);

RWTexture2DArray<float4> g_outUav0 : register(u0);
RWTexture2DArray<float4> g_outUav1 : register(u1);
RWTexture2DArray<float4> g_outUav2 : register(u2);
RWTexture2DArray<float4> g_outUav3 : register(u3);
RWTexture2DArray<float4> g_outUav4 : register(u4);

groupshared float4 g_lds[16][16];

struct VSOut {
    float4 svPos : SV_Position;
};

VSOut VS_Fullscreen(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.svPos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

uint GetFaceIdx(uint z) {
    return (z < 4u) ? g_faces[0][z] : g_faces[1][z - 4u];
}

void GetFaceBasis(uint face, out float3 origin, out float3 axisU, out float3 axisV) {
    if (face == 0u)      { origin = float3( 1.0,  1.0,  1.0); axisU = float3( 0.0,  0.0, -1.0); axisV = float3( 0.0, -1.0,  0.0); }
    else if (face == 1u) { origin = float3(-1.0,  1.0, -1.0); axisU = float3( 0.0,  0.0,  1.0); axisV = float3( 0.0, -1.0,  0.0); }
    else if (face == 2u) { origin = float3(-1.0,  1.0, -1.0); axisU = float3( 1.0,  0.0,  0.0); axisV = float3( 0.0,  0.0,  1.0); }
    else if (face == 3u) { origin = float3(-1.0, -1.0,  1.0); axisU = float3( 1.0,  0.0,  0.0); axisV = float3( 0.0,  0.0, -1.0); }
    else if (face == 4u) { origin = float3(-1.0,  1.0,  1.0); axisU = float3( 1.0,  0.0,  0.0); axisV = float3( 0.0, -1.0,  0.0); }
    else                 { origin = float3( 1.0,  1.0, -1.0); axisU = float3(-1.0,  0.0,  0.0); axisV = float3( 0.0, -1.0,  0.0); }
}

uint DirToFaceIndex(float3 d) {
    float3 a = abs(d);
    if (a.x >= a.y && a.x >= a.z) return (d.x >= 0.0) ? 0u : 1u;
    if (a.y >= a.x && a.y >= a.z) return (d.y >= 0.0) ? 2u : 3u;
    return (d.z >= 0.0) ? 4u : 5u;
}

float4 PS_ReprojectEnvFace(VSOut inp) : SV_Target0 {
    uint  faceIdx = g_tailParams.z;
    uint2 pix     = uint2(inp.svPos.xy);

    // Fast path when the envmap anchor has not moved since this face was rasterized.
    float3 initDelta = g_faceDelta[faceIdx].xyz;
    if (dot(initDelta, initDelta) < 1e-6) {
        return g_rawColorArray.Load(int4(pix, faceIdx, 0));
    }

    // Distant sky / clouds / horizon have zero parallax shift; return unshifted cubemap texel.
    float zInit = g_liveDepthArray.Load(int4(pix, faceIdx, 0));
    if (zInit >= 0.99995) {
        return g_rawColorArray.Load(int4(pix, faceIdx, 0));
    }

    float invRes = g_projAndRes.z;
    float step2  = 2.0 * invRes;
    float3 origin, axisU, axisV;
    GetFaceBasis(faceIdx, origin, axisU, axisV);
    float3 rawDir = origin + ((float(pix.x) + 0.5) * step2) * axisU + ((float(pix.y) + 0.5) * step2) * axisV;
    float  rawLen = length(rawDir);
    float3 rayDir = rawDir * rcp(rawLen);

    // 3-step iterative depth-guided parallax search across continuous TextureCube faces.
    // Uses CPU-precomputed per-face deltas (curPos - faceCapPos[k]) to avoid FP32 cancellation
    // at large world coordinates and reads live depth directly without copying.
    float3 dir       = rayDir;
    float  tCur      = 100.0;
    bool   hitFinite = false;

    [unroll] for (int iter = 0; iter < 3; ++iter) {
        uint   k;
        float3 delta;
        float  zNdc;
        float  tCap;
        if (iter == 0) {
            k     = faceIdx;
            delta = initDelta;
            zNdc  = zInit;
            float zView = g_projAndRes.y * rcp(max(g_projAndRes.x - zNdc, 1e-5));
            tCap = zView * rawLen;
        } else {
            k     = DirToFaceIndex(dir);
            delta = g_faceDelta[k].xyz;
            zNdc  = g_liveDepthCube.SampleLevel(g_pointClamp, dir, 0.0);
            if (zNdc >= 0.99995) {
                break;
            }
            float zView  = g_projAndRes.y * rcp(max(g_projAndRes.x - zNdc, 1e-5));
            float maxAbs = max(abs(dir.x), max(abs(dir.y), abs(dir.z)));
            tCap = zView * rcp(max(maxAbs, 1e-4));
        }
        float3 hitRel = dir * tCap - delta;
        tCur          = max(dot(hitRel, rayDir), 0.35);

        float3 nextV  = delta + rayDir * tCur;
        float  nextL  = max(length(nextV), 1e-4);
        dir           = nextV * rcp(nextL);
        hitFinite     = true;
    }

    // Disocclusion guard: if the converged ray hits a much closer foreground occluder than expected,
    // fall back to unshifted rayDir rather than smearing close poles/guardrails onto background pixels.
    if (hitFinite) {
        uint   kF      = DirToFaceIndex(dir);
        float3 deltaF  = g_faceDelta[kF].xyz;
        float  zF      = g_liveDepthCube.SampleLevel(g_pointClamp, dir, 0.0);
        float  expectL = length(deltaF + rayDir * tCur);
        if (zF < 0.99995) {
            float zViewF  = g_projAndRes.y * rcp(max(g_projAndRes.x - zF, 1e-5));
            float maxAbsF = max(abs(dir.x), max(abs(dir.y), abs(dir.z)));
            float tCapF   = zViewF * rcp(max(maxAbsF, 1e-4));
            if (tCapF + max(0.30 * expectL, 1.0) < expectL) {
                dir = rayDir;
            }
        }
    }

    return g_rawColorCube.SampleLevel(g_linearClamp, dir, 0.0);
}

[numthreads(16, 16, 1)]
void CS_DownsampleMips1To5(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    uint   faceIdx = GetFaceIdx(gid.z);
    uint2  p1      = gid.xy * 16u + gtid.xy;
    float  invRes  = g_projAndRes.z;
    float2 uv      = (float2(p1) * 2.0 + 1.0) * invRes;
    float4 m1      = g_srcMipArray.SampleLevel(g_linearClamp, float3(uv, float(faceIdx)), 0.0);
    g_outUav0[uint3(p1, faceIdx)] = m1;
    g_lds[gtid.y][gtid.x] = m1;
    GroupMemoryBarrierWithGroupSync();

    if ((gtid.x & 1u) == 0u && (gtid.y & 1u) == 0u) {
        float4 v = 0.25 * (g_lds[gtid.y][gtid.x] + g_lds[gtid.y][gtid.x + 1u] +
                           g_lds[gtid.y + 1u][gtid.x] + g_lds[gtid.y + 1u][gtid.x + 1u]);
        g_outUav1[uint3(gid.xy * 8u + (gtid.xy >> 1u), faceIdx)] = v;
        g_lds[gtid.y][gtid.x] = v;
    }
    GroupMemoryBarrierWithGroupSync();

    if ((gtid.x & 3u) == 0u && (gtid.y & 3u) == 0u) {
        float4 v = 0.25 * (g_lds[gtid.y][gtid.x] + g_lds[gtid.y][gtid.x + 2u] +
                           g_lds[gtid.y + 2u][gtid.x] + g_lds[gtid.y + 2u][gtid.x + 2u]);
        g_outUav2[uint3(gid.xy * 4u + (gtid.xy >> 2u), faceIdx)] = v;
        g_lds[gtid.y][gtid.x] = v;
    }
    GroupMemoryBarrierWithGroupSync();

    if ((gtid.x & 7u) == 0u && (gtid.y & 7u) == 0u) {
        float4 v = 0.25 * (g_lds[gtid.y][gtid.x] + g_lds[gtid.y][gtid.x + 4u] +
                           g_lds[gtid.y + 4u][gtid.x] + g_lds[gtid.y + 4u][gtid.x + 4u]);
        g_outUav3[uint3(gid.xy * 2u + (gtid.xy >> 3u), faceIdx)] = v;
        g_lds[gtid.y][gtid.x] = v;
    }
    GroupMemoryBarrierWithGroupSync();

    if (gtid.x == 0u && gtid.y == 0u) {
        float4 v = 0.25 * (g_lds[0][0] + g_lds[0][8] + g_lds[8][0] + g_lds[8][8]);
        g_outUav4[uint3(gid.xy, faceIdx)] = v;
    }
}

[numthreads(16, 16, 1)]
void CS_DownsampleTail(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    uint  faceIdx = GetFaceIdx(gid.z);
    uint  srcDim  = g_tailParams.x;
    uint  outMips = g_tailParams.y;
    uint  d1      = srcDim >> 1u;
    uint2 p1      = gid.xy * 16u + gtid.xy;

    float4 m1 = float4(0.0, 0.0, 0.0, 0.0);
    if (p1.x < d1 && p1.y < d1) {
        float  invSrc = rcp(float(srcDim));
        float2 uv     = (float2(p1) * 2.0 + 1.0) * invSrc;
        m1 = g_srcMipArray.SampleLevel(g_linearClamp, float3(uv, float(faceIdx)), 0.0);
        g_outUav0[uint3(p1, faceIdx)] = m1;
    }
    g_lds[gtid.y][gtid.x] = m1;
    GroupMemoryBarrierWithGroupSync();

    if (outMips >= 2u) {
        uint  d2 = d1 >> 1u;
        uint2 p2 = gid.xy * 8u + (gtid.xy >> 1u);
        if ((gtid.x & 1u) == 0u && (gtid.y & 1u) == 0u && p2.x < d2 && p2.y < d2) {
            float4 v = 0.25 * (g_lds[gtid.y][gtid.x] + g_lds[gtid.y][gtid.x + 1u] +
                               g_lds[gtid.y + 1u][gtid.x] + g_lds[gtid.y + 1u][gtid.x + 1u]);
            g_outUav1[uint3(p2, faceIdx)] = v;
            g_lds[gtid.y][gtid.x] = v;
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (outMips >= 3u) {
        uint  d3 = d1 >> 2u;
        uint2 p3 = gid.xy * 4u + (gtid.xy >> 2u);
        if ((gtid.x & 3u) == 0u && (gtid.y & 3u) == 0u && p3.x < d3 && p3.y < d3) {
            float4 v = 0.25 * (g_lds[gtid.y][gtid.x] + g_lds[gtid.y][gtid.x + 2u] +
                               g_lds[gtid.y + 2u][gtid.x] + g_lds[gtid.y + 2u][gtid.x + 2u]);
            g_outUav2[uint3(p3, faceIdx)] = v;
            g_lds[gtid.y][gtid.x] = v;
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (outMips >= 4u) {
        uint  d4 = d1 >> 3u;
        uint2 p4 = gid.xy * 2u + (gtid.xy >> 3u);
        if ((gtid.x & 7u) == 0u && (gtid.y & 7u) == 0u && p4.x < d4 && p4.y < d4) {
            float4 v = 0.25 * (g_lds[gtid.y][gtid.x] + g_lds[gtid.y][gtid.x + 4u] +
                               g_lds[gtid.y + 4u][gtid.x] + g_lds[gtid.y + 4u][gtid.x + 4u]);
            g_outUav3[uint3(p4, faceIdx)] = v;
            g_lds[gtid.y][gtid.x] = v;
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (outMips >= 5u) {
        uint  d5 = d1 >> 4u;
        uint2 p5 = gid.xy;
        if (gtid.x == 0u && gtid.y == 0u && p5.x < d5 && p5.y < d5) {
            float4 v = 0.25 * (g_lds[0][0] + g_lds[0][8] + g_lds[8][0] + g_lds[8][8]);
            g_outUav4[uint3(p5, faceIdx)] = v;
        }
    }
}
)HLSL";

} // namespace ru::display::envmap_opt_detail
