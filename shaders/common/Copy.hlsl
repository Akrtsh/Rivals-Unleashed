Texture2D<float4> g_srcTex    : register(t0);
SamplerState      g_linearCmp : register(s0);

struct PsIn {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

float4 PS_Copy(PsIn input) : SV_TARGET {
    return g_srcTex.SampleLevel(g_linearCmp, input.uv, 0.0f);
}
