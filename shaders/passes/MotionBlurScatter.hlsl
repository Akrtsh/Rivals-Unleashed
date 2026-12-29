#include "passes/MotionBlurCommon.hlsli"

Texture2D<float2> g_tileMaxTex : register(t0);

struct ScatterOut {
    float4 svPos : SV_Position;
    float2 vel   : TEXCOORD0;
};

ScatterOut VS_VelocityScatter(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    ScatterOut o;
    uint tx = iid % g_tileDims.x;
    uint ty = iid / g_tileDims.x;
    float2 v = g_tileMaxTex.Load(int3(tx, ty, 0));
    float lenSq = dot(v, v);
    if (lenSq < 0.25f) {
        o.svPos = float4(0.0f, 0.0f, 0.0f, 0.0f);
        o.vel   = float2(0.0f, 0.0f);
        return o;
    }

    float speed = sqrt(lenSq);
    float2 dir  = v / speed;
    float2 perp = float2(-dir.y, dir.x);

    float sx = ((vid & 1u) != 0u) ? 1.0f : -1.0f;
    float sy = ((vid & 2u) != 0u) ? 1.0f : -1.0f;

    // Conservative half-extents: half blur span + 1 full tile along motion axis,
    // and 1 full tile orthogonal for diagonal rotation and tile-lookup jitter.
    float extAlong = 0.5f * speed + 16.0f;
    float extPerp  = 16.0f;

    float2 centerPx = (float2(tx, ty) + 0.5f) * 16.0f - g_centerBias * v;
    float2 cornerPx = centerPx + dir * (sx * extAlong) + perp * (sy * extPerp);

    float2 tileGridPx = float2(g_tileDims) * 16.0f;
    float2 uv         = cornerPx / tileGridPx;
    float2 ndc        = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);

    // Encode smaller depth for faster velocities so hardware LESS depth keeps
    // the exact largest-magnitude vector without component-wise angle corruption.
    float z = saturate(1.0f - speed / max(g_maxBlurPx, 1.0f));
    o.svPos = float4(ndc, z, 1.0f);
    o.vel   = v;
    return o;
}

float2 PS_VelocityScatter(ScatterOut input) : SV_Target0 {
    return input.vel;
}
