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
// Intensity, and one logical pixel in device pixels.
uniform vec2 uRim;
// Above a half the lit edge reflects what lies across the glass.
uniform float uRimReflects;
uniform float uRimWidth;
uniform float uBackdropHighlight;
uniform vec4 uTint;
uniform float uOpacity;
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
vec3 normalAt(vec2 p, vec2 halfSize, float r, float band) {
    vec2 outward = outwardAt(p, halfSize, r);
    float slope = height(roundRect(p + outward, halfSize, r), band)
                - height(roundRect(p, halfSize, r), band);
    float limit = uDepth / max(band * 0.7, 1.0);
    return normalize(vec3(-outward * clamp(slope, -limit, limit), 1.0));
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
    if (uChroma <= 0.0) {
        color = backdrop(clamp(sampleUv + duv, margin, uSampleLimit - margin));
    } else {
        color.r = backdrop(clamp(sampleUv + duv * (1.0 + uChroma), margin, uSampleLimit - margin)).r;
        color.g = backdrop(clamp(sampleUv + duv, margin, uSampleLimit - margin)).g;
        color.b = backdrop(clamp(sampleUv + duv * (1.0 - uChroma), margin, uSampleLimit - margin)).b;
    }
    return color;
}

// Backdrop-coloured highlights and the directional liquid rim are adapted
// from ryohsuke1231/liquid-glass (MIT License, Copyright (c) 2026 Ryosuke
// Watanabe). See LICENSE.liquid-glass.
float oklabGamutRoom(float from, float delta) {
    if (delta > 1.0e-6)
        return (1.0 - from) / delta;
    if (delta < -1.0e-6)
        return -from / delta;
    return 1.0;
}

vec3 toOklab(vec3 c) {
    vec3 lin = pow(max(c, 0.0), vec3(2.2));
    vec3 lms = vec3(
        dot(lin, vec3(0.4122214708, 0.5363325363, 0.0514459929)),
        dot(lin, vec3(0.2119034982, 0.6806995451, 0.1073969566)),
        dot(lin, vec3(0.0883024619, 0.2817188376, 0.6299787005)));
    lms = pow(max(lms, 0.0), vec3(1.0 / 3.0));
    return vec3(
        dot(lms, vec3(0.2104542553, 0.7936177850, -0.0040720468)),
        dot(lms, vec3(1.9779984951, -2.4285922050, 0.4505937099)),
        dot(lms, vec3(0.0259040371, 0.7827717662, -0.8086757660)));
}

vec3 oklabToLinear(vec3 lab) {
    vec3 lms = vec3(
        dot(lab, vec3(1.0, 0.3963377774, 0.2158037573)),
        dot(lab, vec3(1.0, -0.1055613458, -0.0638541728)),
        dot(lab, vec3(1.0, -0.0894841775, -1.2914855480)));
    lms = lms * lms * lms;
    return vec3(
        dot(lms, vec3(4.0767416621, -3.3077115913, 0.2309699292)),
        dot(lms, vec3(-1.2684380046, 2.6097574011, -0.3413193965)),
        dot(lms, vec3(-0.0041960863, -0.7034186147, 1.7076147010)));
}

