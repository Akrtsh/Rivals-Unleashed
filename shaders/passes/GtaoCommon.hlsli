#ifndef RU_GTAO_NO_MAIN_CB
cbuffer GtaoCB : register(b0) {
    float2 g_focalLen;
    float2 g_invFocalLen;
    float2 g_resolution;
    float2 g_invResolution;
    float4 g_viewAxisX;
    float4 g_viewAxisY;
    float4 g_viewAxisZ;
    float  g_effectRadius;
    float  g_maxScreenRadiusPx;
    float  g_thickness;
    float  g_thicknessDistScale;
    float  g_normalBias;
    float  g_powerExponent;
    float  g_multiBounceStrength;
    float  g_depthSharpness;
    uint2  g_fullResInt;
    uint2  g_aoResInt;
    uint   g_discardSky;
    uint   g_temporalActive;
    uint   g_temporalFrameIndex;
    uint   g_temporalReset;
};
#endif

float ClampDepth(float d) {
    return (d > 0.001 && d < 65000.0) ? d : 65000.0;
}
