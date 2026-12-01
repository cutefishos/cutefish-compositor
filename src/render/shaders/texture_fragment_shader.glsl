varying vec2 vTexCoord;
uniform sampler2D uTexture;
uniform float uAlpha;
uniform float uSwizzle;
uniform float uHasAlpha;

uniform float uCrystalBackgroundOpacity;

uniform vec2 uCrystalTexel;

vec3 crystalColor(vec4 texel) {
    return texel.rgb / max(mix(1.0, texel.a, uHasAlpha), 0.0001);
}

float crystalDifference(vec3 center, vec2 offset) {
    vec3 delta = abs(center - crystalColor(texture2D(uTexture,
                                      vTexCoord + offset * uCrystalTexel)));
    return max(max(delta.r, delta.g), delta.b);
}

float crystalBackgroundMask(vec4 texel) {
    // Every neutral background is eligible, regardless of corner colours.
    // Keep colour and dense image detail opaque; no semantic RGB separation
    // is available when a client has flattened media into its window buffer.
    vec3 center = crystalColor(texel);
    float chroma = max(max(center.r, center.g), center.b)
                 - min(min(center.r, center.g), center.b);
    float neutral = 1.0 - smoothstep(0.035, 0.12, chroma);
    if (neutral <= 0.0)
        return 0.0;
    float detail = smoothstep(0.055, 0.15, crystalDifference(center, vec2(2.5, 0.0)));
    detail += smoothstep(0.055, 0.15, crystalDifference(center, vec2(-2.5, 0.0)));
    detail += smoothstep(0.055, 0.15, crystalDifference(center, vec2(0.0, 2.5)));
    detail += smoothstep(0.055, 0.15, crystalDifference(center, vec2(0.0, -2.5)));
    detail += smoothstep(0.055, 0.15, crystalDifference(center, vec2(7.5, 5.5)));
    detail += smoothstep(0.055, 0.15, crystalDifference(center, vec2(-7.5, -5.5)));
    detail += smoothstep(0.055, 0.15, crystalDifference(center, vec2(7.5, -5.5)));
    detail += smoothstep(0.055, 0.15, crystalDifference(center, vec2(-7.5, 5.5)));
    return neutral * (1.0 - smoothstep(0.55, 0.80, detail / 8.0));
}

void shade() {
    vec4 texel = texture2D(uTexture, vTexCoord);
    vec3 rgb = mix(texel.rgb, texel.bgr, uSwizzle);
    float a = mix(1.0, texel.a, uHasAlpha);
    float opacity = 1.0;
    if (uCrystalBackgroundOpacity < 1.0)
        opacity = mix(1.0, uCrystalBackgroundOpacity, crystalBackgroundMask(texel));
    gl_FragColor = vec4(rgb, a) * (uAlpha * opacity);
}
