Buffer<uint> g_tileList : register(t0);

cbuffer MbTileOverlayCB : register(b0) {
    uint2  g_frameDims;
    uint2  g_pad0;
    float4 g_tileColor;
};

struct MbTileOut {
    float4 svPos   : SV_Position;
    float2 localUv : TEXCOORD0;
};

MbTileOut VS_MbTileOverlay(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    MbTileOut o;
    uint packed = g_tileList[iid];
    uint tx = packed & 0xFFFFu;
    uint ty = packed >> 16u;
    float x0 = float(tx * 16u);
    float y0 = float(ty * 16u);
    float x1 = float(min((tx + 1u) * 16u, g_frameDims.x));
    float y1 = float(min((ty + 1u) * 16u, g_frameDims.y));
    float2 px = float2(((vid & 1u) != 0u) ? x1 : x0, ((vid & 2u) != 0u) ? y1 : y0);
    float2 uv = px / float2(g_frameDims);
    o.svPos   = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    o.localUv = (px - float2(x0, y0)) * (1.0f / 16.0f);
    return o;
}

float4 PS_MbTileOverlay(MbTileOut input) : SV_Target0 {
    float3 rgb   = g_tileColor.rgb;
    float  alpha = g_tileColor.a;
    float2 dPx   = min(input.localUv, 1.0f - input.localUv) / max(fwidth(input.localUv), 1e-5f);
    if (min(dPx.x, dPx.y) < 0.75f) {
        rgb *= 0.45f;
        alpha = max(alpha, 0.55f);
    }
    return float4(saturate(rgb), alpha);
}
