float ClampDepth(float d) {
    return (d > 0.001 && d < 65000.0) ? d : 65000.0;
}
