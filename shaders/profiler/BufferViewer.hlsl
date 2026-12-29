cbuffer BufferViewerCB : register(b0) {
    uint   gMode;
    float  gMvScale;
    float2 gDims;
    uint   gSubMode;
    uint   gHasSrv1;
    float2 gJitterUvOffset;
};

Texture2D<float4> gTex0 : register(t0);
Texture2D<float4> gTex1 : register(t1);
SamplerState      gPointClamp  : register(s0);
SamplerState      gLinearClamp : register(s1);

struct VSIn {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

float3 HsvToRgb(float3 hsv) {
    float4 K = float4(1.0f, 2.0f / 3.0f, 1.0f / 3.0f, 3.0f);
    float3 p = abs(frac(hsv.xxx + K.xyz) * 6.0f - K.www);
    return hsv.z * lerp(K.xxx, saturate(p - K.xxx), hsv.y);
}

float3 MvToHsvColor(float2 mvUv, float2 dims) {
    float2 mvPx = mvUv * dims;
    float mag = length(mvPx);
    if (mag <= 0.005f) {
        return float3(0.0f, 0.0f, 0.0f);
    }
    float angle = atan2(mvPx.y, mvPx.x);
    float hue = frac(angle * (1.0f / 6.28318530718f) + 1.0f);
    float val = saturate(log2(1.0f + mag) * 0.20f);
    return HsvToRgb(float3(hue, 0.95f, val));
}

float3 ReactiveHeatmap(float r) {
    float t = saturate(r);
    if (t < 0.005f) {
        return float3(0.02f, 0.02f, 0.04f);
    }
    float3 c0 = float3(0.05f, 0.25f, 0.85f);
    float3 c1 = float3(0.10f, 0.85f, 0.90f);
    float3 c2 = float3(0.95f, 0.85f, 0.15f);
    float3 c3 = float3(1.00f, 0.20f, 0.15f);
    if (t < 0.33f) {
        return lerp(c0, c1, t * 3.0f);
    }
    if (t < 0.66f) {
        return lerp(c1, c2, (t - 0.33f) * 3.0f);
    }
    return lerp(c2, c3, (t - 0.66f) * 2.941176f);
}

float3 MatIdToColor(uint matId) {
    if (matId == 0u) return float3(0.75f, 0.75f, 0.75f);
    if (matId == 1u) return float3(0.25f, 0.85f, 0.95f);
    if (matId == 2u) return float3(1.00f, 0.55f, 0.20f);
    if (matId == 3u) return float3(0.95f, 0.25f, 0.85f);
    if (matId == 4u) return float3(0.95f, 0.90f, 0.25f);
    float t = saturate((float)(matId - 5u) * (1.0f / 250.0f));
    return lerp(float3(0.10f, 0.42f, 0.16f), float3(0.45f, 0.98f, 0.35f), t);
}

bool IsSkyDepth(float2 uv) {
    float rawD = gTex1.SampleLevel(gPointClamp, uv, 0.0f).x;
    return asuint(rawD) >= 0x3F7FFFEFu;
}

float4 PS_BufferViewer(VSIn input) : SV_Target {
    float4 s0 = gTex0.SampleLevel(gPointClamp, input.uv, 0.0f);
    float3 rgb = float3(0.0f, 0.0f, 0.0f);
    float alpha = 1.0f;
    const float3 kSkyMaskColor = float3(0.03f, 0.04f, 0.06f);

    if (gMode == 1u) {
        rgb = MvToHsvColor(s0.xy, gDims);
    } else if (gMode == 2u) {
        float3 hsv = MvToHsvColor(s0.xy, gDims);
        float tag = gTex1.SampleLevel(gPointClamp, input.uv, 0.0f).x;
        if (tag > 0.5f) {
            rgb = lerp(float3(1.0f, 0.28f, 0.12f), max(hsv, float3(0.35f, 0.12f, 0.10f)), 0.55f);
        } else {
            rgb = lerp(float3(0.05f, 0.08f, 0.14f), hsv * 0.45f, 0.60f);
        }
    } else if (gMode == 3u) {
        float r = gTex0.SampleLevel(gLinearClamp, input.uv, 0.0f).x;
        rgb = ReactiveHeatmap(r);
    } else if (gMode == 5u) {
        float ao = saturate(gTex0.SampleLevel(gLinearClamp, input.uv, 0.0f).x);
        rgb = ao.xxx;
    } else if (gMode == 6u) {
        float z = s0.x;
        float logZ = isfinite(z) ? saturate(log2(1.0f + max(z, 0.0f)) * (1.0f / 12.0f)) : 1.0f;
        rgb = logZ.xxx;
    } else if (gMode == 7u) {
        rgb = IsSkyDepth(input.uv) ? kSkyMaskColor : s0.rgb;
        if (input.uv.x < 0.22f && input.uv.y > 0.78f) {
            float2 pipUv = float2(input.uv.x / 0.22f, (input.uv.y - 0.78f) / 0.22f);
            float4 pipGb0 = gTex0.SampleLevel(gPointClamp, pipUv, 0.0f);
            rgb = IsSkyDepth(pipUv) ? kSkyMaskColor : pipGb0.aaa;
            if (input.uv.x > 0.218f || input.uv.y < 0.782f) {
                rgb = float3(0.90f, 0.90f, 0.90f);
            }
        }
    } else if (gMode == 8u) {
        if (IsSkyDepth(input.uv)) {
            rgb = kSkyMaskColor;
        } else {
            float3 linAlb = max(s0.rgb * s0.rgb, 1e-6f);
            rgb = pow(linAlb, 1.0f / 2.2f);
        }
    } else if (gMode == 9u) {
        if (IsSkyDepth(input.uv)) {
            rgb = kSkyMaskColor;
        } else {
            uint matId = (uint)round(saturate(s0.w) * 255.0f);
            float3 matCol = MatIdToColor(matId);
            float ao = (matId == 3u) ? 1.0f : lerp(0.45f, 1.0f, saturate(s0.x));
            rgb = matCol * ao;
        }
    } else if (gMode == 10u) {
        if (IsSkyDepth(input.uv)) {
            rgb = kSkyMaskColor;
        } else {
            float3 hdr = max(s0.rgb, 0.0f);
            hdr = isfinite(hdr) ? hdr : float3(0.0f, 0.0f, 0.0f);
            float3 tm = hdr / (1.0f + hdr);
            rgb = pow(max(tm, 1e-6f), 1.0f / 2.2f);
        }
    } else if (gMode == 11u) {
        float3 c = gTex0.SampleLevel(gLinearClamp, input.uv, 0.0f).rgb;
        if (gSubMode == 1u) {
            c = max(c, 0.0f);
            c = all(isfinite(c)) ? c : float3(0.0f, 0.0f, 0.0f);
            float3 tm = c / (1.0f + c);
            rgb = pow(max(tm, 1e-6f), 1.0f / 2.2f);
        } else {
            rgb = saturate(c);
        }
    } else if (gMode == 12u) {
        float2 uv1 = saturate(input.uv + gJitterUvOffset);
        float3 a = gTex0.SampleLevel(gLinearClamp, input.uv, 0.0f).rgb;
        float3 b = gTex1.SampleLevel(gLinearClamp, uv1, 0.0f).rgb;
        if (gSubMode == 1u) {
            a = max(a, 0.0f);
            a = all(isfinite(a)) ? a : float3(0.0f, 0.0f, 0.0f);
            a = pow(max(a / (1.0f + a), 1e-6f), 1.0f / 2.2f);
            b = max(b, 0.0f);
            b = all(isfinite(b)) ? b : float3(0.0f, 0.0f, 0.0f);
            b = pow(max(b / (1.0f + b), 1e-6f), 1.0f / 2.2f);
        } else {
            a = saturate(a);
            b = saturate(b);
        }
        float3 diff = abs(a - b);
        float mag = max(diff.r, max(diff.g, diff.b));
        float lumA = dot(a, float3(0.2126f, 0.7152f, 0.0722f));
        float vis = smoothstep(0.015f, 0.20f, mag);
        float3 heat = ReactiveHeatmap(saturate((mag - 0.015f) * 6.0f));
        rgb = lerp((lumA * 0.18f).xxx, heat, vis);
    }

    return float4(saturate(rgb), alpha);
}
