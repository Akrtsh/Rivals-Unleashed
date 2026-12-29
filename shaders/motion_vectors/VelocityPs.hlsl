#if DEPTH_SHELL
Texture2D<float> g_sceneDepth : register(t0);
#endif

struct PSIn {
    float4 svPos   : SV_Position;
    float3 currUvW : TEXCOORD0;
    float3 prevUvW : TEXCOORD1;
    float2 clipZW  : TEXCOORD2;
};

float2 PS_VelocityOut(PSIn input) : SV_Target0 {
#if DEPTH_SHELL
    float zUnb = (abs(input.clipZW.y) > 1e-6f) ? (input.clipZW.x / input.clipZW.y) : 2.0f;
    float dz   = abs(ddx(zUnb)) + abs(ddy(zUnb));
    float zBuf = g_sceneDepth.Load(int3(int2(input.svPos.xy), 0));
    if (asuint(zBuf) >= 0x3F7FFFEFu) {
        discard;
    }
    float tol = clamp(max(4.0e-6f, 1.5f * dz), 4.0e-6f, 1.5e-4f);
    if (abs(zUnb - zBuf) > tol) {
        discard;
    }
#endif
    if (abs(input.currUvW.z) < 1e-6f || abs(input.prevUvW.z) < 1e-6f) {
        discard;
    }
    float2 currUv = input.currUvW.xy * rcp(input.currUvW.z);
    float2 prevUv = input.prevUvW.xy * rcp(input.prevUvW.z);
    float2 mv = prevUv - currUv;
    return all(isfinite(mv)) ? clamp(mv, -8.0f, 8.0f) : float2(0.0f, 0.0f);
}
