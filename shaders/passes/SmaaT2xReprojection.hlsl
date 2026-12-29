Texture2D<float4> currColorTex : register(t0);
Texture2D<float4> prevColorTex : register(t1);
Texture2D<float2> mvTex        : register(t2);
Texture2D<float>  depthTex     : register(t3);
Texture2D<float>  reactiveTex  : register(t4);
SamplerState      linearClamp  : register(s0);

cbuffer SmaaT2xParams : register(b1)
{
    float4 reprojX;
    float4 reprojY;
    float4 reprojZ;
    float4 reprojW;
    float2 rcpFrame;
    float2 frameSize;
    float  maxBlendWeight;
    uint   useReactiveMask;
    float2 pad;
};

struct PSInput
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

struct Cross5 {
    float4 curr;
    float3 mn;
    float3 mx;
    float3 lap;
};

Cross5 LoadCross5(int2 px, int2 maxPx)
{
    int2 cpx = clamp(px, int2(1, 1), max(maxPx - int2(1, 1), int2(1, 1)));
    Cross5 c;
    c.curr   = currColorTex.Load(int3(px, 0));
    float3 cL = currColorTex.Load(int3(cpx, 0), int2(-1,  0)).rgb;
    float3 cR = currColorTex.Load(int3(cpx, 0), int2( 1,  0)).rgb;
    float3 cT = currColorTex.Load(int3(cpx, 0), int2( 0, -1)).rgb;
    float3 cB = currColorTex.Load(int3(cpx, 0), int2( 0,  1)).rgb;
    c.mn     = min(c.curr.rgb, min(min(cL, cR), min(cT, cB)));
    c.mx     = max(c.curr.rgb, max(max(cL, cR), max(cT, cB)));
    c.lap    = c.curr.rgb - 0.25 * (cL + cR + cT + cB);
    return c;
}

float4 BlendTemporalHistory(Cross5 c, float3 prevRgb, float baseWeight)
{
    float3 clamped = clamp(prevRgb, c.mn, c.mx);
    // Branchless dual-gated rejection taper: holds exact 0.50 RGSS FIR weight whenever history
    // lies inside the hull or within 8-bit quantization noise (~4/255), tapering smoothly to crisp
    // SMAA 1x on moving objects and disocclusions so rejected pixels never smear hull extrema.
    float3 ex   = abs(prevRgb - clamped);
    float  ae   = max(ex.x, max(ex.y, ex.z));
    float  span = max(c.mx.x - c.mn.x, max(c.mx.y - c.mn.y, c.mx.z - c.mn.z));
    float  relR = saturate(ae / (0.75 * span + 1e-4));
    float  absR = saturate((ae - 0.015) * (1.0 / 0.065));
    return float4(lerp(c.curr.rgb, clamped, baseWeight * (1.0 - relR * absR)), c.curr.a);
}

float3 ApplyFractionalUnsharp(float3 prevRgb, float3 lap, float2 rUV)
{
    float2 f    = frac(rUV * frameSize - 0.5);
    float  blur = f.x * (1.0 - f.x) + f.y * (1.0 - f.y);
    return saturate(prevRgb + lap * (0.35 * blur));
}

