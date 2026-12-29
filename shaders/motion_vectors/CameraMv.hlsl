Texture2D<float> g_depthTex : register(t0);

cbuffer CamMvCB : register(b0) {
    float4 g_reprojX;
    float4 g_reprojY;
    float4 g_reprojZ;
    float4 g_reprojW;
    float4 g_reprojSkyX;
    float4 g_reprojSkyY;
    float4 g_reprojSkyZ;
    float4 g_reprojSkyW;
    float2 g_rcpFrame;
    float2 g_pad;
};

struct CamMvVsOut {
    float4 svPos    : SV_Position;
    float2 uv       : TEXCOORD0;
    float3 geomBase : TEXCOORD1;
    float3 skyBase  : TEXCOORD2;
};

CamMvVsOut VS_CameraMotionVectors(uint vid : SV_VertexID) {
    float2 uv = float2((vid << 1u) & 2u, vid & 2u);
    CamMvVsOut o;
    o.svPos    = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    o.uv       = uv;
    o.geomBase = uv.x * g_reprojX.xyz + uv.y * g_reprojY.xyz + g_reprojW.xyz;
    o.skyBase  = uv.x * g_reprojSkyX.xyz + uv.y * g_reprojSkyY.xyz + g_reprojSkyW.xyz;
    return o;
}

float2 PS_CameraMotionVectors(CamMvVsOut input) : SV_Target0 {
    float d = g_depthTex.Load(int3(int2(input.svPos.xy), 0));
    if (!isfinite(d)) {
        return float2(0.0f, 0.0f);
    }
    bool isSky = asuint(d) >= 0x3F7FFFEFu;
    float3 base = isSky ? input.skyBase : input.geomBase;
    float3 zTerm = isSky ? g_reprojSkyZ.xyz : g_reprojZ.xyz;
    float3 p = mad(d, zTerm, base);
    if (abs(p.z) < 1e-7f) {
        return float2(0.0f, 0.0f);
    }
    float2 prevUv = p.xy * rcp(p.z);
    float2 mv = prevUv - input.uv;
    return all(isfinite(mv)) ? clamp(mv, -8.0f, 8.0f) : float2(0.0f, 0.0f);
}
