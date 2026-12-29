// Fused 64^3 3D LUT Gran Turismo 7 (Rec.2020 GTToneMappingCurveV2) & AgX Combine Pass.
// Compute shaders bake exact analytic GT7 / AgX + Frostbite's 32^3 Color Grading LUT into
// a 64^3 R10G10B10A2_UNORM (or RGBA8_UNORM fallback) 3D LUT; pixel shaders perform a single
// log2 shaper + trilinear 3D lookup (~25 DXBC slots, 3 SFU ops for tonemapping).

Texture2D<float4> gMainTex       : register(t0);
Texture2D<float4> gBloomTex      : register(t1);
Texture3D<float4> gColorLutTex   : register(t2); // CS: Frostbite 32^3 LUT | PS: baked 64^3 fused LUT
Texture2D<float4> gFilmGrainTex  : register(t3);
Texture2D<float4> gDistortionTex : register(t4);
Texture2D<float4> gIronsightsTex : register(t5);

RWTexture3D<unorm float4> gOutLut3D : register(u0);

SamplerState gMainSampler  : register(s0);
SamplerState gLinearClamp  : register(s1);
SamplerState gGrainSampler : register(s2);

cbuffer TonemapCombineParams : register(b0)
{
    float3 gBloomScale;
    float  gColorScale;

    float4 gVignetteScaleOffset;

    float4 gShaperParams; // x = eps, y = hMax, z = coordScale, w = coordBias

    float  gVignetteInvExp;
    float  gChromoScale;
    float  gChromoOffsetU;
    uint   gFlags;

    float4 gDistortionScaleOffset;

    float  gIronsightsFade;
    float  gIronsightsInvHdrComp;
    float  gPad0;
    float  gPad1;

    float3 gFilmGrainColorScale;
    float  gPad2;

    float4 gFilmGrainScaleOffset;
};

cbuffer TonemapBakeParams : register(b1)
{
    uint   gLutDim;
    uint   gUseColorGrading;
    float  gBakeShaperEps;
    float  gBakeLogLo;

    float  gBakeLogSpan;
    float3 gBakePad;
};

static const uint FLAG_BLOOM          = 1u << 0;
static const uint FLAG_COLOR_GRADING  = 1u << 1;
static const uint FLAG_FILM_GRAIN     = 1u << 2;
static const uint FLAG_CHROMO         = 1u << 3;
static const uint FLAG_DISTORTION     = 1u << 4;
static const uint FLAG_IRONSIGHTS_DOF = 1u << 5;

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

// ============================================================================
// Exact Analytic GT7 & AgX Operators (Executed in 64^3 Compute Bake)
// ============================================================================

float3 Rec709ToRec2020(float3 c)
{
    return float3(
        dot(c, float3(0.6274038959, 0.3292830384, 0.0433130657)),
        dot(c, float3(0.0690972894, 0.9195403951, 0.0113623156)),
        dot(c, float3(0.0163914389, 0.0880133079, 0.8955952532))
    );
}

float3 Rec2020ToRec709(float3 c)
{
    return float3(
        dot(c, float3( 1.6604910021, -0.5876411388, -0.0728498633)),
        dot(c, float3(-0.1245504745,  1.1328998971, -0.0083494226)),
        dot(c, float3(-0.0181507634, -0.1005788980,  1.1187296614))
    );
}

// GTToneMappingCurveV2 tuned for NFS Rivals (peak = 2.5 = 250 nits,
// alpha = 0.005, linearSection = 0.22, midPoint = 0.538, toeStrength = 1.07, pure gamma 2.2 OETF).
// Toe 1.07 cancels pure gamma 2.2's dark-end lift vs vanilla sqrt so night shadows match Default,
// while keeping wide highlight headroom (x_clip = 10.9411 fb = HDR 5.82 @ 1.88x gain).
float EvaluateGt7CurveV2(float x)
{
    if (x <= 0.0)
    {
        return 0.0;
    }
    if (x < 0.55)
    {
        float ratio     = x * (1.0 / 0.538);
        float t         = saturate(ratio);
        float wLinear   = t * t * (3.0 - 2.0 * t);
        float toeMapped = 0.538 * pow(max(ratio, 1e-30), 1.07);
        return lerp(toeMapped, x, wLinear);
    }
    // k = 0.7839195980, kA = 2.5097989950, kB = -2.5947312277, kC = -0.5102564103
    return 2.5097989950 - 2.5947312277 * exp(x * -0.5102564103);
}

