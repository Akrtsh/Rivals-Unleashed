#include "motion_vectors/StageBCommon.hlsli"

cbuffer SkinnedCB : register(b1) {
    row_major float4x4 g_currCrWorld;
    row_major float4x4 g_prevCrWorld;
    float4 g_windParamsCurr;
    float4 g_windParamsPrev;
    float4 g_animParamsCurr;
    float4 g_animParamsPrev;
    float4 g_currSvCamPos;
    float4 g_prevSvCamPos;
    uint   g_boneCount;
    float  g_boneIdxScale;
    uint   g_procAnimMode;
    uint   g_pad;
#if HAS_BONES
    float4 g_currBoneMats[256 * 3];
    float4 g_prevBoneMats[256 * 3];
#endif
};

struct VSIn {
    float3 pos : POSITION;
#if HAS_BONES
#if BONE_IDX_FLOAT
    float4 boneIdx0 : BLENDINDICES0;
#else
    uint4  boneIdx0 : BLENDINDICES0;
#endif
#if !SINGLE_BONE
    float4 boneWeight0 : BLENDWEIGHT0;
#endif
#if HAS_BONES8
#if BONE_IDX_FLOAT
    float4 boneIdx1 : BLENDINDICES1;
#else
    uint4  boneIdx1 : BLENDINDICES1;
#endif
    float4 boneWeight1 : BLENDWEIGHT1;
#endif
#endif
#if HAS_PROC_ANIM
    float3 normal : NORMAL0;
    float4 color0 : COLOR0;
#endif
};

