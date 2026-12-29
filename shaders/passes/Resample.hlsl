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

float4 PS_Resample4x4(float4 pos : SV_Position) : SV_Target
{
    float cx = pos.x * srcPerDstX - 0.5;
    float cy = pos.y * srcPerDstY - 0.5;
    float bx = floor(cx);
    float by = floor(cy);

    int ix = clamp((int)floor((cx - bx) * 256.0 + 0.5), 0, 256);
    int iy = clamp((int)floor((cy - by) * 256.0 + 0.5), 0, 256);

    float4 ox = gLutTex.Load(int3(ix, 0, 0));
    float4 wx = gLutTex.Load(int3(ix, 1, 0));
    float4 oy = gLutTex.Load(int3(iy, 2, 0));
    float4 wy = gLutTex.Load(int3(iy, 3, 0));

    float4 ux = (bx + ox + 0.5) * rcpSrcWidth;
    float4 uy = (by + oy + 0.5) * rcpSrcHeight;

    float3 row0 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.x), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.x), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.x), 0).rgb * wx.z +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.w, uy.x), 0).rgb * wx.w;

    float3 row1 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.y), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.y), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.y), 0).rgb * wx.z +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.w, uy.y), 0).rgb * wx.w;

    float3 row2 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.z), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.z), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.z), 0).rgb * wx.z +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.w, uy.z), 0).rgb * wx.w;

    float3 row3 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.w), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.w), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.w), 0).rgb * wx.z +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.w, uy.w), 0).rgb * wx.w;

    float3 acc = row0 * wy.x + row1 * wy.y + row2 * wy.z + row3 * wy.w;
    return float4(saturate(acc), 1.0);
}

float4 PS_Resample3x3(float4 pos : SV_Position) : SV_Target
{
    float cx = pos.x * srcPerDstX - 0.5;
    float cy = pos.y * srcPerDstY - 0.5;
    float bx = floor(cx);
    float by = floor(cy);

    int ix = clamp((int)floor((cx - bx) * 256.0 + 0.5), 0, 256);
    int iy = clamp((int)floor((cy - by) * 256.0 + 0.5), 0, 256);

    float3 ox = gLutTex.Load(int3(ix, 0, 0)).xyz;
    float3 wx = gLutTex.Load(int3(ix, 1, 0)).xyz;
    float3 oy = gLutTex.Load(int3(iy, 2, 0)).xyz;
    float3 wy = gLutTex.Load(int3(iy, 3, 0)).xyz;

    float3 ux = (bx + ox + 0.5) * rcpSrcWidth;
    float3 uy = (by + oy + 0.5) * rcpSrcHeight;

    float3 row0 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.x), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.x), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.x), 0).rgb * wx.z;

    float3 row1 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.y), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.y), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.y), 0).rgb * wx.z;

    float3 row2 =
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.x, uy.z), 0).rgb * wx.x +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.y, uy.z), 0).rgb * wx.y +
        gSrcTex.SampleLevel(gLinearClamp, float2(ux.z, uy.z), 0).rgb * wx.z;

    float3 acc = row0 * wy.x + row1 * wy.y + row2 * wy.z;
    return float4(saturate(acc), 1.0);
}
