#include "motion_vectors/StageBCommon.hlsli"

#if EMITTER_MODE != 0
cbuffer EmitterWorldCB : register(b1) {
    row_major float4x4 g_currCrWorld;
};
#endif

struct VSIn {
#if EMITTER_MODE == 0
    float4 pos        : POSITION;
    float4 quadParams : TEXCOORD0;
#else
    float3 pos        : POSITION;
#if EMITTER_MODE == 1
    float4 instWorld0 : TEXCOORD1;
    float4 instWorld1 : TEXCOORD2;
    float4 instWorld2 : TEXCOORD3;
#endif
#endif
};

struct EmitterVSOut {
    float4 svPos  : SV_Position;
    float2 clipZW : TEXCOORD0;
};

EmitterVSOut VS_EmitterReactiveStamp(VSIn input) {
#if EMITTER_MODE == 0
    if (input.quadParams.x == 0.0f) {
        EmitterVSOut dead;
        dead.svPos  = float4(0.0f, 0.0f, 0.0f, 0.0f);
        dead.clipZW = float2(0.0f, 0.0f);
        return dead;
    }
    precise float3 crPos = input.pos.xyz - g_viewCurrCamPos.xyz;
#elif EMITTER_MODE == 1
    float3 instW = Transform3x4(input.pos, input.instWorld0, input.instWorld1, input.instWorld2);
    precise float3 crPos = mul(float4(instW, 1.0f), g_currCrWorld).xyz;
#else
    precise float3 crPos = mul(float4(input.pos, 1.0f), g_currCrWorld).xyz;
#endif
    EmitterVSOut o;
    o.svPos  = mul(float4(crPos, 1.0f), g_currCrViewProjJit);
    o.clipZW = o.svPos.zw;
    return o;
}
