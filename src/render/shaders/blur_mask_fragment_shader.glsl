varying vec2 vTexCoord;
uniform sampler2D uTexture;
uniform vec4 uSampleRect;
uniform vec2 uSize;
uniform float uRadius;
uniform float uOpacity;
// A list's edge fade, as in glass_fragment_shader.
uniform vec4 uFade;
uniform vec2 uFadeSides;
// Lowest and highest texture coordinates sampled, as in blur_fragment_shader.
uniform vec4 uClamp;
// A client shape rasterized over the quad replaces the rounded rectangle.
uniform sampler2D uShape;
uniform float uHasShape;
// A premultiplied tint, then a straight colour blended over it by uFillMode (0
// for none).
uniform vec4 uFillTint;
uniform float uFillMode;
uniform vec4 uFillColor;
// Contour-hugging soft blurred aura around each BackdropItem (quad-local device pixels).
uniform int uAuraCount;
uniform float uAuraSpread;
uniform vec4 uAuraRects[24];
uniform vec2 uAuraParams[24];
// Each item's list-edge fade (as uFade) and the lines of its bottom's shape (as
// uFadeSides), in the same pixels as uAuraRects.
uniform vec4 uAuraFades[24];
uniform vec2 uAuraSides[24];

float lum(vec3 c) {
    return dot(c, vec3(0.3, 0.59, 0.11));
}

vec3 clipColor(vec3 c) {
    float l = lum(c);
    float n = min(min(c.r, c.g), c.b);
    float x = max(max(c.r, c.g), c.b);
    if (n < 0.0)
        c = l + (c - l) * l / max(l - n, 1e-5);
    if (x > 1.0)
        c = l + (c - l) * (1.0 - l) / max(x - l, 1e-5);
    return c;
}

vec3 setLum(vec3 c, float l) {
    return clipColor(c + (l - lum(c)));
}

float sat(vec3 c) {
    return max(max(c.r, c.g), c.b) - min(min(c.r, c.g), c.b);
}

vec3 setSat(vec3 c, float s) {
    float n = min(min(c.r, c.g), c.b);
    float x = max(max(c.r, c.g), c.b);
    return x > n ? (c - n) * s / (x - n) : vec3(0.0);
}

float softLight(float b, float s) {
    float d = b <= 0.25 ? ((16.0 * b - 12.0) * b + 4.0) * b : sqrt(b);
    return s <= 0.5 ? b - (1.0 - 2.0 * s) * b * (1.0 - b) : b + (2.0 * s - 1.0) * (d - b);
}

float hardLight(float b, float s) {
    return s <= 0.5 ? b * 2.0 * s : 1.0 - (1.0 - b) * (1.0 - (2.0 * s - 1.0));
}

// B(backdrop, source) of the separable and non-separable modes.
vec3 blend(vec3 b, vec3 s, float mode) {
    if (mode < 1.5)
        return s;
    if (mode < 2.5)
        return b * s;
    if (mode < 3.5)
        return b + s - b * s;
    if (mode < 4.5)
        return vec3(hardLight(s.r, b.r), hardLight(s.g, b.g), hardLight(s.b, b.b));
    if (mode < 5.5)
        return min(b, s);
    if (mode < 6.5)
        return max(b, s);
    if (mode < 7.5)
        return vec3(b.r == 0.0 ? 0.0 : (s.r >= 1.0 ? 1.0 : min(1.0, b.r / (1.0 - s.r))),
                    b.g == 0.0 ? 0.0 : (s.g >= 1.0 ? 1.0 : min(1.0, b.g / (1.0 - s.g))),
                    b.b == 0.0 ? 0.0 : (s.b >= 1.0 ? 1.0 : min(1.0, b.b / (1.0 - s.b))));
    if (mode < 8.5)
        return vec3(b.r >= 1.0 ? 1.0 : (s.r <= 0.0 ? 0.0 : 1.0 - min(1.0, (1.0 - b.r) / s.r)),
                    b.g >= 1.0 ? 1.0 : (s.g <= 0.0 ? 0.0 : 1.0 - min(1.0, (1.0 - b.g) / s.g)),
                    b.b >= 1.0 ? 1.0 : (s.b <= 0.0 ? 0.0 : 1.0 - min(1.0, (1.0 - b.b) / s.b)));
    if (mode < 9.5)
        return vec3(hardLight(b.r, s.r), hardLight(b.g, s.g), hardLight(b.b, s.b));
    if (mode < 10.5)
        return vec3(softLight(b.r, s.r), softLight(b.g, s.g), softLight(b.b, s.b));
    if (mode < 11.5)
        return abs(b - s);
    if (mode < 12.5)
        return b + s - 2.0 * b * s;
    if (mode < 13.5)
        return setLum(setSat(s, sat(b)), lum(b));
    if (mode < 14.5)
        return setLum(setSat(b, sat(s)), lum(b));
    if (mode < 15.5)
        return setLum(s, lum(b));
    return setLum(b, lum(s));
}

