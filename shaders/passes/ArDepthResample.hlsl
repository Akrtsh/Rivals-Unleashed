cbuffer ArDepthResampleCb : register(b0) {
    float2 invOutSize;
    float2 srcSize;
    float2 uvJitterDelta;
    int2   maxSrcTexel;
};
Texture2D<float> srcDepthTex : register(t0);
float main(float4 pos : SV_Position) : SV_Depth {
    float2 uv = pos.xy * invOutSize + uvJitterDelta;
    int2 tc = clamp(int2(uv * srcSize), int2(0, 0), maxSrcTexel);
    return srcDepthTex.Load(int3(tc, 0));
}
