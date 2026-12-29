Texture2D<float4> g_srcTex : register(t0);

cbuffer RcasParams : register(b0)
{
    float g_rcasConst;
    int2  g_maxCoord;
    float g_pad;
};

float RcasLuma(float3 rgb)
{
    return dot(rgb, float3(0.299f, 0.587f, 0.114f));
}

float4 PS_Fsr1Rcas(float4 pos : SV_Position) : SV_Target0
{
    int2 p = clamp(int2(pos.xy), int2(0, 0), g_maxCoord);

    float3 b    = g_srcTex.Load(int3(p.x, max(p.y - 1, 0), 0)).rgb;
    float3 d    = g_srcTex.Load(int3(max(p.x - 1, 0), p.y, 0)).rgb;
    float3 e    = g_srcTex.Load(int3(p.x, p.y, 0)).rgb;
    float3 f    = g_srcTex.Load(int3(min(p.x + 1, g_maxCoord.x), p.y, 0)).rgb;
    float3 hCol = g_srcTex.Load(int3(p.x, min(p.y + 1, g_maxCoord.y), 0)).rgb;

    float bL = b.b * 0.5f + (b.r * 0.5f + b.g);
    float dL = d.b * 0.5f + (d.r * 0.5f + d.g);
    float eL = e.b * 0.5f + (e.r * 0.5f + e.g);
    float fL = f.b * 0.5f + (f.r * 0.5f + f.g);
    float hL = hCol.b * 0.5f + (hCol.r * 0.5f + hCol.g);

    float nz = 0.25f * (bL + dL + fL + hL) - eL;
    float range = max(max(max(bL, dL), max(eL, max(fL, hL))) - min(min(bL, dL), min(eL, min(fL, hL))), 1e-5f);
    nz = saturate(abs(nz) * rcp(range));
    nz = -0.5f * nz + 1.0f;

    float3 mn4 = min(min(b, d), min(f, hCol));
    float3 mx4 = max(max(b, d), max(f, hCol));
    float3 hitMin = min(mn4, e) * rcp(max(4.0f * mx4, 1e-5f));
    float3 hitMax = (1.0f - max(mx4, e)) * rcp(min(4.0f * mn4 - 4.0f, -1e-5f));
    float3 lobeRGB = max(-hitMin, hitMax);

    const float kRcasLimit = 0.25f - (1.0f / 16.0f);
    float lobe = max(-kRcasLimit, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0f)) * g_rcasConst;
    lobe *= nz;

    float rcpL = rcp(max(4.0f * lobe + 1.0f, 1e-5f));
    float3 outRgb = saturate((lobe * (b + d + f + hCol) + e) * rcpL);
    return float4(outRgb, RcasLuma(outRgb));
}
