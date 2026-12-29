cbuffer ViewCB : register(b0) {
    column_major float4x4 g_currCrViewProjJit;
    row_major    float4x4 g_currCrViewProjUnjit;
    row_major    float4x4 g_prevCrViewProjUnjit;
    float4                g_viewCurrCamPos;
    float4                g_viewPrevCamPos;
};

struct VSOut {
    float4 svPos   : SV_Position;
    float3 currUvW : TEXCOORD0;
    float3 prevUvW : TEXCOORD1;
    float2 clipZW  : TEXCOORD2;
};

float3 Transform3x4(float3 p, float4 r0, float4 r1, float4 r2) {
    float4 v = float4(p, 1.0f);
    return float3(dot(v, r0), dot(v, r1), dot(v, r2));
}

#if HAS_PROC_ANIM
float3 EvalProcBending(float3 localPos, float3 normal, float3 color0, float4 animP, float4 windDirT) {
    float  windLen    = length(windDirT.xyz);
    float  bendWeight = saturate(windLen * 0.1f + color0.z);
    float  bendFactor = (bendWeight + animP.x) * windLen * animP.w;
    float  t          = (windLen + localPos.y) * bendFactor + 1.0f;
    t = t * t;
    t = t * t - t;

    float3 bentPos  = float3(windDirT.x * t + localPos.x, localPos.y, windDirT.z * t + localPos.z);
    float  origLen  = length(localPos);
    float3 baseBent = (dot(bentPos, bentPos) > 1e-12f) ? (normalize(bentPos) * origLen) : localPos;

    float  leafZ    = color0.y * 2.0f - 1.0f;
    float  posSum   = dot(localPos, float3(1.0f, 1.0f, 1.0f));
    float  dotBase  = dot(baseBent, (leafZ + posSum).xxx);
    float4 wavesIn  = float4(dotBase, dotBase, posSum, posSum) + windDirT.w;

    float4 waves    = frac(wavesIn * float4(1.975f, 0.793f, 0.375f, 0.193f)) * 2.0f - 1.0f;
    float  freqT    = (windLen * animP.y) * 0.25f;
    float4 tri      = frac(waves * freqT + 0.5f) * 2.0f - 1.0f;
    float4 a        = abs(tri);
    float4 ss       = a * a * (3.0f - 2.0f * a);

    float3 waveSum     = ss.yyw + ss.xxz;
    float3 detailScale = float3(normal.x * animP.w, normal.z * animP.w, (windLen * (color0.z * animP.z)) * 0.5f);
    float3 detailOff   = waveSum * detailScale;

    float3 combined = baseBent + (color0.x + color0.y) * detailOff;
    float  maskSum  = color0.x + color0.y + color0.z;
    return localPos + maskSum * (combined - localPos);
}

float3 EvalProcWindCloth(float3 localPos, float3 color0, float4 animP, float4 windDirT) {
    float  d   = dot(localPos, float3(0.5f, 0.5f, 0.5f));
    float4 w   = animP.xxyy * 0.5f + d;
    w = frac(w * float4(0.775f, 0.393f, 0.775f, 0.493f)) * 2.0f - 1.0f;
    w = frac(w * 2.0f + 0.5f) * 2.0f - 1.0f;
    float4 a   = abs(w);
    float4 ss  = a * a * (3.0f - 2.0f * a);
    float3 off = (ss.yww + ss.xzz) * windDirT.xyz * animP.z * 4.0f;
    return localPos + off * color0.x;
}

float3 EvalProcAnimLocal(uint mode, float3 localPos, float3 normal, float3 color0, float4 animP, float4 windDirT) {
    if (mode == 1u) {
        return EvalProcBending(localPos, normal, color0, animP, windDirT);
    }
    if (mode == 2u) {
        return EvalProcWindCloth(localPos, color0, animP, windDirT);
    }
    return localPos;
}

float3 EvalProcWiggleWorldDelta(float3 worldAbsPos, float3 worldNormal, float3 color0, float4 animP) {
    float  x   = dot(worldAbsPos, float3(1.5f, 1.5f, 1.5f)) + color0.y;
    float4 w   = animP.xyxy * 0.8f + x;
    w = frac(w * float4(0.775f, 0.775f, 0.393f, 0.493f));
    w = frac(w * 2.0f - 0.5f) * 2.0f - 1.0f;
    float4 a   = abs(w);
    float4 ss  = a * a * (3.0f - 2.0f * a);
    float4 r   = ss * animP.zzww;
    float3 s   = r.zww + r.xyy;
    float3 nXZ = float3(worldNormal.x, 0.0f, worldNormal.z);
    return (s * nXZ) * color0.x;
}
#endif
