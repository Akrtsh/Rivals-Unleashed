struct PointLight {
    float3 pos;
    float  threshold;
    float3 color;
    float  invSqrRadius;
    float3 subColor;
    float  attenuationOffset;
    float4 sideVector;
    float  specularScale;
    float  lineHalfWidth;
    float2 pad;
    float  translucencyAmbient;
    float  translucencyPower;
    float  translucencyScale;
    float  translucencyDistortion;
};

cbuffer cb0 : register(b0) {
    float4 invVP0;
    float4 invVP1;
    float4 invVP2;
    float4 invVP3;
    float3 cameraPos;
    float  _padCam;
    float4 frustumPlanes[6];
    uint2  resolution;
    float2 invResolution;
    uint2  HTileResolution;
    float  subRolloff;
    float  msaaThreshold;
    uint   pointLightCount;
    uint   mode;
    uint   maxOverdrawCount;
    uint   _padEnd;
};

Texture2D<float4>              g_gbufferTexture0    : register(t0);
Texture2D<float4>              g_gbufferTexture1    : register(t1);
Texture2D<float4>              g_gbufferTexture2    : register(t2);
Texture2D<float4>              g_depthTexture       : register(t3);
StructuredBuffer<PointLight>   pointLights          : register(t6);
Texture2D<float4>              g_DepthMinMaxTexture : register(t8);

RWTexture2D<float4>            outputTexture0       : register(u0);
#if TWO_UAV
RWTexture2D<float4>            outputTexture1       : register(u1);
#endif

groupshared float3 g_planeN[4];
groupshared float3 g_viewFwd;
groupshared uint   g_minDepthUint;
groupshared uint   g_maxDepthUint;
groupshared uint   g_tileDepthMask;
groupshared uint   g_tileLightCount;
groupshared uint   g_tileLightIndices[512];

float3 UnprojectClip(float2 ndc, float depth) {
    float4 clip = float4(ndc.x, ndc.y, depth, 1.0f);
    float4 relH = float4(
        dot(clip, invVP0),
        dot(clip, invVP1),
        dot(clip, invVP2),
        dot(clip, invVP3));
    return relH.xyz / relH.w;
}

float3 OrientNormal(float3 n, float3 center) {
    float lenSq = dot(n, n);
    float3 unitN = n * rsqrt(max(lenSq, 1e-20f));
    return (dot(unitN, center) < 0.0f) ? -unitN : unitN;
}

