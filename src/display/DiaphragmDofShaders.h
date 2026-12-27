// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display::dof_detail {

// ---------------------------------------------------------------------------
// HLSL Shader Sources (7-Blade Real Cinema Prime Near + Far Diaphragm Bokeh)
// ---------------------------------------------------------------------------

inline constexpr char kDiaphragmDofHlsl[] = R"HLSL(
cbuffer FrameCB : register(b0)
{
    float2 gFullSize;
    float2 gRcpFullSize;
    float2 gHalfSize;
    float2 gRcpHalfSize;
    float2 gTileSize;
    float2 gRcpTileSize;

    float  gFocusDistM;
    float  gThinLensScalePx;
    float  gMaxRadiusPx;
    float  gAspect;

    float  gCatsEyeStrength;
    float  gTapCount;
    float  gRcpRingCount;
    float  gBokehHighlightPop;

    float4 gAfUvRect;        // (uMin, vMin, uMax, vMax) in [0..1]
    float4 gAfZRange;        // (zMinM, zMaxM, percentile, 0) strict linear-Z gate
    float4 gDofPerfParams;   // (tileDilateRadius [1..21], maxPyramidMip [0..4], skipNear, blendFloorPx)
    float4 gTemporalParams;  // (temporalIgnPhase, temporalTaaActive [0 or 1], decodeSrgbInput, encodeSrgbOutput)
};

cbuffer KernelCB : register(b1)
{
    // xy = 7-blade shaped diaphragm offset, z = Far ring weight (bright rim), w = Near ring weight (soft)
    float4 gKernel[160];
};

Texture2D<float4> gSrcHdr      : register(t0);
Texture2D<float>  gLinearZ     : register(t1);
Texture2D<float4> gHalfFar     : register(t2);
Texture2D<float4> gHalfNear    : register(t3);
Texture2D<float2> gHalfCoc     : register(t4);
Texture2D<float>  gNearTileMax : register(t5);

