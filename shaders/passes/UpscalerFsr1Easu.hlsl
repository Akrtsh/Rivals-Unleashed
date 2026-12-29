Texture2D<float4> g_srcTex : register(t0);
SamplerState g_linearClamp : register(s0);

cbuffer EasuParams : register(b0)
{
    float4 g_con0;
    float4 g_con1;
    float4 g_con2;
    float4 g_con3;
    uint2  g_srcDims;
    uint2  g_dstDims;
};

float EasuLuma(float3 rgb)
{
    return dot(rgb, float3(0.299f, 0.587f, 0.114f));
}

void EasuSet(
    inout float2 dir,
    inout float len,
    float2 pp,
    bool biS, bool biT, bool biU, bool biV,
    float lA, float lB, float lC, float lD, float lE)
{
    float w = 0.0f;
    if (biS) w = (1.0f - pp.x) * (1.0f - pp.y);
    if (biT) w = pp.x * (1.0f - pp.y);
    if (biU) w = (1.0f - pp.x) * pp.y;
    if (biV) w = pp.x * pp.y;

    float dc = lD - lC;
    float cb = lC - lB;
    float lenX = max(abs(dc), abs(cb));
    lenX = (lenX > 1e-5f) ? rcp(lenX) : 0.0f;
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = saturate(abs(dirX) * lenX);
    lenX *= lenX;
    len += lenX * w;

    float ec = lE - lC;
    float ca = lC - lA;
    float lenY = max(abs(ec), abs(ca));
    lenY = (lenY > 1e-5f) ? rcp(lenY) : 0.0f;
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = saturate(abs(dirY) * lenY);
    lenY *= lenY;
    len += lenY * w;
}

void EasuTap(
    inout float3 aC,
    inout float aW,
    float2 off,
    float2 dir,
    float2 len,
    float lob,
    float clp,
    float3 c)
{
    float2 v;
    v.x = (off.x * dir.x) + (off.y * dir.y);
    v.y = (off.x * -dir.y) + (off.y * dir.x);
    v *= len;
    float d2 = min(dot(v, v), clp);
    float wB = (2.0f / 5.0f) * d2 - 1.0f;
    float wA = lob * d2 - 1.0f;
    wB *= wB;
    wA *= wA;
    wB = (25.0f / 16.0f) * wB - (25.0f / 16.0f - 1.0f);
    float w = wB * wA;
    aC += c * w;
    aW += w;
}

float4 EvalEasu(
    float2 pp,
    float3 bC, float3 cC, float3 eC, float3 fC,
    float3 gC, float3 hC, float3 iC, float3 jC,
    float3 kC, float3 lC, float3 nC, float3 oC,
    float bL, float cL, float eL, float fL,
    float gL, float hL, float iL, float jL,
    float kL, float lL, float nL, float oL)
{
    float2 dir = float2(0.0f, 0.0f);
    float len = 0.0f;
    EasuSet(dir, len, pp, true,  false, false, false, bL, eL, fL, gL, jL);
    EasuSet(dir, len, pp, false, true,  false, false, cL, fL, gL, hL, kL);
    EasuSet(dir, len, pp, false, false, true,  false, fL, iL, jL, kL, nL);
    EasuSet(dir, len, pp, false, false, false, true,  gL, jL, kL, lL, oL);

    float dirR = dot(dir, dir);
    bool zro = dirR < (1.0f / 32768.0f);
    dirR = zro ? 1.0f : rsqrt(dirR);
    dir = zro ? float2(1.0f, 0.0f) : (dir * dirR);

    len = len * 0.5f;
    len *= len;
    float stretch = (dir.x * dir.x + dir.y * dir.y) * rcp(max(abs(dir.x), abs(dir.y)));
    float2 len2 = float2(1.0f + (stretch - 1.0f) * len, 1.0f - 0.5f * len);
    float lob = 0.5f + ((1.0f / 4.0f - 0.04f) - 0.5f) * len;
    float clp = rcp(lob);

    float3 min4 = min(min(fC, gC), min(jC, kC));
    float3 max4 = max(max(fC, gC), max(jC, kC));

    float3 aC = 0.0f;
    float aW = 0.0f;
    EasuTap(aC, aW, float2( 0.0f, -1.0f) - pp, dir, len2, lob, clp, bC);
    EasuTap(aC, aW, float2( 1.0f, -1.0f) - pp, dir, len2, lob, clp, cC);
    EasuTap(aC, aW, float2(-1.0f,  1.0f) - pp, dir, len2, lob, clp, iC);
    EasuTap(aC, aW, float2( 0.0f,  1.0f) - pp, dir, len2, lob, clp, jC);
    EasuTap(aC, aW, float2( 0.0f,  0.0f) - pp, dir, len2, lob, clp, fC);
    EasuTap(aC, aW, float2(-1.0f,  0.0f) - pp, dir, len2, lob, clp, eC);
    EasuTap(aC, aW, float2( 1.0f,  1.0f) - pp, dir, len2, lob, clp, kC);
    EasuTap(aC, aW, float2( 2.0f,  1.0f) - pp, dir, len2, lob, clp, lC);
    EasuTap(aC, aW, float2( 2.0f,  0.0f) - pp, dir, len2, lob, clp, hC);
    EasuTap(aC, aW, float2( 1.0f,  0.0f) - pp, dir, len2, lob, clp, gC);
    EasuTap(aC, aW, float2( 1.0f,  2.0f) - pp, dir, len2, lob, clp, oC);
    EasuTap(aC, aW, float2( 0.0f,  2.0f) - pp, dir, len2, lob, clp, nC);

    float3 outRgb = saturate(clamp(aC * rcp(max(aW, 1e-5f)), min4, max4));
    return float4(outRgb, EasuLuma(outRgb));
}

