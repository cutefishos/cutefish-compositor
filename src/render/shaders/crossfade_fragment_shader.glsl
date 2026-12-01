varying vec2 vTexCoord;
uniform sampler2D uFromTexture;
uniform sampler2D uToTexture;
uniform vec4 uFromTransform;
uniform vec4 uToTransform;
uniform vec4 uFromBounds;
uniform vec4 uToBounds;
uniform vec4 uFlags;
uniform float uBlend;
uniform float uAlpha;

vec4 sampleLayer(sampler2D tex, vec2 uv, vec4 bounds, float swizzle, float hasAlpha) {
    if (uv.x < bounds.x || uv.y < bounds.y || uv.x > bounds.z || uv.y > bounds.w)
        return vec4(0.0);
    vec4 texel = texture2D(tex, uv);
    vec3 rgb = mix(texel.rgb, texel.bgr, swizzle);
    float a = mix(1.0, texel.a, hasAlpha);
    return vec4(rgb, a);
}

void shade() {
    vec4 fromTexel = sampleLayer(uFromTexture, vTexCoord * uFromTransform.xy + uFromTransform.zw,
                                 uFromBounds, uFlags.x, uFlags.y);
    vec4 toTexel = sampleLayer(uToTexture, vTexCoord * uToTransform.xy + uToTransform.zw,
                               uToBounds, uFlags.z, uFlags.w);
    gl_FragColor = mix(fromTexel, toTexel, uBlend) * uAlpha;
}