VSOut VS_SkinnedVelocity(VSIn input) {
    float3 currLocal = input.pos;
    float3 prevLocal = input.pos;

#if HAS_PROC_ANIM
    currLocal = EvalProcAnimLocal(g_procAnimMode, input.pos, input.normal, input.color0.xyz, g_animParamsCurr, g_windParamsCurr);
    prevLocal = EvalProcAnimLocal(g_procAnimMode, input.pos, input.normal, input.color0.xyz, g_animParamsPrev, g_windParamsPrev);
#endif

    float3 currWorldRel = float3(0.0f, 0.0f, 0.0f);
    float3 prevWorldRel = float3(0.0f, 0.0f, 0.0f);
    bool   usedBones    = false;

#if HAS_BONES
    if (g_boneCount > 0u) {
        uint maxBoneIdx = g_boneCount - 1u;
#if SINGLE_BONE
#if BONE_IDX_FLOAT
        uint idx0 = min((uint)(input.boneIdx0.x * g_boneIdxScale + 0.5f), maxBoneIdx) * 3u;
#else
        uint idx0 = min((uint)input.boneIdx0.x, maxBoneIdx) * 3u;
#endif
        precise float3 currOrig = Transform3x4(currLocal, g_currBoneMats[idx0], g_currBoneMats[idx0 + 1u], g_currBoneMats[idx0 + 2u]);
        precise float3 prevOrig = Transform3x4(prevLocal, g_prevBoneMats[idx0], g_prevBoneMats[idx0 + 1u], g_prevBoneMats[idx0 + 2u]);
        precise float3 currCr   = currOrig - g_currSvCamPos.xyz;
        currWorldRel = currCr;
        prevWorldRel = prevOrig - g_prevSvCamPos.xyz;
        usedBones    = true;
#else
        // Match the native G-Buffer skinned vertex shader order (z, w, y, x) with mad()
        // accumulation and subtract the offset camera position afterward so bone matrices
        // stay in origin-relative space without world-space FP32 quantization.
        float wSum = dot(input.boneWeight0, float4(1.0f, 1.0f, 1.0f, 1.0f));
#if BONE_IDX_FLOAT
        uint4 bIdx0 = min((uint4)(input.boneIdx0.zwyx * g_boneIdxScale + 0.5f), maxBoneIdx.xxxx) * 3u;
#else
        uint4 bIdx0 = min((uint4)input.boneIdx0.zwyx, maxBoneIdx.xxxx) * 3u;
#endif
        float3 currOrig = input.boneWeight0.z * Transform3x4(currLocal, g_currBoneMats[bIdx0.x], g_currBoneMats[bIdx0.x + 1u], g_currBoneMats[bIdx0.x + 2u]);
        currOrig = mad(input.boneWeight0.w, Transform3x4(currLocal, g_currBoneMats[bIdx0.y], g_currBoneMats[bIdx0.y + 1u], g_currBoneMats[bIdx0.y + 2u]), currOrig);
        currOrig = mad(input.boneWeight0.y, Transform3x4(currLocal, g_currBoneMats[bIdx0.z], g_currBoneMats[bIdx0.z + 1u], g_currBoneMats[bIdx0.z + 2u]), currOrig);
        currOrig = mad(input.boneWeight0.x, Transform3x4(currLocal, g_currBoneMats[bIdx0.w], g_currBoneMats[bIdx0.w + 1u], g_currBoneMats[bIdx0.w + 2u]), currOrig);

        float3 prevOrig = input.boneWeight0.z * Transform3x4(prevLocal, g_prevBoneMats[bIdx0.x], g_prevBoneMats[bIdx0.x + 1u], g_prevBoneMats[bIdx0.x + 2u]);
        prevOrig = mad(input.boneWeight0.w, Transform3x4(prevLocal, g_prevBoneMats[bIdx0.y], g_prevBoneMats[bIdx0.y + 1u], g_prevBoneMats[bIdx0.y + 2u]), prevOrig);
        prevOrig = mad(input.boneWeight0.y, Transform3x4(prevLocal, g_prevBoneMats[bIdx0.z], g_prevBoneMats[bIdx0.z + 1u], g_prevBoneMats[bIdx0.z + 2u]), prevOrig);
        prevOrig = mad(input.boneWeight0.x, Transform3x4(prevLocal, g_prevBoneMats[bIdx0.w], g_prevBoneMats[bIdx0.w + 1u], g_prevBoneMats[bIdx0.w + 2u]), prevOrig);
#if HAS_BONES8
        wSum += dot(input.boneWeight1, float4(1.0f, 1.0f, 1.0f, 1.0f));
#if BONE_IDX_FLOAT
        uint4 bIdx1 = min((uint4)(input.boneIdx1.zwyx * g_boneIdxScale + 0.5f), maxBoneIdx.xxxx) * 3u;
#else
        uint4 bIdx1 = min((uint4)input.boneIdx1.zwyx, maxBoneIdx.xxxx) * 3u;
#endif
        currOrig = mad(input.boneWeight1.z, Transform3x4(currLocal, g_currBoneMats[bIdx1.x], g_currBoneMats[bIdx1.x + 1u], g_currBoneMats[bIdx1.x + 2u]), currOrig);
        currOrig = mad(input.boneWeight1.w, Transform3x4(currLocal, g_currBoneMats[bIdx1.y], g_currBoneMats[bIdx1.y + 1u], g_currBoneMats[bIdx1.y + 2u]), currOrig);
        currOrig = mad(input.boneWeight1.y, Transform3x4(currLocal, g_currBoneMats[bIdx1.z], g_currBoneMats[bIdx1.z + 1u], g_currBoneMats[bIdx1.z + 2u]), currOrig);
        currOrig = mad(input.boneWeight1.x, Transform3x4(currLocal, g_currBoneMats[bIdx1.w], g_currBoneMats[bIdx1.w + 1u], g_currBoneMats[bIdx1.w + 2u]), currOrig);

        prevOrig = mad(input.boneWeight1.z, Transform3x4(prevLocal, g_prevBoneMats[bIdx1.x], g_prevBoneMats[bIdx1.x + 1u], g_prevBoneMats[bIdx1.x + 2u]), prevOrig);
        prevOrig = mad(input.boneWeight1.w, Transform3x4(prevLocal, g_prevBoneMats[bIdx1.y], g_prevBoneMats[bIdx1.y + 1u], g_prevBoneMats[bIdx1.y + 2u]), prevOrig);
        prevOrig = mad(input.boneWeight1.y, Transform3x4(prevLocal, g_prevBoneMats[bIdx1.z], g_prevBoneMats[bIdx1.z + 1u], g_prevBoneMats[bIdx1.z + 2u]), prevOrig);
        prevOrig = mad(input.boneWeight1.x, Transform3x4(prevLocal, g_prevBoneMats[bIdx1.w], g_prevBoneMats[bIdx1.w + 1u], g_prevBoneMats[bIdx1.w + 2u]), prevOrig);
#endif
        if (wSum >= 1e-4f) {
            precise float3 currCr = currOrig - g_currSvCamPos.xyz;
            currWorldRel = currCr;
            prevWorldRel = prevOrig - g_prevSvCamPos.xyz;
            usedBones    = true;
        } else {
            currWorldRel = mul(float4(currLocal, 1.0f), g_currCrWorld).xyz;
            prevWorldRel = mul(float4(prevLocal, 1.0f), g_prevCrWorld).xyz;
        }
#endif
    } else
#endif
    {
        currWorldRel = mul(float4(currLocal, 1.0f), g_currCrWorld).xyz;
        prevWorldRel = mul(float4(prevLocal, 1.0f), g_prevCrWorld).xyz;
    }

#if HAS_PROC_ANIM
    if (g_procAnimMode == 3u) {
        float3 currWorldN = mul(input.normal, (float3x3)g_currCrWorld);
        float3 prevWorldN = mul(input.normal, (float3x3)g_prevCrWorld);
        currWorldRel += EvalProcWiggleWorldDelta(currWorldRel + g_viewCurrCamPos.xyz, currWorldN, input.color0.xyz, g_animParamsCurr);
        prevWorldRel += EvalProcWiggleWorldDelta(prevWorldRel + g_viewPrevCamPos.xyz, prevWorldN, input.color0.xyz, g_animParamsPrev);
    }
#endif

    precise float3 gbCrPos;
    if (usedBones) {
        gbCrPos = currWorldRel;
    } else {
        precise float3 gbWorldPos = currWorldRel + g_viewCurrCamPos.xyz;
        gbCrPos = gbWorldPos - g_viewCurrCamPos.xyz;
    }
    VSOut o;
    o.svPos    = mul(float4(gbCrPos, 1.0f), g_currCrViewProjJit);
    o.currUvW = mul(float4(currWorldRel, 1.0f), g_currCrViewProjUnjit).xyz;
    o.prevUvW = mul(float4(prevWorldRel, 1.0f), g_prevCrViewProjUnjit).xyz;
    o.clipZW   = o.svPos.zw;
    return o;
}
