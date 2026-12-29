#include "motion_vectors/StageBCommon.hlsli"

cbuffer CompositeCB : register(b1) {
    row_major float4x4 g_currCrWorld;
    row_major float4x4 g_prevCrWorld;
    row_major float4x4 g_chassisDelta;
    float4 g_deformScale;
    float4 g_deformOffset;
    float4 g_prevDeformScale;
    float4 g_prevDeformOffset;
    float4 g_windParamsCurr;
    float4 g_windParamsPrev;
    float4 g_animParamsCurr;
    float4 g_animParamsPrev;
    uint4  g_partVisLo;
    uint4  g_partVisHi;
    uint4  g_wheelMaskLo;
    uint4  g_wheelMaskHi;
#if HAS_PARTS
    float4 g_currPartMats[192 * 3];
    float4 g_prevPartMats[192 * 3];
#endif
};

#if HAS_DEFORM
Texture3D<float4> g_deformTex     : register(t0);
Texture3D<float4> g_prevDeformTex : register(t1);
SamplerState      g_deformSamp    : register(s0);
#endif

struct VSIn {
    float3 pos : POSITION;
#if HAS_DEFORM
    float3 deformDelta : TEXCOORD2;
#endif
#if HAS_PARTS
#if BONE_IDX_FLOAT
    float4 partIdx : BLENDINDICES0;
#else
    uint4  partIdx : BLENDINDICES0;
#endif
#endif
#if HAS_INSTANCED
    float4 instWorld0 : TEXCOORD3;
    float4 instWorld1 : TEXCOORD4;
    float4 instWorld2 : TEXCOORD5;
#endif
#if HAS_PROC_ANIM
    float3 normal : NORMAL0;
    float4 color0 : COLOR0;
#endif
};

bool TestBit192(uint idx, uint4 lo, uint2 hi) {
    uint wordIdx = idx >> 5u;
    uint bitIdx  = idx & 31u;
    uint word    = (wordIdx == 0u) ? lo.x :
                   (wordIdx == 1u) ? lo.y :
                   (wordIdx == 2u) ? lo.z :
                   (wordIdx == 3u) ? lo.w :
                   (wordIdx == 4u) ? hi.x : hi.y;
    return ((word >> bitIdx) & 1u) != 0u;
}

bool IsCompositePartVisible(uint partIdx) {
    if (g_partVisHi.z == 0u || partIdx >= 192u) {
        return true;
    }
    return TestBit192(partIdx, g_partVisLo, g_partVisHi.xy);
}

bool IsWheelPart(uint partIdx) {
    return (partIdx < 192u) && TestBit192(partIdx, g_wheelMaskLo, g_wheelMaskHi.xy);
}

VSOut VS_CompositeVelocity(VSIn input) {
#if HAS_PARTS
#if BONE_IDX_FLOAT
    uint partIndex = min((uint)(input.partIdx.x * g_deformOffset.w + 0.5f), 191u);
#else
    uint partIndex = min((uint)input.partIdx.x, 191u);
#endif
    if (g_wheelMaskHi.w == 0u && !IsCompositePartVisible(partIndex)) {
        VSOut hidden;
        hidden.svPos   = float4(0.0f, 0.0f, 0.0f, 0.0f);
        hidden.currUvW = float3(0.0f, 0.0f, 0.0f);
        hidden.prevUvW = float3(0.0f, 0.0f, 0.0f);
        hidden.clipZW  = float2(0.0f, 0.0f);
        return hidden;
    }
#endif

    float3 currLocal = input.pos;
    float3 prevLocal = input.pos;
#if HAS_DEFORM
    if (g_deformScale.w > 0.5f) {
        float3 currUvw = input.pos * g_deformScale.xyz + g_deformOffset.xyz;
        float  currW   = g_deformTex.SampleLevel(g_deformSamp, currUvw, 0.0f).x;
        currLocal = input.pos + input.deformDelta * currW;
    }
    if (g_prevDeformScale.w > 0.5f) {
        float3 prevUvw = input.pos * g_prevDeformScale.xyz + g_prevDeformOffset.xyz;
        float  prevW   = g_prevDeformTex.SampleLevel(g_deformSamp, prevUvw, 0.0f).x;
        prevLocal = input.pos + input.deformDelta * prevW;
    }
#endif
#if HAS_PROC_ANIM
    uint procMode = g_partVisHi.w;
    currLocal = EvalProcAnimLocal(procMode, currLocal, input.normal, input.color0.xyz, g_animParamsCurr, g_windParamsCurr);
    prevLocal = EvalProcAnimLocal(procMode, prevLocal, input.normal, input.color0.xyz, g_animParamsPrev, g_windParamsPrev);
#endif

    float3 currWorldRel;
    float3 prevWorldRel;
#if HAS_PARTS
    if (g_wheelMaskHi.w != 0u) {
        uint clampedPart = min(partIndex, min(g_wheelMaskHi.w - 1u, 191u));
        uint idx = clampedPart * 3u;
        currWorldRel = Transform3x4(currLocal, g_currPartMats[idx], g_currPartMats[idx + 1u], g_currPartMats[idx + 2u]);
        if (g_wheelMaskHi.z != 0u || IsWheelPart(clampedPart)) {
            prevWorldRel = mul(float4(currWorldRel, 1.0f), g_chassisDelta).xyz;
        } else {
            prevWorldRel = Transform3x4(prevLocal, g_prevPartMats[idx], g_prevPartMats[idx + 1u], g_prevPartMats[idx + 2u]);
        }
    } else
#endif
    {
#if HAS_INSTANCED
        float3 baseCurr = Transform3x4(currLocal, input.instWorld0, input.instWorld1, input.instWorld2);
        float3 basePrev = Transform3x4(prevLocal, input.instWorld0, input.instWorld1, input.instWorld2);
        currWorldRel = mul(float4(baseCurr, 1.0f), g_currCrWorld).xyz;
        prevWorldRel = (g_wheelMaskHi.z != 0u)
            ? mul(float4(currWorldRel, 1.0f), g_chassisDelta).xyz
            : mul(float4(basePrev, 1.0f), g_prevCrWorld).xyz;
#else
        currWorldRel = mul(float4(currLocal, 1.0f), g_currCrWorld).xyz;
        prevWorldRel = (g_wheelMaskHi.z != 0u)
            ? mul(float4(currWorldRel, 1.0f), g_chassisDelta).xyz
            : mul(float4(prevLocal, 1.0f), g_prevCrWorld).xyz;
#endif
    }

#if HAS_PROC_ANIM
    if (g_partVisHi.w == 3u) {
        float3 currWorldN = mul(input.normal, (float3x3)g_currCrWorld);
        float3 prevWorldN = mul(input.normal, (float3x3)g_prevCrWorld);
        currWorldRel += EvalProcWiggleWorldDelta(currWorldRel + g_viewCurrCamPos.xyz, currWorldN, input.color0.xyz, g_animParamsCurr);
        prevWorldRel += EvalProcWiggleWorldDelta(prevWorldRel + g_viewPrevCamPos.xyz, prevWorldN, input.color0.xyz, g_animParamsPrev);
    }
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