SamplerState gLinearClamp : register(s0);
SamplerState gPointClamp  : register(s1);

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VS_Fullscreen(uint vid : SV_VertexID)
{
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.uv  = uv;
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

// Signed physical CoC radius in FULL-RES pixels (< 0 Near foreground, > 0 Far background).
float ComputeSignedRadiusPx(float rawZ)
{
    // Guard sky/invalid/infinite depth cleanly into far field
    float z = (rawZ > 0.001 && rawZ < 1e7) ? clamp(rawZ, 0.05, 10000.0) : 10000.0;
    float r = gThinLensScalePx * (z - gFocusDistM) / z;
    return clamp(r, -gMaxRadiusPx, gMaxRadiusPx);
}

// Gentle HDR firefly & NaN clamp (keeps bright headlights/taillights/glints blazing while blocking Inf/NaN)
float3 SanitizeHdr(float3 c)
{
    c = isfinite(c) ? clamp(c, 0.0, 65504.0) : float3(0.0, 0.0, 0.0);
    float peak = max(c.r, max(c.g, c.b));
    if (peak > 128.0)
    {
        c *= (128.0 / peak);
    }
    return c;
}

float3 SrgbToLinear(float3 c)
{
    c = saturate(c);
    return c * (c * (c * 0.305306011 + 0.682171111) + 0.012522878);
}

float3 LinearToSrgb(float3 c)
{
    return max(1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055, 0.0);
}

// Per-pixel Interleaved Gradient Noise [0..1) used only to break discrete ring stepping at large Near radii
float InterleavedGradientNoise(float2 p)
{
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

// ----------------------------------------------------------------------------
// Pass 0: Fast Passthrough Copy (when frame is optically hyperfocal)
// ----------------------------------------------------------------------------
float4 PS_Copy(VSOut inp) : SV_Target0
{
    return gSrcHdr.SampleLevel(gPointClamp, inp.uv, 0);
}

// ----------------------------------------------------------------------------
// Pass 1: Signed CoC + Bleed-Free Half-Res Near/Far Prefilter (W/2 x H/2)
// ----------------------------------------------------------------------------
struct PrefilterOut
{
    float4 farColorAndR  : SV_Target0; // rgb = radius-premult Far HDR, a = Far radius (half-res px)
    float4 nearColorAndR : SV_Target1; // rgb = coverage-premult Near HDR, a = Near coverage [0..1]
    float2 cocMinMax     : SV_Target2; // r = coverage-premult Near radius (half px), g = Far radius (half px)
};

PrefilterOut PS_Prefilter(VSOut inp)
{
    float2 baseUv = inp.uv;
    float2 hOff   = gRcpFullSize * 0.5;

    float2 uvs[4] = {
        baseUv + float2(-hOff.x, -hOff.y),
        baseUv + float2( hOff.x, -hOff.y),
        baseUv + float2(-hOff.x,  hOff.y),
        baseUv + float2( hOff.x,  hOff.y)
    };

    float3 farSum   = 0.0;
    float  farWSum  = 0.0;
    float  farRMax  = 0.0;

    float3 nearSum  = 0.0;
    float  nearWSum = 0.0;
    float  nearRSum = 0.0;

    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        float3 rgb = SanitizeHdr(gSrcHdr.SampleLevel(gPointClamp, uvs[i], 0).rgb);
        if (gTemporalParams.z > 0.5)
        {
            rgb = SrgbToLinear(rgb);
        }
        float  z   = gLinearZ.SampleLevel(gPointClamp, uvs[i], 0).r;
        float  rFull = ComputeSignedRadiusPx(z);
        float  rHalf = rFull * 0.5;

        // Far field (> 0): pure energy-conserving average (NO Karis crush so specular headlights/taillights
        // keep 100% of their HDR punch and bloom into vivid 7-blade bokeh discs)
        float farR    = max(0.0, rHalf);
        float farMask = smoothstep(0.18, 0.75, farR);
        farSum  += rgb * farMask;
        farWSum += farMask;
        farRMax  = max(farRMax, farR);

        // Near field (< 0): coverage-premultiplied foreground bokeh (keeps sub-0.36px raindrops crisp)
        float nearR    = max(0.0, -rHalf);
        float nearMask = smoothstep(0.18, 0.75, nearR);
        nearSum  += rgb * nearMask;
        nearWSum += nearMask;
        nearRSum += nearR * nearMask;
    }

    PrefilterOut o;
    float3 farCol  = (farWSum  > 1e-5) ? (farSum  / farWSum) : float3(0.0, 0.0, 0.0);
    float  outFarR = (farWSum  > 1e-5) ? farRMax : 0.0;
    o.farColorAndR = float4(farCol * outFarR, outFarR);

    // Pure 2x2 linear box averages of (rgb * mask, mask) and (nearR * mask):
    // Background texels stay (0,0,0,0), so hardware bilinear/trilinear filtering across any mip
    // recovers exact foreground color (s.rgb / cov) AND exact foreground radius (sRCov / cov)
    // with zero background color bleed and zero max-dilation mip block inflation.
    float  nearCov  = nearWSum * 0.25;
    float3 nearPrem = nearSum  * 0.25;
    float  nearRCov = nearRSum * 0.25;
    o.nearColorAndR = (nearCov > 1e-4) ? float4(nearPrem, nearCov) : float4(0.0, 0.0, 0.0, 0.0);
    o.cocMinMax     = float2((nearCov > 1e-4) ? nearRCov : 0.0, outFarR);
    return o;
}

struct PrefilterFarOut
{
    float4 farColorAndR : SV_Target0; // rgb = radius-premult Far HDR, a = Far radius (half-res px)
    float2 cocMinMax    : SV_Target1; // r = 0, g = Far radius (half px)
};

PrefilterFarOut PS_Prefilter_FarOnly(VSOut inp)
{
    float2 baseUv = inp.uv;
    float2 hOff   = gRcpFullSize * 0.5;

    float2 uvs[4] = {
        baseUv + float2(-hOff.x, -hOff.y),
        baseUv + float2( hOff.x, -hOff.y),
        baseUv + float2(-hOff.x,  hOff.y),
        baseUv + float2( hOff.x,  hOff.y)
    };

    float3 farSum  = 0.0;
    float  farWSum = 0.0;
    float  farRMax = 0.0;

    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        float3 rgb = SanitizeHdr(gSrcHdr.SampleLevel(gPointClamp, uvs[i], 0).rgb);
        if (gTemporalParams.z > 0.5)
        {
            rgb = SrgbToLinear(rgb);
        }
        float  z   = gLinearZ.SampleLevel(gPointClamp, uvs[i], 0).r;
        float  rHalf = ComputeSignedRadiusPx(z) * 0.5;

        float farR    = max(0.0, rHalf);
        float farMask = smoothstep(0.18, 0.75, farR);
        farSum  += rgb * farMask;
        farWSum += farMask;
        farRMax  = max(farRMax, farR);
    }

    PrefilterFarOut o;
    float3 farCol  = (farWSum > 1e-5) ? (farSum / farWSum) : float3(0.0, 0.0, 0.0);
    float  outFarR = (farWSum > 1e-5) ? farRMax : 0.0;
    o.farColorAndR = float4(farCol * outFarR, outFarR);
    o.cocMinMax    = float2(0.0, outFarR);
    return o;
}