float4 ResolveMv(PSInput input, const bool isRevZ)
{
    int2   maxPx = max(int2(frameSize) - int2(1, 1), int2(1, 1));
    int2   px    = clamp(int2(input.pos.xy), int2(0, 0), maxPx);
    Cross5 c     = LoadCross5(px, maxPx);

    // 3x3 closest-depth velocity dilation (2x GatherRed + 2x corner Load)
    // matching Frostbite reverse/forward depth convention.
    float2 uv0 = input.uv - 0.5 * rcpFrame;
    float4 g0  = depthTex.GatherRed(linearClamp, uv0);
    float4 g1  = depthTex.GatherRed(linearClamp, uv0, int2(1, 1));
    float  dTR = depthTex.Load(int3(min(px.x + 1, maxPx.x), max(px.y - 1, 0), 0));
    float  dBL = depthTex.Load(int3(max(px.x - 1, 0), min(px.y + 1, maxPx.y), 0));

    float bestD = isRevZ
        ? max(max(max(g0.y, g0.w), max(g0.z, dTR)), max(max(g0.x, g1.z), max(dBL, max(g1.x, g1.y))))
        : min(min(min(g0.y, g0.w), min(g0.z, dTR)), min(min(g0.x, g1.z), min(dBL, min(g1.x, g1.y))));
    int2 bestOff = int2(0, 0);
    [branch]
    if (bestD != g0.y)
    {
        if (g0.w == bestD)      { bestOff = int2(-1, -1); }
        else if (g0.z == bestD) { bestOff = int2( 0, -1); }
        else if (dTR  == bestD) { bestOff = int2( 1, -1); }
        else if (g0.x == bestD) { bestOff = int2(-1,  0); }
        else if (g1.z == bestD) { bestOff = int2( 1,  0); }
        else if (dBL  == bestD) { bestOff = int2(-1,  1); }
        else if (g1.x == bestD) { bestOff = int2( 0,  1); }
        else if (g1.y == bestD) { bestOff = int2( 1,  1); }
    }

    int2   bestPx    = clamp(px + bestOff, int2(0, 0), maxPx);
    float2 dilatedMV = mvTex.Load(int3(bestPx, 0)).xy;
    float2 rUV       = input.uv + dilatedMV;
    float3 prevRgb   = ApplyFractionalUnsharp(prevColorTex.SampleLevel(linearClamp, rUV, 0.0).rgb, c.lap, rUV);

    float valid = all(rUV >= 0.0 && rUV <= 1.0) ? maxBlendWeight : 0.0;
#if USE_REACTIVE
    valid *= saturate(1.0 - reactiveTex.SampleLevel(linearClamp, input.uv, 0.0).x);
#endif
    return BlendTemporalHistory(c, prevRgb, valid);
}

float4 main_mv_stdz(PSInput input) : SV_Target { return ResolveMv(input, false); }
float4 main_mv_revz(PSInput input) : SV_Target { return ResolveMv(input, true); }

float4 ResolveMoving(PSInput input, const bool isRevZ)
{
    int2   maxPx = max(int2(frameSize) - int2(1, 1), int2(1, 1));
    int2   px    = clamp(int2(input.pos.xy), int2(0, 0), maxPx);
    Cross5 c     = LoadCross5(px, maxPx);

    float2 uv0 = input.uv - 0.5 * rcpFrame;
    float4 g0  = depthTex.GatherRed(linearClamp, uv0);
    float4 g1  = depthTex.GatherRed(linearClamp, uv0, int2(1, 1));
    float  bestD = isRevZ
        ? max(max(max(g0.x, g0.y), max(g0.z, g0.w)), max(max(g1.x, g1.y), g1.z))
        : min(min(min(g0.x, g0.y), min(g0.z, g0.w)), min(min(g1.x, g1.y), g1.z));

    // Pre-baked uv -> prevUvW projection (3 mad + 1 rcp).
    float3 p       = mad(bestD, reprojZ.xyz, mad(input.uv.x, reprojX.xyz, mad(input.uv.y, reprojY.xyz, reprojW.xyz)));
    float2 rUV     = p.xy / max(p.z, 1e-6);
    float3 prevRgb = ApplyFractionalUnsharp(prevColorTex.SampleLevel(linearClamp, rUV, 0.0).rgb, c.lap, rUV);
    float  valid   = (p.z > 1e-6 && all(rUV >= 0.0 && rUV <= 1.0)) ? maxBlendWeight : 0.0;
    return BlendTemporalHistory(c, prevRgb, valid);
}

float4 main_moving_stdz(PSInput input) : SV_Target { return ResolveMoving(input, false); }
float4 main_moving_revz(PSInput input) : SV_Target { return ResolveMoving(input, true); }

float4 main_static(PSInput input) : SV_Target
{
    int2   maxPx   = max(int2(frameSize) - int2(1, 1), int2(1, 1));
    int2   px      = clamp(int2(input.pos.xy), int2(0, 0), maxPx);
    Cross5 c       = LoadCross5(px, maxPx);
    float3 prevRgb = prevColorTex.Load(int3(px, 0)).rgb;
    return BlendTemporalHistory(c, prevRgb, maxBlendWeight);
}