float3 ApplyGt7TonemapSdr(float3 hdrRec709)
{
    static const float kExposureGain = 1.88;
    static const float kPeakFb       = 2.5;
    static const float kSdrScale     = 0.4; // 1.0 / 2.5

    float3 rgb2020 = max(Rec709ToRec2020(max(hdrRec709, 0.0) * kExposureGain), 0.0);
    float3 mapped2020 = float3(
        EvaluateGt7CurveV2(rgb2020.r),
        EvaluateGt7CurveV2(rgb2020.g),
        EvaluateGt7CurveV2(rgb2020.b)
    );
    float3 sdr2020 = min(mapped2020, kPeakFb) * kSdrScale;
    float3 cl      = saturate(Rec2020ToRec709(sdr2020));
    return (cl > 0.0) ? pow(max(cl, 1e-30), 1.0 / 2.2) : 0.0;
}

// AgX (Troy Sobotka inset/outset gamut transform + analytic log2 sigmoid) tuned for NFS Rivals:
//   minEV = -11.5, maxEV = +2.8 (white clip @ HDR 6.96), pivot MiddleGray = 0.25 -> 0.468,
//   slope = 1.88, toePower = 1.25, shoulderPower = 2.60. Row-normalized matrices (exact D65 white).
float EvaluateAgxSigmoid(float v)
{
    static const float kMinEv    = -11.5;
    static const float kMaxEv    =  2.8;
    static const float kInvSpan  =  0.0699300699; // 1 / 14.3
    static const float kX0       =  0.6643356643; // (log2(0.25) - minEV) / 14.3
    static const float kY0       =  0.468;
    static const float kSlope    =  1.88;
    static const float kToeDen   =  4.0170940171; // slope / y0
    static const float kPToe     =  1.25;
    static const float kInvPToe  =  0.8;          // 1 / 1.25
    static const float kShdDen   =  3.5338345865; // slope / (1 - y0)
    static const float kPShd     =  2.60;
    static const float kInvPShd  =  0.3846153846; // 1 / 2.60
    static const float kLo       =  0.0870041327;
    static const float kInvRange =  1.2185251327; // 1 / (hi - lo)

    float lv = clamp(log2(max(v, 1e-10)), kMinEv, kMaxEv);
    float x  = (lv - kMinEv) * kInvSpan;
    float y;
    if (x < kX0)
    {
        float dx = kX0 - x;
        float d  = dx * kToeDen;
        float p  = (d > 0.0) ? pow(max(d, 1e-30), kPToe) : 0.0;
        y = kY0 - (kSlope * dx) * pow(1.0 + p, -kInvPToe);
    }
    else
    {
        float dx = x - kX0;
        float d  = dx * kShdDen;
        float p  = (d > 0.0) ? pow(max(d, 1e-30), kPShd) : 0.0;
        y = kY0 + (kSlope * dx) * pow(1.0 + p, -kInvPShd);
    }
    return saturate((y - kLo) * kInvRange);
}

float3 ApplyAgxTonemapSdr(float3 hdrRec709)
{
    float3 c = max(hdrRec709, 0.0);
    float3 inset = float3(
        dot(c, float3(0.8423641575, 0.0784229025, 0.0792129399)),
        dot(c, float3(0.0423298082, 0.8785011356, 0.0791690562)),
        dot(c, float3(0.0423776793, 0.0784373471, 0.8791849736))
    );
    float3 sig = float3(
        EvaluateAgxSigmoid(inset.r),
        EvaluateAgxSigmoid(inset.g),
        EvaluateAgxSigmoid(inset.b)
    );
    float3 outset = float3(
        dot(sig, float3( 1.1970422683, -0.0980172550, -0.0990250133)),
        dot(sig, float3(-0.0529040673,  1.1518605166, -0.0989564493)),
        dot(sig, float3(-0.0529788612, -0.0980398231,  1.1510186844))
    );
    return saturate(outset);
}

float3 InvertLogShaper(uint3 dtid)
{
    float3 u = float3(dtid) / float(gLutDim - 1u);
    return max(exp2(gBakeLogLo + u * gBakeLogSpan) - gBakeShaperEps, 0.0);
}

[numthreads(4, 4, 4)]
void CS_BakeGt7Lut(uint3 dtid : SV_DispatchThreadID)
{
    if (any(dtid >= gLutDim))
    {
        return;
    }
    float3 hdr = InvertLogShaper(dtid);
    float3 ldr = ApplyGt7TonemapSdr(hdr);
    if (gUseColorGrading != 0u)
    {
        ldr = gColorLutTex.SampleLevel(gLinearClamp, ldr * 0.96875 + 0.015625, 0).rgb;
    }
    gOutLut3D[dtid] = float4(ldr, 1.0);
}

[numthreads(4, 4, 4)]
void CS_BakeAgxLut(uint3 dtid : SV_DispatchThreadID)
{
    if (any(dtid >= gLutDim))
    {
        return;
    }
    float3 hdr = InvertLogShaper(dtid);
    float3 ldr = ApplyAgxTonemapSdr(hdr);
    if (gUseColorGrading != 0u)
    {
        ldr = gColorLutTex.SampleLevel(gLinearClamp, ldr * 0.96875 + 0.015625, 0).rgb;
    }
    gOutLut3D[dtid] = float4(ldr, 1.0);
}

