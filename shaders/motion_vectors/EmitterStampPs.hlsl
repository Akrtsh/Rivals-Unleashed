Texture2D<float> g_sceneDepth : register(t0);
#if HALF_RES
SamplerState     g_linClamp   : register(s0);

cbuffer ReactiveCB : register(b0) {
    float2 g_rcpFullFrame;
    float  g_diffGain;
    float  g_diffThreshold;
    float  g_maxClamp;
    uint   g_isHalfRes;
    float2 g_rPad;
};
#endif

struct PSIn {
    float4 svPos  : SV_Position;
    float2 clipZW : TEXCOORD0;
};

float PS_EmitterReactiveStamp(PSIn input) : SV_Target0 {
    float zUnb = (abs(input.clipZW.y) > 1e-6f) ? (input.clipZW.x / input.clipZW.y) : 2.0f;
    float dz   = abs(ddx(zUnb)) + abs(ddy(zUnb));
#if HALF_RES
    float2 uv = (floor(input.svPos.xy) * 2.0f + 1.0f) * g_rcpFullFrame;
    float4 z4 = g_sceneDepth.GatherRed(g_linClamp, uv);
    float tol = clamp(max(4.0e-6f, dz), 4.0e-6f, 3.0e-4f);
    bool4 hit = (asuint(z4) < 0x3F7FFFEFu) && (abs(zUnb.xxxx - z4) <= tol.xxxx);
    if (!any(hit)) {
        discard;
    }
#else
    float zBuf = g_sceneDepth.Load(int3(int2(input.svPos.xy), 0));
    if (asuint(zBuf) >= 0x3F7FFFEFu) {
        discard;
    }
    float tol = clamp(max(4.0e-6f, 1.5f * dz), 4.0e-6f, 1.5e-4f);
    if (abs(zUnb - zBuf) > tol) {
        discard;
    }
#endif
    return 1.0f;
}
