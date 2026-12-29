Texture2D<float4> mainTexture  : register(t0);
Texture2D<float>  depthTexture : register(t1);
SamplerState      mainSampler  : register(s0);

struct PSInput
{
    float4 pos  : SV_Position;
    float2 uv   : TEXCOORD0;
    float4 off0 : TEXCOORD1; // (uv.x - rcp.x, uv.y, uv.x, uv.y - rcp.y)
    float4 off1 : TEXCOORD2; // (uv.x + rcp.x, uv.y, uv.x, uv.y + rcp.y)
    float4 off2 : TEXCOORD3; // (uv.x - 2*rcp.x, uv.y, uv.x, uv.y - 2*rcp.y)
};

float4 FinishEdgeLocalContrast(PSInput input, float4 lTL, float2 delta, float2 edges)
{
    if (dot(edges, float2(1.0, 1.0)) < 0.5)
    {
        discard;
    }

    float2 uvBR = 0.5 * (input.uv + float2(input.off1.x, input.off1.w));
    float4 lBR  = mainTexture.GatherAlpha(mainSampler, uvBR);
    float2 dRB  = abs(lTL.yy - lBR.zx);
    float  maxD = max(max(delta.x, delta.y), max(dRB.x, dRB.y));

    float  lLL  = mainTexture.SampleLevel(mainSampler, input.off2.xy, 0.0).a;
    float  lTT  = mainTexture.SampleLevel(mainSampler, input.off2.zw, 0.0).a;
    float2 d2   = abs(lTL.xz - float2(lLL, lTT));
    maxD = max(maxD, max(d2.x, d2.y));

    return float4(edges * step(0.5 * maxD, delta), 0.0, 0.0);
}

float4 main_pred(PSInput input) : SV_Target
{
    float2 uvTL  = 0.5 * (input.uv + float2(input.off0.x, input.off0.w));
    float4 lTL   = mainTexture.GatherAlpha(mainSampler, uvTL);
    float2 delta = abs(lTL.yy - lTL.xz);

    // Neither axis can pass even the depth-predicated 0.12 threshold: skip depth read and discard immediately.
    if (max(delta.x, delta.y) < 0.12)
    {
        discard;
    }

    float2 thr = float2(0.20, 0.20);
    [branch]
    if ((delta.x >= 0.12 && delta.x < 0.20) || (delta.y >= 0.12 && delta.y < 0.20))
    {
        float4 zTL = depthTexture.GatherRed(mainSampler, uvTL);
        float2 dz  = abs(zTL.yy - zTL.xz);
        thr = (dz >= 0.01) ? float2(0.12, 0.12) : float2(0.20, 0.20);
    }

    float2 edges = step(thr, delta);
    return FinishEdgeLocalContrast(input, lTL, delta, edges);
}

float4 main_nopred(PSInput input) : SV_Target
{
    float2 uvTL  = 0.5 * (input.uv + float2(input.off0.x, input.off0.w));
    float4 lTL   = mainTexture.GatherAlpha(mainSampler, uvTL);
    float2 delta = abs(lTL.yy - lTL.xz);

    float2 edges = step(float2(0.10, 0.10), delta);
    return FinishEdgeLocalContrast(input, lTL, delta, edges);
}
