cbuffer GtaoCB : register(b0) {
    float2 g_focalLen;
    float2 g_invFocalLen;
    float2 g_resolution;
    float2 g_invResolution;
    float2 g_aoResolution;
    float2 g_invAoResolution;
    float4 g_viewAxisX;
    float4 g_viewAxisY;
    float4 g_viewAxisZ;
    float  g_effectRadius;
    float  g_maxScreenRadiusPx;
    float  g_thickness;
    float  g_thicknessDistScale;
    float  g_normalBias;
    float  g_powerExponent;
    float  g_contrast;
    float  g_multiBounceStrength;
    float  g_mipBias;
    float  g_depthSharpness;
    uint2  g_fullResInt;
    uint2  g_aoResInt;
    float  g_maxThickness;
    uint   g_discardSky;
    uint   g_temporalActive;
    uint   g_temporalFrameIndex;
    uint   g_temporalReset;
    float  g_temporalPad;
};

Texture2D<float>  tAo  : register(t0);
Texture2D<float4> tGB1 : register(t1);

float3 MultiBounceAO(float vis, float3 albedo) {
    float3 a =  2.0404 * albedo - 0.3324;
    float3 b = -4.7951 * albedo + 0.6417;
    float3 c =  2.7552 * albedo + 0.6903;
    return saturate(max(vis, ((vis * a + b) * vis + c) * vis));
}

float4 PS_GtaoComposite(float4 pos : SV_Position) : SV_Target0 {
    int2 fp = int2(pos.xy);
    float rawVis = tAo.Load(int3(fp, 0));
    if (rawVis >= 1.0) {
        if (g_discardSky != 0u) {
            discard;
        }
        return float4(1.0, 1.0, 1.0, 1.0);
    }

    float3 aoRgb = rawVis.xxx;
    if (g_multiBounceStrength > 0.0) {
        float3 gb1 = tGB1.Load(int3(fp, 0)).rgb;
        float3 mb = MultiBounceAO(rawVis, gb1 * gb1);
        aoRgb = lerp(aoRgb, mb, g_multiBounceStrength);
    }
    aoRgb = pow(max(aoRgb, 1e-5), g_powerExponent);
    return float4(aoRgb, 1.0);
}