// ============================================================================
// Fullscreen Combine Pixel Shaders (Shared by GT7 and AgX via Fused 64^3 LUT)
// ============================================================================

float3 SampleFusedTonemapLut(float3 hdr)
{
    float3 lutCoord = log2(clamp(hdr, 0.0, gShaperParams.y) + gShaperParams.x) * gShaperParams.z + gShaperParams.w;
    return gColorLutTex.SampleLevel(gLinearClamp, lutCoord, 0).rgb;
}

// Static branch-free fast path for steady-state gameplay (Bloom + [Fused ColorGrading] + FilmGrain).
float4 PS_TonemapFusedFast07(VSOut input) : SV_Target0
{
    float2 uv   = input.uv;
    float2 vPos = uv * gVignetteScaleOffset.xy + gVignetteScaleOffset.zw;
    float  vRad = max(1.0 - dot(vPos, vPos), 0.0);
    float  vig  = (vRad > 0.0) ? pow(vRad, gVignetteInvExp) : 0.0;

    float3 color = gMainTex.SampleLevel(gMainSampler, uv, 0).rgb;
    float3 bloom = gBloomTex.SampleLevel(gLinearClamp, uv, 0).rgb;
    float3 hdr   = (color + bloom * gBloomScale) * (gColorScale * vig);

    float3 ldr = SampleFusedTonemapLut(hdr);

    float2 gUv = uv * gFilmGrainScaleOffset.xy + gFilmGrainScaleOffset.zw;
    float  n   = gFilmGrainTex.SampleLevel(gGrainSampler, gUv, 0).r - 0.5;
    ldr += n * gFilmGrainColorScale;

    return float4(ldr, dot(ldr, float3(0.299, 0.587, 0.114)));
}

// Full-feature path for optional Distortion, Chromostereopsis, Ironsights DoF, or disabled Bloom/Grain.
float4 PS_TonemapFusedUber(VSOut input) : SV_Target0
{
    float2 uv  = input.uv;
    float2 uvD = uv;

    if ((gFlags & FLAG_DISTORTION) != 0u)
    {
        float2 dist = gDistortionTex.SampleLevel(gLinearClamp, uv, 0).xy;
        uvD += dist * gDistortionScaleOffset.xy + gDistortionScaleOffset.zw;
    }

    float gShift = 0.0;
    float bShift = 0.0;
    if ((gFlags & FLAG_CHROMO) != 0u)
    {
        float2 fromCenter = uvD - 0.5;
        gShift = gMainTex.SampleLevel(gMainSampler, uvD + fromCenter * gChromoOffsetU, 0).g;
        bShift = gMainTex.SampleLevel(gMainSampler, uvD - fromCenter * gChromoOffsetU, 0).b;
    }

    float3 color = gMainTex.SampleLevel(gMainSampler, uvD, 0).rgb;
    float3 bloom = float3(0.0, 0.0, 0.0);
    if ((gFlags & FLAG_BLOOM) != 0u)
    {
        bloom = gBloomTex.SampleLevel(gLinearClamp, uvD, 0).rgb;
    }

    if ((gFlags & FLAG_IRONSIGHTS_DOF) != 0u)
    {
        float4 isDof = gIronsightsTex.SampleLevel(gLinearClamp, uv, 0);
        float3 isHdr = (isDof.rgb * isDof.rgb) * gIronsightsInvHdrComp;
        float  isW   = isDof.a * gIronsightsFade;
        color = lerp(color, isHdr, isW);
    }

    if ((gFlags & FLAG_CHROMO) != 0u)
    {
        color.g = lerp(color.g, gShift, gChromoScale);
        color.b = lerp(color.b, bShift, gChromoScale);
    }

    float2 vPos = uv * gVignetteScaleOffset.xy + gVignetteScaleOffset.zw;
    float  vRad = max(1.0 - dot(vPos, vPos), 0.0);
    float  vig  = (vRad > 0.0) ? pow(vRad, gVignetteInvExp) : 0.0;
    float3 hdr  = (color + bloom * gBloomScale) * (gColorScale * vig);

    float3 ldr = SampleFusedTonemapLut(hdr);

    if ((gFlags & FLAG_FILM_GRAIN) != 0u)
    {
        float2 gUv = uv * gFilmGrainScaleOffset.xy + gFilmGrainScaleOffset.zw;
        float  n   = gFilmGrainTex.SampleLevel(gGrainSampler, gUv, 0).r - 0.5;
        ldr += n * gFilmGrainColorScale;
    }

    return float4(ldr, dot(ldr, float3(0.299, 0.587, 0.114)));
}