vec3 backdropHighlight(vec3 base, vec3 lit, float light) {
    vec3 litLab = toOklab(lit);
    vec2 baseChroma = toOklab(base).yz * 1.25;
    litLab.yz = mix(litLab.yz, baseChroma, clamp(light * 4.0, 0.0, 1.0));
    vec3 from = pow(max(lit, 0.0), vec3(2.2));
    vec3 delta = oklabToLinear(litLab) - from;
    float t = min(min(oklabGamutRoom(from.r, delta.r), oklabGamutRoom(from.g, delta.g)),
                  min(oklabGamutRoom(from.b, delta.b), 1.0));
    return pow(clamp(from + delta * max(t, 0.0), 0.0, 1.0), vec3(1.0 / 2.2));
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
    vec3 refracted;
    if (abs(uDisplacement) < 0.0001) {
        if (uBackdropSize.x < uCoverage.x * 0.99 || uBackdropSize.y < uCoverage.y * 0.99) {
            refracted = backdrop(clamp(uv, margin, uSampleLimit - margin));
        } else {
            vec2 texel = mix(0.75, 2.5, clamp(1.0 + sd / band, 0.0, 1.0)) / uCoverage;
            refracted = 0.25 * (
                backdrop(clamp(uv + vec2(0.375, -0.125) * texel, margin, uSampleLimit - margin)) +
                backdrop(clamp(uv + vec2(0.125, 0.375) * texel, margin, uSampleLimit - margin)) +
                backdrop(clamp(uv + vec2(-0.375, 0.125) * texel, margin, uSampleLimit - margin)) +
                backdrop(clamp(uv + vec2(-0.125, -0.375) * texel, margin, uSampleLimit - margin)));
        }
    } else {
        // Over the lip the offset changes so fast that neighbouring pixels read far
        // apart in the backdrop, so widen the sampling footprint there.
        vec2 texel = mix(0.75, 2.5, clamp(1.0 + sd / band, 0.0, 1.0)) / uCoverage;
        refracted = 0.25 * (
            refractedAt(p, vec2(0.375, -0.125), halfSize, r, band, uv, texel, margin) +
            refractedAt(p, vec2(0.125, 0.375), halfSize, r, band, uv, texel, margin) +
            refractedAt(p, vec2(-0.375, 0.125), halfSize, r, band, uv, texel, margin) +
            refractedAt(p, vec2(-0.125, -0.375), halfSize, r, band, uv, texel, margin));
    }

    float luma = dot(refracted, vec3(0.2126, 0.7152, 0.0722));
    refracted = max(mix(vec3(luma), refracted, uSaturation), 0.0);
    vec3 color = mix(refracted, uTint.rgb, uTint.a);
    if (uRimWidth > 0.0001) {
        // Liquid glass: inner AO on the side away from the light, a wide lit
        // band where the surface faces it, and highlights that keep the hue
        // of what lies behind the glass.
        vec3 normal = normalAt(insideLens(p, halfSize, r), halfSize, r, band);
        float occluded = 1.0 - smoothstep(0.0, max(uAmbient.y, 0.001), -sd);
        float lightMask = pow(abs(dot(normal, uLight)), 1.9);
        color *= 1.0 - occluded * uAmbient.x * (1.0 - lightMask);
        float rimWidth = max(uRimWidth * uRim.y, 0.001);
        float edgeBand = 1.0 - smoothstep(0.0, rimWidth, abs(sd));
        float rimFresnel = pow(1.0 - clamp(normal.z, 0.0, 1.0), 3.0);
        float rimShape = mix(pow(edgeBand, 0.85), rimFresnel, 0.55) * edgeBand;
        float rimLight = rimShape * lightMask * uRim.x;
        float specular = 0.0;
        float sheen = 0.0;
        if (uSpecular.x > 0.0 || uSpecular.z > 0.0) {
            vec3 reflected = reflect(-uLight, normal);
            specular = pow(max(reflected.z, 0.0), max(uSpecular.y, 1.0)) * uSpecular.x;
            specular *= clamp(edgeBand + 0.65, 0.0, 1.0);
            sheen = pow(max(dot(normal, uLight), 0.0), 1.65) * uSpecular.z;
            sheen *= mix(1.0, 0.55, edgeBand);
        }
        float added = specular + sheen + rimLight;
        vec3 base = color;
        vec3 lit = base + added - base * added;
        if (uBackdropHighlight > 0.5 && added > 0.0)
            lit = backdropHighlight(base, lit, added);
        float peak = max(lit.r, max(lit.g, lit.b));
        if (peak > 1.0)
            lit /= peak;
        color = max(lit, 0.0);
    } else {
    if (uAmbient.x > 0.0) {
        float occluded = 1.0 - smoothstep(0.0, max(uAmbient.y, 0.001), -sd);
        color *= 1.0 - occluded * uAmbient.x;
    }

    if (uSpecular.x > 0.0 || uSpecular.z > 0.0) {
        vec3 normal = normalAt(insideLens(p, halfSize, r), halfSize, r, band);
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

    if (uRim.x > 0.0) {
        vec2 outward = outwardAt(insideLens(p, halfSize, r), halfSize, r);
        bool reflects = uRimReflects > 0.5;
        // Surface-local y grows downwards, so the top faces -y. A reflecting
        // edge is lit along the top and bottom alike, falling off fast towards
        // the sides.
        float facing = outward.y * outward.y;
        float lit = reflects ? facing * facing : abs(outward.y) * mix(1.0, 0.35, 0.5 + 0.5 * outward.y);
        float inset = -sd;
        // Three quarters and half a logical pixel, never thinner than a device
        // pixel; a reflecting line moves onto the edge where it is lit most.
        float litWidth = max(0.75 * uRim.y, 1.0);
        float shadeWidth = max(0.5 * uRim.y, 1.0);
        float litStart = reflects ? shadeWidth * (1.0 - lit) : shadeWidth;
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
        color = clamp(color, 0.0, 1.0);
    }
    }

    // The clip's coverage masks the result, so the lens does not antialias its
    // own curved silhouette.
    float mask = uHasShape > 0.5 ? texture2D(uShape, vTexCoord).a : 1.0;
    gl_FragColor = vec4(max(color, vec3(0.0)), 1.0) * (mask * uOpacity);
}