// ----------------------------------------------------------------------------
// Pass 1B: Bleed-Free Energy-Conserving 2x2 Pyramid Downsample (Mips 1..maxMip)
// Keeps sharp in-focus car pixels (s.a == 0) completely isolated from Far & Near mips
// while rendering into separate scratch targets (zero same-texture RTV+SRV hazard).
// ----------------------------------------------------------------------------
struct PyramidDownOut
{
    float4 farMip  : SV_Target0;
    float4 nearMip : SV_Target1;
    float2 cocMip  : SV_Target2;
};

PyramidDownOut PS_DownsamplePyramid(VSOut inp)
{
    uint sw = 1, sh = 1;
    gHalfFar.GetDimensions(sw, sh);
    float2 h = 0.5 / float2(max(sw, 1U), max(sh, 1U));

    float2 offs[4] = {
        float2(-h.x, -h.y), float2( h.x, -h.y),
        float2(-h.x,  h.y), float2( h.x,  h.y)
    };

    float3 farRgb  = 0.0;
    float  farRSum = 0.0;
    float  farWSum = 0.0;

    float4 nearSum = 0.0;
    float  nearRCovSum = 0.0;

    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        float2 uv = inp.uv + offs[i];

        float4 sf = gHalfFar.SampleLevel(gPointClamp, uv, 0);
        if (sf.a > 0.08)
        {
            farRgb  += sf.rgb;
            farRSum += sf.a;
            farWSum += 1.0;
        }

        // Pure linear 2x2 box average on premultiplied Near (rgb*cov, cov) & (nearR*cov):
        // preserves exact physical coverage integrals without max-dilating thin foreground edges.
        nearSum     += gHalfNear.SampleLevel(gPointClamp, uv, 0);
        nearRCovSum += gHalfCoc.SampleLevel(gPointClamp, uv, 0).r;
    }

    PyramidDownOut o;
    o.farMip  = (farWSum > 0.5) ? float4(farRgb / farWSum, farRSum / farWSum) : float4(0.0, 0.0, 0.0, 0.0);
    o.nearMip = nearSum * 0.25;
    o.cocMip  = float2(nearRCovSum * 0.25, (farWSum > 0.5) ? (farRSum / farWSum) : 0.0);
    return o;
}
)HLSL" R"HLSL(
// ----------------------------------------------------------------------------
// Pass 2A/2B/2C: Tile Reduce + Dynamic Separable Near CoC Dilation (W/8 x H/8, R16_FLOAT)
// Pass 2A reduces each 4x4 half-res block ONCE via 4 GatherRed ops; Passes 2B/2C dilate across
// dynamic +/- gDofPerfParams.x tiles (1..21) so f/11 driving only dilates +/- 2..4 tiles while
// wide-open f/1.4 (up to 8K supersampled captures) dilates the full CoC over sharp silhouettes.
// ----------------------------------------------------------------------------
float PS_TileReduce(VSOut inp) : SV_Target0
{
    float2 c      = inp.uv;
    float2 subOff = gRcpHalfSize;
    float  maxR   = 0.0;
    float  capR   = gMaxRadiusPx * 0.5;
    float2 qOff[4] = {
        float2(-subOff.x, -subOff.y), float2( subOff.x, -subOff.y),
        float2(-subOff.x,  subOff.y), float2( subOff.x,  subOff.y)
    };
    [unroll]
    for (int q = 0; q < 4; ++q)
    {
        float2 quv = c + qOff[q];
        float4 rc  = gHalfCoc.GatherRed(gPointClamp, quv);
        float4 cv  = gHalfNear.GatherAlpha(gPointClamp, quv);
        float4 r4  = (cv > 0.05) ? min(rc / max(cv, 0.05), capR) : 0.0;
        maxR = max(maxR, max(max(r4.x, r4.y), max(r4.z, r4.w)));
    }
    return maxR;
}

float PS_TileMaxH(VSOut inp) : SV_Target0
{
    int rad = clamp((int)(gDofPerfParams.x + 0.5), 1, 21);
    float maxNear = 0.0;
    float2 stepX  = float2(gRcpTileSize.x, 0.0);

    [loop]
    for (int i = -rad; i <= rad; ++i)
    {
        float n = gNearTileMax.SampleLevel(gPointClamp, inp.uv + stepX * float(i), 0).r;
        maxNear = max(maxNear, n);
    }
    return maxNear;
}

float PS_TileMaxV(VSOut inp) : SV_Target0
{
    int rad = clamp((int)(gDofPerfParams.x + 0.5), 1, 21);
    float maxNear = 0.0;
    float2 stepY  = float2(0.0, gRcpTileSize.y);

    [loop]
    for (int i = -rad; i <= rad; ++i)
    {
        float n = gNearTileMax.SampleLevel(gPointClamp, inp.uv + stepY * float(i), 0).r;
        maxNear = max(maxNear, n);
    }
    return maxNear;
}

// ----------------------------------------------------------------------------
// Pass 3A/3B: Split Far & Near 7-Blade Cinema Prime Diaphragm Gather (W/2 x H/2)
// Splitting Far and Near into separate shaders reduces VGPR pressure and avoids
// stalling Far waves on Near-field dilation work in wide-open shots.
// ----------------------------------------------------------------------------
float4 PS_DiaphragmGatherFar(VSOut inp) : SV_Target0
{
    float2 coc        = gHalfCoc.SampleLevel(gPointClamp, inp.uv, 0).rg;
    float  centerFarR = coc.g;
    float  halfFloor  = gDofPerfParams.w * 0.5;

    if (centerFarR <= halfFloor)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }

    int   tapCount = (int)(gTapCount + 0.5);
    float maxLod   = gDofPerfParams.y;

    float2 halfCeFar = float2(0.0, 0.0);
    bool   doCatsEye = (gCatsEyeStrength > 0.002);
    if (doCatsEye)
    {
        float2 fromCenter = (inp.uv - 0.5) * float2(gAspect, 1.0);
        float  normR = min(length(fromCenter) * 1.45, 1.0);
        float2 dir   = (normR > 1e-4) ? normalize(fromCenter) : float2(0.0, 0.0);
        halfCeFar    = dir * (gCatsEyeStrength * normR * 0.66);
    }

    float4 farAcc = float4(0.0, 0.0, 0.0, 0.0);
    float  tapSpacingPx = centerFarR * gRcpRingCount;
    float  farLod       = clamp(log2(max(tapSpacingPx * 1.18, 1.0)), 0.0, maxLod);

    bool   useTempRotF = (gTemporalParams.y > 0.5) && (centerFarR > 1.0);
    float  jitBlendF   = useTempRotF ? smoothstep(1.0, 2.5, centerFarR) : 0.0;
    float  ignAF       = frac(InterleavedGradientNoise(inp.pos.xy) + gTemporalParams.x);
    float  ignRF       = frac(InterleavedGradientNoise(inp.pos.xy + float2(17.0, 31.0)) + gTemporalParams.x * 1.61803399);
    float  rotAngF     = (ignAF - 0.5) * (6.2831853 / 7.0) * 0.45 * jitBlendF;
    float  sRotF       = sin(rotAngF);
    float  cRotF       = cos(rotAngF);
    float  radJitF     = 1.0 + (ignRF - 0.5) * (gRcpRingCount * 0.75) * jitBlendF;
    float2 uvScale     = gRcpHalfSize * (centerFarR * radJitF);

    [loop]
    for (int i = 0; i < tapCount; ++i)
    {
        float4 k       = gKernel[i];
        float2 baseOff = k.xy;
        float2 off     = useTempRotF
            ? float2(baseOff.x * cRotF - baseOff.y * sRotF,
                     baseOff.x * sRotF + baseOff.y * cRotF)
            : baseOff;

        float ceMask = 1.0;
        if (doCatsEye)
        {
            float rb = max(length(off - halfCeFar), length(off + halfCeFar));
            ceMask = 1.0 - smoothstep(0.94, 1.06, rb);
            if (ceMask <= 0.001)
            {
                continue;
            }
        }

        float2 suv = inp.uv + off * uvScale;
        float4 s   = gHalfFar.SampleLevel(gLinearClamp, suv, farLod);
        float  sR  = s.a;
        if (sR > 0.08)
        {
            float3 sRgb      = s.rgb / sR;
            float  tapDistPx = length(off) * centerFarR * radJitF;
            float  reach     = smoothstep(tapDistPx - 1.5, tapDistPx - 0.1, sR + 0.75);
            float  depthGate = saturate(sR / max(centerFarR * 0.65, 0.25));
            float  luma      = dot(sRgb, float3(0.2126, 0.7152, 0.0722));
            float  hlPop     = gBokehHighlightPop * smoothstep(1.0, 3.0, centerFarR);
            float  hlCurve   = (gTemporalParams.z > 0.5) ? smoothstep(0.35, 0.95, luma) : smoothstep(0.50, 5.0, luma);
            float  hlBoost   = 1.0 + hlCurve * hlPop;
            float  covFrac   = saturate(sR / max(centerFarR, 0.25));
            float  farOverCenter = max(sR / max(centerFarR, 0.25), 1.0);
            float  areaWeight    = 1.0 / (farOverCenter * farOverCenter);
            float  w             = k.z * ceMask * reach * depthGate * hlBoost * covFrac * areaWeight;
            farAcc += float4(sRgb * w, w);
        }
    }

    if (farAcc.a > 1e-5)
    {
        float farA = saturate(farAcc.a * 3.0);
        return float4((farAcc.rgb / farAcc.a) * farA, farA);
    }

    float4 cFar = gHalfFar.SampleLevel(gPointClamp, inp.uv, 0);
    float  farA = (cFar.a > 0.10) ? 1.0 : 0.0;
    float3 cRgb = (cFar.a > 1e-4) ? (cFar.rgb / cFar.a) : float3(0.0, 0.0, 0.0);
    return float4(cRgb * farA, farA);
}

