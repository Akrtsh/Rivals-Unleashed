struct VSIn {
    float2 pos    : POSITION;
    float2 uv     : TEXCOORD0;
    float4 col    : COLOR0;
    float2 params : TEXCOORD1;
};
struct PSIn {
    float4 pos    : SV_POSITION;
    float2 uv     : TEXCOORD0;
    float4 col    : COLOR0;
    float2 params : TEXCOORD1;
};
Texture2D<float> gFont : register(t0);
SamplerState gSamp : register(s0);

PSIn HudVS(VSIn v) {
    PSIn o;
    o.pos    = float4(v.pos, 0.0, 1.0);
    o.uv     = v.uv;
    o.col    = v.col;
    o.params = v.params;
    return o;
}

float4 HudPS(PSIn p) : SV_Target {
    if (p.params.y < 0.5) {
        return float4(p.col.rgb, p.col.a * gFont.Sample(gSamp, p.uv));
    }
    if (p.params.y < 1.5) {
        return p.col;
    }
    float cov = saturate(0.5 + p.params.x - abs(p.uv.y));
    return float4(p.col.rgb, p.col.a * cov);
}