float4 PS_Fsr1Easu(float4 pos : SV_Position) : SV_Target0
{
    float2 pp = floor(pos.xy) * g_con0.xy + g_con0.zw;
    float2 fp = floor(pp);
    pp -= fp;

    float2 p0 = fp * g_con1.xy + g_con1.zw;
    float2 p1 = p0 + g_con2.xy;
    float2 p2 = p0 + g_con2.zw;

    // 12-tap neighborhood: 6 gathers (ijfe, klhg) + 4 direct Loads (b, c, n, o).
    float4 ijfeR = g_srcTex.GatherRed(g_linearClamp, p1);
    float4 ijfeG = g_srcTex.GatherGreen(g_linearClamp, p1);
    float4 ijfeB = g_srcTex.GatherBlue(g_linearClamp, p1);
    float4 klhgR = g_srcTex.GatherRed(g_linearClamp, p2);
    float4 klhgG = g_srcTex.GatherGreen(g_linearClamp, p2);
    float4 klhgB = g_srcTex.GatherBlue(g_linearClamp, p2);

    int2 srcMax = int2((int)g_srcDims.x - 1, (int)g_srcDims.y - 1);
    int2 fpi = int2(fp);
    int2 coordB = clamp(fpi + int2(0, -1), int2(0, 0), srcMax);
    int2 coordC = clamp(fpi + int2(1, -1), int2(0, 0), srcMax);
    int2 coordN = clamp(fpi + int2(0,  2), int2(0, 0), srcMax);
    int2 coordO = clamp(fpi + int2(1,  2), int2(0, 0), srcMax);

    float3 bC = g_srcTex.Load(int3(coordB, 0)).rgb;
    float3 cC = g_srcTex.Load(int3(coordC, 0)).rgb;
    float3 eC = float3(ijfeR.w, ijfeG.w, ijfeB.w);
    float3 fC = float3(ijfeR.z, ijfeG.z, ijfeB.z);
    float3 gC = float3(klhgR.w, klhgG.w, klhgB.w);
    float3 hC = float3(klhgR.z, klhgG.z, klhgB.z);
    float3 iC = float3(ijfeR.x, ijfeG.x, ijfeB.x);
    float3 jC = float3(ijfeR.y, ijfeG.y, ijfeB.y);
    float3 kC = float3(klhgR.x, klhgG.x, klhgB.x);
    float3 lC = float3(klhgR.y, klhgG.y, klhgB.y);
    float3 nC = g_srcTex.Load(int3(coordN, 0)).rgb;
    float3 oC = g_srcTex.Load(int3(coordO, 0)).rgb;

    return EvalEasu(
        pp,
        bC, cC, eC, fC, gC, hC, iC, jC, kC, lC, nC, oC,
        EasuLuma(bC), EasuLuma(cC), EasuLuma(eC), EasuLuma(fC),
        EasuLuma(gC), EasuLuma(hC), EasuLuma(iC), EasuLuma(jC),
        EasuLuma(kC), EasuLuma(lC), EasuLuma(nC), EasuLuma(oC));
}