// A list's edge fade at p, as the toolkit's EdgeFade. `fade` is the top line, the bottom
// line, the length and the bottom corner radius; `sides` the left and right lines of the
// shape the bottom follows: 0 on the top line and on the boundary of that shape (the
// bottom line between its rounded corners, and the two quarter arcs), rising over the
// length. The rise is the square of a straight ramp, which reads straight when the
// layers it is drawn over fade together. No length, no fade.
float fadeRamp(float t) {
    t = clamp(t, 0.0, 1.0);
    return t * t;
}

float edgeFade(vec2 p, vec4 fade, vec2 sides) {
    if (fade.z <= 0.0)
        return 1.0;
    float top = fadeRamp((p.y - fade.x) / fade.z);
    float inside = 0.0;
    if (p.y < fade.y) {
        float r = fade.w;
        if (r <= 0.0) {
            inside = fade.y - p.y;
        } else {
            float dx = max(max(sides.x + r - p.x, p.x - (sides.y - r)), 0.0);
            inside = length(vec2(dx, fade.y - p.y));
            vec2 cl = vec2(sides.x + r, fade.y - r);
            vec2 cr = vec2(sides.y - r, fade.y - r);
            if (p.x < cl.x) {
                vec2 v = p - cl;
                float da = v.y < 0.0 ? length(p - vec2(sides.x, cl.y)) : max(r - length(v), 0.0);
                inside = min(inside, da);
            } else if (p.x > cr.x) {
                vec2 v = p - cr;
                float da = v.y < 0.0 ? length(p - vec2(sides.y, cr.y)) : max(r - length(v), 0.0);
                inside = min(inside, da);
            }
        }
    }
    return top * fadeRamp(inside / fade.z);
}

float itemDistance(vec2 p, vec4 rect, float radius) {
    vec2 halfSize = rect.zw * 0.5;
    float r = clamp(radius, 0.0, min(halfSize.x, halfSize.y));
    vec2 delta = abs(p - rect.xy - halfSize) - (halfSize - vec2(r));
    return length(max(delta, vec2(0.0))) + min(max(delta.x, delta.y), 0.0) - r;
}

void shade() {
    float mask;
    if (uAuraCount > 0 && uAuraSpread > 0.0) {
        vec2 point = vTexCoord * uSize;
        mask = 0.0;
        for (int i = 0; i < 24; ++i) {
            if (i >= uAuraCount)
                break;
            // The halo of the whole item, fading with it at a list's edges. It reaches
            // uAuraSpread past the item's box, and for any one pixel of a list nearly all
            // the items are farther than that: they cost these compares and no more, not
            // a distance, a square root and a fade each.
            vec4 box = uAuraRects[i];
            vec2 beyond = max(box.xy - point, point - box.xy - box.zw);
            if (max(beyond.x, beyond.y) >= uAuraSpread)
                continue;
            float d = itemDistance(point, box, uAuraParams[i].x);
            float t = smoothstep(0.0, uAuraSpread, uAuraSpread - d);
            if (t <= 0.0)
                continue;
            mask = max(mask, t * t * uAuraParams[i].y * edgeFade(point, uAuraFades[i], uAuraSides[i]));
        }
    } else if (uHasShape > 0.5) {
        mask = texture2D(uShape, vTexCoord).a;
    } else {
        vec2 point = vTexCoord * uSize;
        vec2 delta = abs(point - uSize * 0.5) - (uSize * 0.5 - vec2(uRadius));
        float distance = length(max(delta, vec2(0.0)))
                       + min(max(delta.x, delta.y), 0.0) - uRadius;
        mask = clamp(0.5 - distance, 0.0, 1.0);
    }
    vec2 uv = uSampleRect.xy + vTexCoord * uSampleRect.zw;
    vec4 color = texture2D(uTexture, clamp(vec2(uv.x, 1.0 - uv.y), uClamp.xy, uClamp.zw));
    if (uFillMode > 0.5) {
        color = uFillTint + color * (1.0 - uFillTint.a);
        vec3 backdrop = color.a > 0.0 ? color.rgb / color.a : vec3(0.0);
        vec3 mixed = (1.0 - color.a) * uFillColor.rgb + color.a * blend(backdrop, uFillColor.rgb, uFillMode);
        color = vec4(uFillColor.a * mixed + (1.0 - uFillColor.a) * color.rgb,
                     uFillColor.a + color.a * (1.0 - uFillColor.a));
    } else if (uFillTint.a > 0.0) {
        color = uFillTint + color * (1.0 - uFillTint.a);
    }
    gl_FragColor = color * mask * uOpacity * edgeFade(vTexCoord * uSize, uFade, uFadeSides);
}
