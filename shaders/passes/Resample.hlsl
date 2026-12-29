Texture2D<float4> gSrcTex : register(t0);
Texture2D<float4> gLutTex : register(t1);
SamplerState      gLinearClamp : register(s0);

cbuffer ResampleParams : register(b0)
{
    float rcpSrcWidth;
    float rcpSrcHeight;
    float srcPerDstX;
    float srcPerDstY;
};

float3 SampleRow4(float4 ux, float uy, float4 wx)
{
    return gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy), 0).rgb * wx.x +
           gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy), 0).rgb * wx.y +
           gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy), 0).rgb * wx.z +
           gSrcTex.SampleLevel(gLinearClamp, float2(ux.w, uy), 0).rgb * wx.w;
}

float3 SampleRow3(float3 ux, float uy, float3 wx)
{
    return gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy), 0).rgb * wx.x +
           gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy), 0).rgb * wx.y +
           gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy), 0).rgb * wx.z;
}

void ComputeResampleBase(float2 pos, out float2 basePos, out int2 lutIdx)
{
    float2 c = pos * float2(srcPerDstX, srcPerDstY) - 0.5;
    basePos  = floor(c);
    lutIdx   = clamp((int2)floor((c - basePos) * 256.0 + 0.5), 0, 256);
}

float4 PS_Resample4x4(float4 pos : SV_Position) : SV_Target
{
    float2 b;
    int2   idx;
    ComputeResampleBase(pos.xy, b, idx);

    float4 ux = (b.x + gLutTex.Load(int3(idx.x, 0, 0)) + 0.5) * rcpSrcWidth;
    float4 wx = gLutTex.Load(int3(idx.x, 1, 0));
    float4 uy = (b.y + gLutTex.Load(int3(idx.y, 2, 0)) + 0.5) * rcpSrcHeight;
    float4 wy = gLutTex.Load(int3(idx.y, 3, 0));

    float3 acc = SampleRow4(ux, uy.x, wx) * wy.x +
                 SampleRow4(ux, uy.y, wx) * wy.y +
                 SampleRow4(ux, uy.z, wx) * wy.z +
                 SampleRow4(ux, uy.w, wx) * wy.w;
    return float4(saturate(acc), 1.0);
}

float4 PS_Resample3x3(float4 pos : SV_Position) : SV_Target
{
    float2 b;
    int2   idx;
    ComputeResampleBase(pos.xy, b, idx);

    float3 ux = (b.x + gLutTex.Load(int3(idx.x, 0, 0)).xyz + 0.5) * rcpSrcWidth;
    float3 wx = gLutTex.Load(int3(idx.x, 1, 0)).xyz;
    float3 uy = (b.y + gLutTex.Load(int3(idx.y, 2, 0)).xyz + 0.5) * rcpSrcHeight;
    float3 wy = gLutTex.Load(int3(idx.y, 3, 0)).xyz;

    float3 acc = SampleRow3(ux, uy.x, wx) * wy.x +
                 SampleRow3(ux, uy.y, wx) * wy.y +
                 SampleRow3(ux, uy.z, wx) * wy.z;
    return float4(saturate(acc), 1.0);
}
