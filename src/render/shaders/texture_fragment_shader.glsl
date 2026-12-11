varying vec2 vTexCoord;
uniform sampler2D uTexture;
uniform float uAlpha;
uniform float uSwizzle;
uniform float uHasAlpha;
uniform float uColorConvert;
uniform mat3 uColorMatrix;
uniform int uSrcTf;
uniform float uSrcPower;
uniform int uDstTf;
uniform float uDstPower;

vec3 srgbToLinear(vec3 c) {
    vec3 low = c / 12.92;
    vec3 high = pow((c + 0.055) / 1.055, vec3(2.4));
    return mix(high, low, step(c, vec3(0.04045)));
}

vec3 linearToSrgb(vec3 c) {
    vec3 low = c * 12.92;
    vec3 high = 1.055 * pow(max(c, vec3(0.0031308)), vec3(1.0 / 2.4)) - 0.055;
    return mix(high, low, step(c, vec3(0.0031308)));
}

vec3 safePow(vec3 c, float p) {
    return pow(max(c, vec3(1e-7)), vec3(p)) * step(vec3(1e-7), c);
}

vec3 applyEotf(vec3 c, int tf, float power) {
    c = max(c, vec3(0.0));
    if (tf == 0)
        return srgbToLinear(c);
    if (tf == 1)
        return safePow(c, 2.2);
    if (tf == 2)
        return c;
    return safePow(c, power);
}

vec3 applyInvEotf(vec3 c, int tf, float power) {
    c = clamp(c, 0.0, 1.0);
    if (tf == 0)
        return linearToSrgb(c);
    if (tf == 1)
        return safePow(c, 1.0 / 2.2);
    if (tf == 2)
        return c;
    return safePow(c, 1.0 / power);
}

void shade() {
    vec4 texel = texture2D(uTexture, vTexCoord);
    vec3 rgb = mix(texel.rgb, texel.bgr, uSwizzle);
    float a = mix(1.0, texel.a, uHasAlpha);
    if (uColorConvert > 0.5) {
        vec3 straight = a > 1e-5 ? rgb / a : vec3(0.0);
        vec3 linear = applyEotf(straight, uSrcTf, uSrcPower);
        vec3 dst = applyInvEotf(uColorMatrix * linear, uDstTf, uDstPower);
        rgb = dst * a;
    }
    gl_FragColor = vec4(rgb, a) * uAlpha;
}
