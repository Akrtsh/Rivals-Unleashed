struct RuVsFullscreenOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};
RuVsFullscreenOut VS_FullscreenTriangleUv(uint vid : SV_VertexID) {
    RuVsFullscreenOut o;
    o.uv  = float2((vid << 1u) & 2u, vid & 2u);
    o.pos = float4(o.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return o;
}
