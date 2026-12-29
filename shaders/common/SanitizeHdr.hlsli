float3 RuSanitizeHdr(float3 c, float maxVal) {
    c = (isfinite(c)) ? c : 0.0f;
    return clamp(c, 0.0f, maxVal);
}
