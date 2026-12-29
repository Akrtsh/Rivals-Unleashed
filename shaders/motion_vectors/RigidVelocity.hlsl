#include "motion_vectors/StageBCommon.hlsli"

cbuffer RigidCB : register(b1) {
    row_major float4x4 g_currCrWorld;
    row_major float4x4 g_prevCrWorld;
    float4 g_windParamsCurr;
    float4 g_windParamsPrev;
    float4 g_animParamsCurr;
    float4 g_animParamsPrev;
    uint   g_procAnimMode;
    uint3  g_pad;
};

struct VSIn {
    float3 pos : POSITION;
#if HAS_INSTANCED
    float4 instWorld0 : TEXCOORD1;
    float4 instWorld1 : TEXCOORD2;
    float4 instWorld2 : TEXCOORD3;
#endif
#if HAS_PROC_ANIM
    float3 normal : NORMAL0;
    float4 color0 : COLOR0;
#endif
};

VSOut VS_RigidVelocity(VSIn input) {
    float3 currLocal = input.pos;
    float3 prevLocal = input.pos;
#if HAS_PROC_ANIM
    currLocal = EvalProcAnimLocal(g_procAnimMode, input.pos, input.normal, input.color0.xyz, g_animParamsCurr, g_windParamsCurr);
    prevLocal = EvalProcAnimLocal(g_procAnimMode, input.pos, input.normal, input.color0.xyz, g_animParamsPrev, g_windParamsPrev);
#endif

    float3 currWorldRel;
    float3 prevWorldRel;
#if HAS_INSTANCED
    float3 currW = Transform3x4(currLocal, input.instWorld0, input.instWorld1, input.instWorld2);
    float3 prevW = Transform3x4(prevLocal, input.instWorld0, input.instWorld1, input.instWorld2);
    currWorldRel = currW - g_viewCurrCamPos.xyz;
    prevWorldRel = prevW - g_viewPrevCamPos.xyz;
#if HAS_PROC_ANIM
    if (g_procAnimMode == 3u) {
        float3 instN = float3(dot(input.normal, input.instWorld0.xyz), dot(input.normal, input.instWorld1.xyz), dot(input.normal, input.instWorld2.xyz));
        currWorldRel += EvalProcWiggleWorldDelta(currW, instN, input.color0.xyz, g_animParamsCurr);
        prevWorldRel += EvalProcWiggleWorldDelta(prevW, instN, input.color0.xyz, g_animParamsPrev);
    }
#endif
#else
    currWorldRel = mul(float4(currLocal, 1.0f), g_currCrWorld).xyz;
    prevWorldRel = mul(float4(prevLocal, 1.0f), g_prevCrWorld).xyz;
#if HAS_PROC_ANIM
    if (g_procAnimMode == 3u) {
        float3 currWorldN = mul(input.normal, (float3x3)g_currCrWorld);
        float3 prevWorldN = mul(input.normal, (float3x3)g_prevCrWorld);
        currWorldRel += EvalProcWiggleWorldDelta(currWorldRel + g_viewCurrCamPos.xyz, currWorldN, input.color0.xyz, g_animParamsCurr);
        prevWorldRel += EvalProcWiggleWorldDelta(prevWorldRel + g_viewPrevCamPos.xyz, prevWorldN, input.color0.xyz, g_animParamsPrev);
    }
#endif
#endif
    precise float3 gbWorldPos = currWorldRel + g_viewCurrCamPos.xyz;
    precise float3 gbCrPos    = gbWorldPos - g_viewCurrCamPos.xyz;
    VSOut o;
    o.svPos    = mul(float4(gbCrPos, 1.0f), g_currCrViewProjJit);
    o.currUvW = mul(float4(currWorldRel, 1.0f), g_currCrViewProjUnjit).xyz;
    o.prevUvW = mul(float4(prevWorldRel, 1.0f), g_prevCrViewProjUnjit).xyz;
    o.clipZW   = o.svPos.zw;
    return o;
}
