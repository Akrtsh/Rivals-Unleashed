cbuffer FrostbiteGlobals : register(b0) {
    float3 g_cameraPos;
    float  _pad0;
    float2 g_invScreenSize;
    float2 _pad1;
    row_major float4x4 g_invViewProjMatrix;
    row_major float4x4 g_viewToShadowMatrix;
    float4 g_shadowmapHalfSizeAndInvHalfSize;
    float4 g_shadowmapPoissonScale;
    float4 g_shadowmapNoiseTilingFactor;
    float3 g_shadowBoxSize;
    float  _pad2;
    float3 g_shadowBoxHalfSize;
    float  _pad3;
    float3 g_shadowFadeOffset;
    float  g_shadowFadeSlope;
    float3 g_lightDir;
    float  _pad4;
    row_major float4x4 g_shadowmapTransform;
    uint4  g_shadowmapDimensions;
};

Texture2D<float> g_shadowmapTexture : register(t0);
#if RU_HAS_TRANS_SLOT
Texture2D<float4> g_transShadowmapTexture : register(t1);
Texture2D<float>  g_depthTexture          : register(t2);
SamplerState      g_transShadowmapSampler : register(s1);
#else
Texture2D<float>  g_depthTexture          : register(t1);
#endif
SamplerComparisonState g_shadowmapSampler : register(s0);

float4 PS_StockTentFast(float4 svPos : SV_Position) : SV_Target0 {
    int2   px   = int2(svPos.xy);
    float  z    = g_depthTexture.Load(int3(px, 0)).r;
    float2 uv   = svPos.xy * g_invScreenSize;
    float4 clip = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), z, 1.0);
    float4 rw4  = mul(g_invViewProjMatrix, clip);
    float3 rw   = rw4.xyz * rcp(rw4.w);
    float3 sp   = mul(g_shadowmapTransform, float4(rw, 1.0)).xyz;

    float3 dist  = abs(sp * g_shadowBoxSize + g_shadowBoxHalfSize);
    float3 fade  = saturate(dist * g_shadowFadeSlope + g_shadowFadeOffset);
    float  alpha = min(fade.z, min(fade.x, fade.y));
    if (alpha <= 0.0) {
        discard;
    }

    float  res    = max((float)g_shadowmapDimensions.x, 1.0);
    float  invRes = rcp(res);
    float2 tc     = sp.xy * res + 0.5;
    float2 base   = floor(tc);
    float2 f      = tc - base;
    float2 uv0    = base * invRes;

    float4 g00 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2(-2, -2));
    float4 g10 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 0, -2));
    float4 g20 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 2, -2));
    float4 g01 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2(-2,  0));
    float4 g11 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 0,  0));
    float4 g21 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 2,  0));
    float4 g02 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2(-2,  2));
    float4 g12 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 0,  2));
    float4 g22 = g_shadowmapTexture.GatherCmp(g_shadowmapSampler, uv0, sp.z, int2( 2,  2));

    float s[6][6];
    s[0][0]=g00.w; s[1][0]=g00.z; s[2][0]=g10.w; s[3][0]=g10.z; s[4][0]=g20.w; s[5][0]=g20.z;
    s[0][1]=g00.x; s[1][1]=g00.y; s[2][1]=g10.x; s[3][1]=g10.y; s[4][1]=g20.x; s[5][1]=g20.y;
    s[0][2]=g01.w; s[1][2]=g01.z; s[2][2]=g11.w; s[3][2]=g11.z; s[4][2]=g21.w; s[5][2]=g21.z;
    s[0][3]=g01.x; s[1][3]=g01.y; s[2][3]=g11.x; s[3][3]=g11.y; s[4][3]=g21.x; s[5][3]=g21.y;
    s[0][4]=g02.w; s[1][4]=g02.z; s[2][4]=g12.w; s[3][4]=g12.z; s[4][4]=g22.w; s[5][4]=g22.z;
    s[0][5]=g02.x; s[1][5]=g02.y; s[2][5]=g12.x; s[3][5]=g12.y; s[4][5]=g22.x; s[5][5]=g22.y;

    static const float W5[5][5] = {
        {1, 2, 2, 2, 1},
        {2, 3, 4, 3, 2},
        {2, 4, 5, 4, 2},
        {2, 3, 4, 3, 2},
        {1, 2, 2, 2, 1}
    };

    float sum = 0.0;
    [unroll] for (int r = 0; r < 5; ++r) {
        [unroll] for (int c = 0; c < 5; ++c) {
            float b0 = lerp(s[c][r],   s[c+1][r],   f.x);
            float b1 = lerp(s[c][r+1], s[c+1][r+1], f.x);
            sum += lerp(b0, b1, f.y) * W5[r][c];
        }
    }

    float vis = sum * (1.0 / 61.0);
#if RU_HAS_TRANS_SLOT
    float transA = g_transShadowmapTexture.SampleLevel(g_transShadowmapSampler, sp.xy, 0.0).a;
    vis *= (1.0 - transA);
#endif
    return float4(vis, vis, vis, alpha);
}
