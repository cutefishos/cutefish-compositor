varying vec2 vTexCoord;
uniform sampler2D uTexture;
uniform vec4 uSampleRect;
// How far into the texture the capture reaches; the rest of it is stale.
uniform vec2 uSampleLimit;
uniform vec2 uSize;
uniform vec2 uCoverage;
// The blurred backdrop's texels, fewer than the coverage's pixels for a wide blur.
uniform vec2 uBackdropSize;
uniform float uRadius;
uniform float uBevel;
uniform float uDepth;
uniform float uEta;
uniform float uProfile;
uniform float uDisplacement;
uniform float uChroma;
uniform vec3 uLight;
uniform vec3 uSpecular;
uniform vec2 uAmbient;
uniform float uSaturation;
// 1 while the governor has cut the quality: one ray, no colour fringe.
uniform float uLite;
// Intensity, and one logical pixel in device pixels.
uniform vec2 uRim;
// Above a half the lit edge reflects what lies across the glass.
uniform float uRimReflects;
uniform vec4 uTint;
uniform float uOpacity;
// A list's edge fade, in the quad's pixels: the top line, the bottom line, the length,
// the bottom corner radius; then the left and right lines of the bottom's shape.
uniform vec4 uFade;
uniform vec2 uFadeSides;
// In device pixels; a client shape masks the quad.
uniform vec4 uLens;
uniform sampler2D uShape;
uniform float uHasShape;

float roundRect(vec2 p, vec2 halfSize, float r) {
    return roundedDistance(p, vec4(-halfSize, halfSize * 2.0), vec2(r));
}

// Superellipse surface: flat on top, rolling off to nothing over one band.
float height(float sd, float band) {
    float t = clamp(-sd / band, 0.0, 1.0);
    float n = max(uProfile, 1.01);
    return pow(max(1.0 - pow(1.0 - t, n), 0.0), 1.0 / n) * uDepth;
}

vec2 outwardAt(vec2 p, vec2 halfSize, float r) {
    vec2 radius = cornerExtent(vec2(r), halfSize);
    vec2 edge = abs(p) - halfSize;
    vec2 q = edge + radius;
    if (min(radius.x, radius.y) <= 0.0 || min(q.x, q.y) <= 0.0)
        return edge.x > edge.y ? vec2(sign(p.x), 0.0) : vec2(0.0, sign(p.y));
    return sign(p) * cornerNormal(q / radius, radius);
}

// One forward sample cannot straddle the corner rounding; the slope is capped
// since a superellipse edge is unboundedly steep.
vec3 normalFrom(vec2 p, vec2 outward, vec2 halfSize, float r, float band) {
    float slope = height(roundRect(p + outward, halfSize, r), band)
                - height(roundRect(p, halfSize, r), band);
    float limit = uDepth / max(band * 0.7, 1.0);
    return normalize(vec3(-outward * clamp(slope, -limit, limit), 1.0));
}

vec3 normalAt(vec2 p, vec2 halfSize, float r, float band) {
    return normalFrom(p, outwardAt(p, halfSize, r), halfSize, r, band);
}

// A shape reaching past the lens continues its nearest edge.
vec2 insideLens(vec2 p, vec2 halfSize, float r) {
    float sd = roundRect(p, halfSize, r);
    return sd > 0.0 ? p - outwardAt(p, halfSize, r) * (sd + 0.5) : p;
}

// The z floor bounds it smoothly; a hard clamp would alias along the lip.
vec2 lensOffset(vec2 p, vec2 halfSize, float r, float band) {
    p = insideLens(p, halfSize, r);
    vec3 ray = refract(vec3(0.0, 0.0, -1.0), normalAt(p, halfSize, r, band), uEta);
    if (length(ray) < 0.0001)
        return vec2(0.0);
    return ray.xy / max(-ray.z, 0.45) * uDisplacement;
}

vec3 backdrop(vec2 uv) {
    return texture2D(uTexture, vec2(uv.x, 1.0 - uv.y)).rgb;
}

// Sample each ray before averaging, to keep the pixel footprint across
// high-contrast edges.
vec3 refractedAt(vec2 p, vec2 offset, vec2 halfSize, float r, float band,
                 vec2 uv, vec2 texel, vec2 margin) {
    vec2 bend = lensOffset(p + offset, halfSize, r, band);
    float reach = min(uCoverage.x, uCoverage.y) * 0.35;
    if (length(bend) > reach)
        bend = normalize(bend) * reach;
    vec2 duv = bend / uCoverage;
    vec2 sampleUv = uv + offset * texel;
    vec3 color;
    if (uChroma <= 0.0 || uLite > 0.5) {
        color = backdrop(clamp(sampleUv + duv, margin, uSampleLimit - margin));
    } else {
        color.r = backdrop(clamp(sampleUv + duv * (1.0 + uChroma), margin, uSampleLimit - margin)).r;
        color.g = backdrop(clamp(sampleUv + duv, margin, uSampleLimit - margin)).g;
        color.b = backdrop(clamp(sampleUv + duv * (1.0 - uChroma), margin, uSampleLimit - margin)).b;
    }
    return color;
}

