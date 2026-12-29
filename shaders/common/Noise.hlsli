float RuInterleavedGradientNoise(float2 pixelPos) {
    return frac(52.9829189f * frac(dot(pixelPos, float2(0.06711056f, 0.00583715f))));
}