float4 PS_DiaphragmGatherNear(VSOut inp) : SV_Target0
{
    float dilNearR  = gNearTileMax.SampleLevel(gLinearClamp, inp.uv, 0).r;
    float halfFloor = max(0.25, gDofPerfParams.w * 0.5);
    if (dilNearR <= halfFloor)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }

    float2 coc         = gHalfCoc.SampleLevel(gPointClamp, inp.uv, 0).rg;
    float  cNearCov    = gHalfNear.SampleLevel(gPointClamp, inp.uv, 0).a;
    float  maxHalfR    = gMaxRadiusPx * 0.5;
    float  centerNearR = (cNearCov > 0.05) ? min(coc.r / cNearCov, maxHalfR) : 0.0;

    int   tapCount = (int)(gTapCount + 0.5);
    float maxLod   = gDofPerfParams.y;

    float2 halfCeNear = float2(0.0, 0.0);
    bool   doCatsEye  = (gCatsEyeStrength > 0.002);
    if (doCatsEye)
    {
        float2 fromCenter = (inp.uv - 0.5) * float2(gAspect, 1.0);
        float  normR = min(length(fromCenter) * 1.45, 1.0);
        float2 dir   = (normR > 1e-4) ? normalize(fromCenter) : float2(0.0, 0.0);
        halfCeNear   = dir * (gCatsEyeStrength * normR * 1.32 * 0.275);
    }

    float4 nearAcc   = float4(0.0, 0.0, 0.0, 0.0);
    float  covSum    = 0.0;
    float  wTotal    = 0.0;
    float  tapSpace  = dilNearR * gRcpRingCount;
    float  nearLod   = clamp(log2(max(tapSpace * 1.15, 1.0)), 0.0, maxLod);
    float  reachSoft = max(1.5, tapSpace * 0.70);

    bool   useTempRotN = (gTemporalParams.y > 0.5);
    float  jitBlend    = useTempRotN
        ? max(smoothstep(5.0, 12.0, dilNearR), smoothstep(1.0, 2.5, dilNearR) * 0.75)
        : smoothstep(5.0, 12.0, dilNearR);
    float  ignA     = useTempRotN
        ? frac(InterleavedGradientNoise(inp.pos.xy) + gTemporalParams.x)
        : InterleavedGradientNoise(inp.pos.xy);
    float  ignR     = useTempRotN
        ? frac(InterleavedGradientNoise(inp.pos.xy + float2(17.0, 31.0)) + gTemporalParams.x * 1.61803399)
        : InterleavedGradientNoise(inp.pos.xy + float2(17.0, 31.0));
    float  rotAng   = (ignA - 0.5) * (6.2831853 / 7.0) * 0.55 * jitBlend;
    float  sRot     = sin(rotAng);
    float  cRot     = cos(rotAng);
    float  radJit   = 1.0 + (ignR - 0.5) * (gRcpRingCount * 0.90) * jitBlend;
    float2 uvScale  = gRcpHalfSize * (dilNearR * radJit);

    [loop]
    for (int i = 0; i < tapCount; ++i)
    {
        float4 k = gKernel[i];
        float2 baseOff = -k.xy;
        float2 off     = float2(baseOff.x * cRot - baseOff.y * sRot,
                                baseOff.x * sRot + baseOff.y * cRot);

        float ceMask = 1.0;
        if (doCatsEye)
        {
            float rb = max(length(off - halfCeNear), length(off + halfCeNear));
            ceMask = 1.0 - smoothstep(0.92, 1.08, rb);
            if (ceMask <= 0.001)
            {
                continue;
            }
        }

        float kw = k.w * ceMask;
        wTotal += kw;

        float2 suv = inp.uv + off * uvScale;
        float4 s   = gHalfNear.SampleLevel(gLinearClamp, suv, nearLod);
        float  cov = s.a;

        if (cov > 0.004)
        {
            float  sRCov     = gHalfCoc.SampleLevel(gLinearClamp, suv, nearLod).r;
            float  sR        = min(sRCov / cov, maxHalfR);
            float3 sRgb      = s.rgb / cov;
            float  tapDistPx = length(off) * dilNearR * radJit;
            float  reach     = smoothstep(tapDistPx - reachSoft, tapDistPx + reachSoft * 0.5, sR + 0.75);
            float  w         = kw * reach * cov;
            nearAcc += float4(sRgb * w, w);
            covSum  += w * smoothstep(0.22, 1.25, sR);
        }
    }

    float  rawCov    = (nearAcc.a > 1e-5 && wTotal > 1e-5) ? saturate(covSum / wTotal) : 0.0;
    float  haloAlpha = saturate(rawCov * 2.25);
    float3 nearCol   = (nearAcc.a > 1e-5) ? (nearAcc.rgb / nearAcc.a) : float3(0.0, 0.0, 0.0);
    float  alpha     = haloAlpha;

    if (centerNearR > 0.30 && dilNearR > centerNearR * 1.65)
    {
        float4 selfAcc   = float4(0.0, 0.0, 0.0, 0.0);
        float  selfLod   = clamp(log2(max(centerNearR * 0.72, 1.0)), 0.0, maxLod);
        float2 selfScale = gRcpHalfSize * (centerNearR * 0.72 / max(gRcpRingCount, 0.1));

        float4 sc = gHalfNear.SampleLevel(gLinearClamp, inp.uv, selfLod);
        if (sc.a > 0.02)
        {
            selfAcc += float4(sc.rgb, sc.a);
        }
        [unroll]
        for (int j = 1; j <= 7; ++j)
        {
            float2 offSelf = -gKernel[j].xy;
            float4 ss = gHalfNear.SampleLevel(gLinearClamp, inp.uv + offSelf * selfScale, selfLod);
            if (ss.a > 0.02)
            {
                float ssR = min(gHalfCoc.SampleLevel(gLinearClamp, inp.uv + offSelf * selfScale, selfLod).r / ss.a, maxHalfR);
                if (ssR <= centerNearR * 1.75)
                {
                    selfAcc += float4(ss.rgb, ss.a);
                }
            }
        }
        if (selfAcc.a > 1e-4)
        {
            float3 selfCol   = selfAcc.rgb / selfAcc.a;
            float  selfAlpha = smoothstep(halfFloor, 1.35, centerNearR);
            nearCol = (nearAcc.a > 1e-5) ? lerp(selfCol, nearCol, haloAlpha) : selfCol;
            alpha   = max(haloAlpha, selfAlpha);
        }
    }

    if (alpha > 1e-5)
    {
        alpha *= smoothstep(halfFloor, 1.20, dilNearR);
        return float4(nearCol * alpha, alpha);
    }
    return float4(0.0, 0.0, 0.0, 0.0);
}
)HLSL" R"HLSL(
// ----------------------------------------------------------------------------
// Pass 4: Soft 3x3 Tent Cleanup (Near Foreground ONLY, W/2 x H/2)
// Far bokeh bypasses tent blur completely so 7-blade edges & glowing rims stay RAZOR-SHARP.
// ----------------------------------------------------------------------------
float4 PS_NearTentCleanup(VSOut inp) : SV_Target0
{
    float2 d = gRcpHalfSize * 0.60;

    float4 nearSum = gHalfNear.SampleLevel(gLinearClamp, inp.uv + float2(-d.x, -d.y), 0)
                   + gHalfNear.SampleLevel(gLinearClamp, inp.uv + float2( d.x, -d.y), 0)
                   + gHalfNear.SampleLevel(gLinearClamp, inp.uv + float2(-d.x,  d.y), 0)
                   + gHalfNear.SampleLevel(gLinearClamp, inp.uv + float2( d.x,  d.y), 0);

    return nearSum * 0.25;
}

// ----------------------------------------------------------------------------
// Pass 5: Full-Res Linear HDR Composite (W x H -> Frostbite dstHdrRt)
// Layers: Far 7-Blade Cinema Bokeh -> Full-Res Car -> Soft Near Bokeh
// ----------------------------------------------------------------------------
float4 PS_Composite(VSOut inp) : SV_Target0
{
    float4 sharp   = gSrcHdr.SampleLevel(gPointClamp, inp.uv, 0);
    sharp.rgb      = isfinite(sharp.rgb) ? max(sharp.rgb, 0.0) : float3(0.0, 0.0, 0.0);
    if (gTemporalParams.z > 0.5)
    {
        sharp.rgb = SrgbToLinear(sharp.rgb);
    }
    float  z       = gLinearZ.SampleLevel(gPointClamp, inp.uv, 0).r;
    float  rFull   = ComputeSignedRadiusPx(z);

    float4 farB    = gHalfFar.SampleLevel(gLinearClamp, inp.uv, 0);
    bool   skipNear = (gDofPerfParams.z > 0.5);

    // Un-premultiply cleanly (zero dark fringe around sharp car silhouette)
    float3 farCol   = (farB.a > 1e-4) ? (farB.rgb / farB.a) : sharp.rgb;
    // Smooth optical lens bokeh roll-off matching gDofPerfParams.w floor
    float  farBlend = smoothstep(gDofPerfParams.w, 2.25, max(0.0, rFull)) * saturate(farB.a);
    // For heavily blurred thin foreground edges (rFull < -1.5 px) where blurred far background exists
    // at the silhouette boundary, blend base toward farCol so residual (1 - nearAlpha) never stamps
    // a hard 1-px foreground silhouette cutout line.
    float  fgEdgeHide = skipNear ? 0.0 : (smoothstep(-1.5, -5.0, rFull) * saturate(farB.a));
    float3 col        = lerp(sharp.rgb, farCol, max(farBlend, fgEdgeHide));

    // Soft Near foreground bokeh composited smoothly OVER sharp car / Far background
    if (!skipNear)
    {
        float4 nearB     = gHalfNear.SampleLevel(gLinearClamp, inp.uv, 0);
        float3 nearCol   = (nearB.a > 1e-4) ? (nearB.rgb / nearB.a) : col;
        float  nearAlpha = saturate(nearB.a);
        col = lerp(col, nearCol, nearAlpha);
    }

    if (gTemporalParams.w > 0.5)
    {
        col = LinearToSrgb(col);
    }
    return float4(col, isfinite(sharp.a) ? sharp.a : 1.0);
}

float4 PS_Composite_FarOnly(VSOut inp) : SV_Target0
{
    float4 sharp    = gSrcHdr.SampleLevel(gPointClamp, inp.uv, 0);
    sharp.rgb       = isfinite(sharp.rgb) ? max(sharp.rgb, 0.0) : float3(0.0, 0.0, 0.0);
    if (gTemporalParams.z > 0.5)
    {
        sharp.rgb = SrgbToLinear(sharp.rgb);
    }
    float  z        = gLinearZ.SampleLevel(gPointClamp, inp.uv, 0).r;
    float  rFull    = ComputeSignedRadiusPx(z);

    float4 farB     = gHalfFar.SampleLevel(gLinearClamp, inp.uv, 0);
    float3 farCol   = (farB.a > 1e-4) ? (farB.rgb / farB.a) : sharp.rgb;
    float  farBlend = smoothstep(gDofPerfParams.w, 2.25, max(0.0, rFull)) * saturate(farB.a);
    float3 col      = lerp(sharp.rgb, farCol, farBlend);

    if (gTemporalParams.w > 0.5)
    {
        col = LinearToSrgb(col);
    }
    return float4(col, isfinite(sharp.a) ? sharp.a : 1.0);
}

// ----------------------------------------------------------------------------
// Pass 6 (1x1 pixel): Center-Crosshair 3x3 Median Spot-Focus (.r), Multi-Zone Subject AF (.g),
// and Coarse Full-Screen Min Scene Depth (.b) for lossless near-field/passthrough gating
// ----------------------------------------------------------------------------
float4 PS_SampleFocusMeter(VSOut inp) : SV_Target0
{
    // 1. Center 3x3 median spot-focus meter (Photo Mode L3)
    float2 c    = float2(0.5, 0.5);
    float2 step = gRcpFullSize * 2.0;

    float d[9];
    int idx = 0;
    [unroll]
    for (int oy = -1; oy <= 1; ++oy)
    {
        [unroll]
        for (int ox = -1; ox <= 1; ++ox)
        {
            float rawZ = gLinearZ.SampleLevel(gPointClamp, c + float2(float(ox), float(oy)) * step, 0).r;
            d[idx++] = (rawZ > 0.001 && rawZ < 1e7) ? clamp(rawZ, 0.05, 10000.0) : 10000.0;
        }
    }

    // Exact 9-element bubble/insertion sort up to median (element 4); runs on a single pixel.
    [unroll]
    for (int i = 0; i < 5; ++i)
    {
        [unroll]
        for (int j = i + 1; j < 9; ++j)
        {
            float lo = min(d[i], d[j]);
            float hi = max(d[i], d[j]);
            d[i] = lo;
            d[j] = hi;
        }
    }
    float centerMedian = d[4];

    // 2. 5x5 Car-Bounded Surface AF:
    //    Samples strictly inside gAfUvRect (projected 3D player-car OBB in driving/exit/crashes,
    //    or Hideout hero framing box) and rejects any tap outside gAfZRange (foreground road,
    //    barriers, sparks, background walls/sky/signs). Returns -1.0 when occluded (0 valid taps)
    //    so CPU holds the known car distance instead of hunting into the background.
    float zGrid[25];
    uint validCount = 0U;
    uint gIdx = 0U;
    [unroll]
    for (uint gy = 0U; gy < 5U; ++gy)
    {
        float ty = 0.12 + float(gy) * 0.19;
        float v  = lerp(gAfUvRect.y, gAfUvRect.w, ty);
        [unroll]
        for (uint gx = 0U; gx < 5U; ++gx)
        {
            float tx = 0.12 + float(gx) * 0.19;
            float u  = lerp(gAfUvRect.x, gAfUvRect.z, tx);
            float rawZ = gLinearZ.SampleLevel(gPointClamp, float2(u, v), 0).r;
            bool ok = (rawZ >= gAfZRange.x && rawZ <= gAfZRange.y);
            zGrid[gIdx++] = ok ? rawZ : 100000.0;
            validCount += ok ? 1U : 0U;
        }
    }

    // Partial selection sort of the 11 nearest samples (indices 0..10) on 1 single pixel
    [loop]
    for (uint a = 0U; a < 11U; ++a)
    {
        [loop]
        for (uint b = a + 1U; b < 25U; ++b)
        {
            float lo = min(zGrid[a], zGrid[b]);
            float hi = max(zGrid[a], zGrid[b]);
            zGrid[a] = lo;
            zGrid[b] = hi;
        }
    }

    float zoneAf = -1.0;
    if (validCount >= 5U)
    {
        // Select the configured percentile band (gAfZRange.z: ~0.14 on full-car Garage views so a pointed
        // 3/4 front nose/badge/headlight isn't skipped by the larger cabin/door area, ~0.30 on car-OBB
        // Exit/Crash shots and macro rim close-ups).
        uint k = clamp(uint(float(validCount) * gAfZRange.z), 1U, 9U);
        k = min(k, validCount - 2U);
        zoneAf = (zGrid[k - 1U] + zGrid[k] + zGrid[k + 1U]) * (1.0 / 3.0);
    }
    else if (validCount >= 3U)
    {
        zoneAf = (zGrid[0] + zGrid[1] + zGrid[2]) * (1.0 / 3.0);
    }
    else if (validCount >= 1U)
    {
        zoneAf = zGrid[0];
    }

    // 3. Coarse 12x8 full-screen minimum depth scan on 1 single thread (~2 us) so deep-focus gameplay
    //    frames know actual closest foreground geometry instead of assuming an object at 0.15 m.
    float minSceneZ = 10000.0;
    [loop]
    for (uint sy = 0U; sy < 8U; ++sy)
    {
        float sv = (float(sy) + 0.5) * (1.0 / 8.0);
        [unroll]
        for (uint sx = 0U; sx < 12U; ++sx)
        {
            float su = (float(sx) + 0.5) * (1.0 / 12.0);
            float sz = gLinearZ.SampleLevel(gPointClamp, float2(su, sv), 0).r;
            if (sz > 0.05 && sz < 10000.0)
            {
                minSceneZ = min(minSceneZ, sz);
            }
        }
    }

    return float4(centerMedian, zoneAf, minSceneZ, 0.0);
}
)HLSL";

} // namespace ru::display::dof_detail