// The backdrop as four rays that bend nowhere read it, over a footprint of `texel`.
vec3 plainBackdrop(vec2 uv, vec2 texel, vec2 margin) {
    return 0.25 * (
        backdrop(clamp(uv + vec2(0.375, -0.125) * texel, margin, uSampleLimit - margin)) +
        backdrop(clamp(uv + vec2(0.125, 0.375) * texel, margin, uSampleLimit - margin)) +
        backdrop(clamp(uv + vec2(-0.375, 0.125) * texel, margin, uSampleLimit - margin)) +
        backdrop(clamp(uv + vec2(-0.125, -0.375) * texel, margin, uSampleLimit - margin)));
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

void shade() {
    vec2 halfSize = uLens.zw * 0.5;
    vec2 p = vTexCoord * uSize - uLens.xy - halfSize;
    float r = clamp(uRadius, 0.0, min(halfSize.x, halfSize.y));
    float sd = roundRect(p, halfSize, r);
    // The roll-off band is bounded so the glass cannot keep curving towards the
    // middle of a large surface.
    float band = clamp(uBevel > 0.0 ? uBevel : r, 1.0, min(halfSize.x, halfSize.y));

    vec2 uv = uSampleRect.xy + vTexCoord * uSampleRect.zw;
    // Bilinear filtering must not reach past what was captured.
    vec2 margin = 1.2 / uBackdropSize;
    // Over the lip the offset changes so fast that neighbouring pixels read far
    // apart in the backdrop, so widen the sampling footprint there.
    vec2 texel = mix(0.75, 2.5, clamp(1.0 + sd / band, 0.0, 1.0)) / uCoverage;

    // Past the bevel, the width of the rim and of the ambient shade, the surface is
    // flat: its normal is straight up, the rays bend nowhere and the rim and the
    // shade are gone, so the work that finds them out is left undone.
    // Three quarters and half a logical pixel, never thinner than a device pixel.
    float shadeWidth = max(0.5 * uRim.y, 1.0);
    float litWidth = max(0.75 * uRim.y, 1.0);

    // The surface's outward direction, found once for the light and the rim.
    vec2 outward = vec2(0.0);
    bool hasOutward = false;
    // Above a half the lit edge reflects what lies across the glass. Such an edge
    // is lit along the top and bottom alike, falling off fast towards the sides,
    // and its line moves onto the edge where it is lit most; where the line
    // starts is known before the flat is told apart, since it sets the rim's reach.
    bool reflects = uRimReflects > 0.5;
    float lit = 0.0;
    float litStart = shadeWidth;
    if (uRim.x > 0.0 && reflects) {
        outward = outwardAt(insideLens(p, halfSize, r), halfSize, r);
        hasOutward = true;
        float facing = outward.y * outward.y;
        lit = facing * facing;
        litStart = shadeWidth * (1.0 - lit);
    }
    // The rim's glow is cut where it is under a hundredth of a level.
    float rimReach = uRim.x > 0.0 ? litStart + litWidth + 14.0 * uRim.y + 1.0 : 0.0;
    float shadeReach = uAmbient.x > 0.0 ? max(uAmbient.y, 0.001) : 0.0;
    bool flatSurface = -sd > max(band + 1.5, max(shadeReach, rimReach));

    vec3 refracted;
    if (abs(uDisplacement) < 0.0001) {
        if (uBackdropSize.x < uCoverage.x * 0.99 || uBackdropSize.y < uCoverage.y * 0.99) {
            refracted = backdrop(clamp(uv, margin, uSampleLimit - margin));
        } else {
            refracted = plainBackdrop(uv, texel, margin);
        }
    } else if (flatSurface) {
        refracted = plainBackdrop(uv, texel, margin);
    } else if (uLite > 0.5) {
        refracted = refractedAt(p, vec2(0.0), halfSize, r, band, uv, texel, margin);
    } else {
        refracted = 0.25 * (
            refractedAt(p, vec2(0.375, -0.125), halfSize, r, band, uv, texel, margin) +
            refractedAt(p, vec2(0.125, 0.375), halfSize, r, band, uv, texel, margin) +
            refractedAt(p, vec2(-0.375, 0.125), halfSize, r, band, uv, texel, margin) +
            refractedAt(p, vec2(-0.125, -0.375), halfSize, r, band, uv, texel, margin));
    }

    // The surface's normal; straight up on the flat.
    vec3 normal = vec3(0.0, 0.0, 1.0);
    if (!flatSurface && (uSpecular.x > 0.0 || uSpecular.z > 0.0 || uRim.x > 0.0)) {
        vec2 onLens = insideLens(p, halfSize, r);
        if (!hasOutward) {
            outward = outwardAt(onLens, halfSize, r);
            hasOutward = true;
        }
        normal = normalFrom(onLens, outward, halfSize, r, band);
    }

    float luma = dot(refracted, vec3(0.2126, 0.7152, 0.0722));
    refracted = max(mix(vec3(luma), refracted, uSaturation), 0.0);
    vec3 color = mix(refracted, uTint.rgb, uTint.a);
    if (uAmbient.x > 0.0) {
        float occluded = 1.0 - smoothstep(0.0, max(uAmbient.y, 0.001), -sd);
        color *= 1.0 - occluded * uAmbient.x;
    }

    if (uSpecular.x > 0.0 || uSpecular.z > 0.0) {
        vec3 reflected = reflect(-uLight, normal);
        float specular = pow(max(reflected.z, 0.0), max(uSpecular.y, 1.0)) * uSpecular.x;
        float sheen = pow(max(dot(normal, uLight), 0.0), 1.65) * uSpecular.z;

        // Screen blend, so light over a bright backdrop brightens towards white
        // instead of blowing out.
        vec3 lit = vec3(specular + sheen);
        color = color + lit - color * lit;
        float peak = max(color.r, max(color.g, color.b));
        if (peak > 1.0)
            color /= peak;
    }

    if (uRim.x > 0.0 && !flatSurface) {
        // Surface-local y grows downwards, so the top faces -y; a reflecting edge
        // was lit above, before the flat was told apart.
        if (!reflects)
            lit = abs(outward.y) * mix(1.0, 0.35, 0.5 + 0.5 * outward.y);
        float inset = -sd;
        float hairline = clamp(min(inset + 0.5, litStart + litWidth) - max(inset - 0.5, litStart), 0.0, 1.0);
        float glow = exp(-max(inset - litStart - litWidth, 0.0) / (1.7 * uRim.y))
                   * clamp(inset + 0.5 - litStart, 0.0, 1.0);
        // The glow is additive; a body near white has no room for it.
        float headroom = 1.0 - smoothstep(0.88, 1.0, dot(color, vec3(0.2126, 0.7152, 0.0722)));
        color += uRim.x * lit * headroom * (reflects ? 0.11 : 0.075) * glow;
        if (reflects) {
            // A strip a little wider than the highlight reflects what lies just
            // past the far edge, across the glass, its colour deepened; two
            // samples, taken only on that strip.
            float mirrorWidth = max(1.25 * uRim.y, 1.5);
            float mirror = clamp(min(inset + 0.5, litStart + mirrorWidth) - max(inset - 0.5, litStart), 0.0, 1.0);
            float reflected = uRim.x * lit * mirror;
            if (reflected > 0.0) {
                vec2 high = uSampleLimit - margin;
                float across = min(2.0 * length(outward * halfSize) + 4.0 * uRim.y, 160.0 * uRim.y);
                vec3 far = backdrop(clamp(uv - outward * across / uCoverage, margin, high));
                far = max(mix(vec3(dot(far, vec3(0.2126, 0.7152, 0.0722))), far, 2.2), 0.0);
                color = mix(color, min(color + far, vec3(1.0)), reflected);
                // The highlight only where the backdrop under the line, unbent, is dark.
                float under = dot(backdrop(clamp(uv, margin, high)), vec3(0.2126, 0.7152, 0.0722));
                color = mix(color, min(color + 0.32 * (1.0 - under), vec3(1.0)), uRim.x * lit * hairline);
            }
        } else {
            // Screened, not added: an added line clips to white and loses its
            // antialiasing.
            color = 1.0 - (1.0 - color) * (1.0 - uRim.x * lit * 0.43 * hairline);
        }
        float shade = (0.3 + 0.7 * outward.x * outward.x) * (1.0 - smoothstep(shadeWidth - 0.5, shadeWidth + 0.5, inset));
        color = mix(color, color * (1.0 - 0.1 * uRim.x) - 0.05 * uRim.x, shade);
    }
    // The rim's last step, which the flat surface keeps.
    if (uRim.x > 0.0)
        color = clamp(color, 0.0, 1.0);

    // The clip's coverage masks the result, so the lens does not antialias its
    // own curved silhouette.
    float mask = uHasShape > 0.5 ? texture2D(uShape, vTexCoord).a : 1.0;
    mask *= edgeFade(vTexCoord * uSize, uFade, uFadeSides);
    gl_FragColor = vec4(max(color, vec3(0.0)), 1.0) * (mask * uOpacity);
}