[numthreads(16, 16, 1)]
void CS_DeferredPointLight(
    uint3 gid        : SV_GroupID,
    uint3 gtid       : SV_GroupThreadID,
    uint  groupIndex : SV_GroupIndex)
{
    float2 tileMinMax = g_DepthMinMaxTexture.Load(int3(gid.xy, 0)).xy;
    if (tileMinMax.x >= 1.0f || pointLightCount == 0u) {
        return;
    }

    if (groupIndex == 0u) {
        g_minDepthUint   = 0x7F7FFFFFu;
        g_maxDepthUint   = 0u;
        g_tileDepthMask  = 0u;
        g_tileLightCount = 0u;

        float2 tileMinUv = float2(gid.xy * 16u) * invResolution;
        float2 tileMaxUv = float2((gid.xy + 1u) * 16u) * invResolution;
        float2 ndcMin = tileMinUv * 2.0f - 1.0f;
        float2 ndcMax = tileMaxUv * 2.0f - 1.0f;

        // Unproject the 4 tile corners near the far plane (z = 0.99f) to avoid float32
        // cancellation at 4K + narrow FOV, and derive g_viewFwd from full-screen NDC axes.
        float3 p00 = UnprojectClip(float2(ndcMin.x, -ndcMin.y), 0.99f);
        float3 p10 = UnprojectClip(float2(ndcMax.x, -ndcMin.y), 0.99f);
        float3 p01 = UnprojectClip(float2(ndcMin.x, -ndcMax.y), 0.99f);
        float3 p11 = UnprojectClip(float2(ndcMax.x, -ndcMax.y), 0.99f);
        float3 center = 0.25f * (p00 + p10 + p01 + p11);

        float3 fullRight = UnprojectClip(float2(1.0f, 0.0f), 0.99f) - UnprojectClip(float2(-1.0f, 0.0f), 0.99f);
        float3 fullUp    = UnprojectClip(float2(0.0f, 1.0f), 0.99f) - UnprojectClip(float2(0.0f, -1.0f), 0.99f);
        float3 fullCtr   = UnprojectClip(float2(0.0f, 0.0f), 0.99f);

        g_planeN[0] = OrientNormal(cross(p00, p01), center); // Left
        g_planeN[1] = OrientNormal(cross(p11, p10), center); // Right
        g_planeN[2] = OrientNormal(cross(p10, p00), center); // Top
        g_planeN[3] = OrientNormal(cross(p01, p11), center); // Bottom
        g_viewFwd   = OrientNormal(cross(fullRight, fullUp), fullCtr);
    }

    GroupMemoryBarrierWithGroupSync();

    uint2 px = gid.xy * 16u + gtid.xy;
    bool inBounds = (px.x < resolution.x && px.y < resolution.y);
    float rawZ = inBounds ? g_depthTexture.Load(int3(px, 0)).x : 1.0f;
    bool isValidPixel = inBounds && (rawZ < 1.0f);

    float3 relPos = float3(0.0f, 0.0f, 0.0f);
    float  linZ   = 0.0f;
    if (isValidPixel) {
        float2 uv = (float2(px) + 0.5f) * invResolution;
        float2 ndc = uv * 2.0f - 1.0f;
        relPos = UnprojectClip(float2(ndc.x, -ndc.y), rawZ);
        linZ = dot(g_viewFwd, relPos);
        if (linZ > 0.0f) {
            uint zBits = asuint(linZ);
            InterlockedMin(g_minDepthUint, zBits);
            InterlockedMax(g_maxDepthUint, zBits);
        } else {
            isValidPixel = false;
        }
    }

    GroupMemoryBarrierWithGroupSync();

    if (g_maxDepthUint == 0u) {
        return;
    }

    float tileMinD = asfloat(g_minDepthUint);
    float tileMaxD = asfloat(g_maxDepthUint);
    float invRange32 = 32.0f / max(tileMaxD - tileMinD, 1e-4f);

    if (isValidPixel) {
        uint bucket = (uint)clamp(floor((linZ - tileMinD) * invRange32), 0.0f, 31.0f);
        InterlockedOr(g_tileDepthMask, 1u << bucket);
    }

    GroupMemoryBarrierWithGroupSync();

    uint depthMask = g_tileDepthMask;
    uint count = pointLightCount;
    float3 nL = g_planeN[0];
    float3 nR = g_planeN[1];
    float3 nT = g_planeN[2];
    float3 nB = g_planeN[3];
    float3 fwd = g_viewFwd;

    for (uint i = groupIndex; i < count; i += 256u) {
        PointLight light = pointLights[i];
        float radius = rsqrt(max(light.invSqrRadius, 1e-12f)) + light.lineHalfWidth;
        float d = dot(fwd, light.pos);

        if (d + radius >= tileMinD && d - radius <= tileMaxD &&
            dot(nL, light.pos) >= -radius &&
            dot(nR, light.pos) >= -radius &&
            dot(nT, light.pos) >= -radius &&
            dot(nB, light.pos) >= -radius) {
            uint bMin = (uint)clamp(floor(((d - radius) - tileMinD) * invRange32), 0.0f, 31.0f);
            uint bMax = (uint)clamp(floor(((d + radius) - tileMinD) * invRange32), 0.0f, 31.0f);
            uint lightMask = (0xFFFFFFFFu >> (31u - (bMax - bMin))) << bMin;
            if ((lightMask & depthMask) != 0u) {
                uint dst = 0u;
                InterlockedAdd(g_tileLightCount, 1u, dst);
                if (dst < 512u) {
                    g_tileLightIndices[dst] = i;
                }
            }
        }
    }

    GroupMemoryBarrierWithGroupSync();

    uint tileLights = min(g_tileLightCount, 512u);
    if (tileLights == 0u || !isValidPixel) {
        return;
    }

    float4 gb0 = g_gbufferTexture0.Load(int3(px, 0));
    float3 N = normalize(gb0.xyz * 2.0f - 1.0f);
    float specPow = exp2(gb0.w * 11.0f) * 1.443f + 1.443f;
    float specNorm = specPow * 0.086625f + 0.875f;

    float4 gb1 = g_gbufferTexture1.Load(int3(px, 0));
    float4 gb1Sq = gb1 * gb1;
    float3 albedo = gb1Sq.rgb;

    float4 gb2 = g_gbufferTexture2.Load(int3(px, 0));
    int matId = (int)round(gb2.w * 255.0f);

    float3 specColor;
    if (matId == 3) {
        float y16 = (gb1.w * 65280.0f + gb2.y * 255.0f) * (1.0f / 65535.0f);
        float cb = gb2.x;
        float cr = gb2.z;
        float3 srgbF0;
        srgbF0.r = saturate(y16 + 1.574806f * cr - 0.787403f);
        srgbF0.g = saturate(y16 - 0.187323f * cb - 0.468126f * cr + 0.327724f);
        srgbF0.b = saturate(y16 + 1.855599f * cb - 0.927799f);
        specColor = srgbF0 * srgbF0;
    } else {
        specColor = gb1Sq.www;
    }

    float3 Vdir = normalize(relPos);
    bool isSubsurface = (matId == 2);
    bool isFoliage = (matId >= 5);
    float invSubRolloffPlus1 = 1.0f / (subRolloff + 1.0f);
    float2 folThick = float2(1.0f - saturate(gb2.y), 1.0f - saturate(gb2.w - 0.019608f));

    float3 diffAccum = float3(0.0f, 0.0f, 0.0f);
    float3 specAccum = float3(0.0f, 0.0f, 0.0f);

    for (uint li = 0u; li < tileLights; ++li) {
        uint lightIdx = g_tileLightIndices[li];
        PointLight light = pointLights[lightIdx];

        float3 toPx = relPos - light.pos;
        float t = clamp(dot(toPx, light.sideVector.xyz) * light.sideVector.w, -0.5f, 0.5f);
        float3 Lvec = (light.pos + t * light.sideVector.xyz) - relPos;
        float distSq = dot(Lvec, Lvec);
        float att = max(1.0f / (distSq + light.attenuationOffset) + light.threshold, 0.0f);
        if (att <= 0.0f) {
            continue;
        }

        float invDist = rsqrt(max(distSq, 1e-12f));
        float3 L = Lvec * invDist;
        float NdotLRaw = dot(N, L);
        float NdotL = saturate(NdotLRaw);
        float3 directIrrad = light.color * (NdotL * att);
        diffAccum += directIrrad;

        if (NdotL > 0.0f && light.specularScale > 0.0f) {
            float3 H = normalize(L - Vdir);
            float NdotH = saturate(dot(N, H));
            float spec = specNorm * exp2(NdotH * specPow - specPow);
            specAccum += (spec * light.specularScale) * directIrrad;
        }

#if !TWO_UAV
        if (isSubsurface) {
            float wrap = saturate((NdotLRaw + subRolloff) * invSubRolloffPlus1);
            float wrapSmooth = wrap * wrap * (3.0f - 2.0f * wrap);
            float ndlSmooth = NdotL * NdotL * (3.0f - 2.0f * NdotL);
            float subAmt = max(wrapSmooth - ndlSmooth, 0.0f);
            diffAccum += light.subColor * (subAmt * att);
        }
#endif

        if (isFoliage) {
            float3 transVec = N * light.translucencyDistortion + L;
            float VdotT = saturate(dot(-Vdir, -transVec));
            float2 folAtt = exp2(folThick * (light.translucencyPower * -1.442695f));
            float folTerm = (VdotT * light.translucencyScale + light.translucencyAmbient) * (folAtt.x + folAtt.y);
            diffAccum += light.color * (folTerm * att);
        }
    }

#if TWO_UAV
    float3 specOut = specColor * specAccum;
    float nonSssMask = isSubsurface ? 0.0f : 1.0f;
    float3 out0 = albedo * diffAccum + specOut * nonSssMask;
    if (any(out0 > 0.0f)) {
        outputTexture0[px] = float4(out0, 1.0f);
    }
    if (any(specOut > 0.0f)) {
        outputTexture1[px] = float4(specOut, 1.0f);
    }
#else
    float3 out0 = albedo * diffAccum + specColor * specAccum;
    if (any(out0 > 0.0f)) {
        outputTexture0[px] = float4(out0, 1.0f);
    }
#endif
}
