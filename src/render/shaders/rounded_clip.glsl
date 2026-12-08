uniform int uClipCount;
uniform vec4 uClips[16];
uniform vec2 uClipRadii[16];
uniform vec4 uViewportRect;
uniform int uOutputTransform;
uniform vec4 uOutlineBounds;
uniform vec2 uOutlineRadius;
uniform float uOutlineWidth;
// 1 for continuous corners, 0 for circular arcs; see render::continuousCorners().
uniform float uContinuousCorners;

// Keep in step with render::cornerShape().
vec3 cornerShape(vec2 radius, vec2 halfSize) {
    // A radius past the shorter half shrinks as a whole, into a capsule.
    if (min(radius.x, radius.y) > 0.0)
        radius *= min(1.0, min(halfSize.x / radius.x, halfSize.y / radius.y));
    float smoothing = 0.0;
    if (uContinuousCorners >= 0.5 && min(radius.x, radius.y) > 0.0) {
        vec2 room = (halfSize - radius) / (0.5 * radius);
        smoothing = clamp(min(room.x, room.y), 0.0, 1.0);
    }
    return vec3(clamp(radius * (1.0 + 0.5 * smoothing), vec2(0.0), halfSize), 2.0 + smoothing);
}

vec2 cornerExtent(vec2 radius, vec2 halfSize) {
    return cornerShape(radius, halfSize).xy;
}

// Outward gradient of the corner's distance field at q = corner / r.
vec2 cornerNormal(vec2 q, vec2 r, float n) {
    return normalize(pow(q, vec2(n - 1.0)) / r);
}

float roundedDistance(vec2 p, vec4 bounds, vec2 radius) {
    vec2 halfSize = bounds.zw * 0.5;
    vec3 shape = cornerShape(radius, halfSize);
    vec2 r = shape.xy;
    float n = shape.z;
    vec2 edge = abs(p - bounds.xy - halfSize) - halfSize;
    vec2 d = edge + r;
    if (min(r.x, r.y) <= 0.0 || min(d.x, d.y) <= 0.0)
        return max(edge.x, edge.y);
    vec2 q = d / r;
    // The first-order distance to |q|^n = 1, exact for a circle.
    vec2 qn1 = pow(q, vec2(n - 1.0));
    float l = pow(dot(qn1, q), 1.0 / n);
    return (l - 1.0) * pow(l, n - 1.0) / length(qn1 / r);
}

float tangentCoverage(vec2 p, vec4 bounds, vec2 radius, float inset, float pixelSize) {
    vec2 halfSize = bounds.zw * 0.5;
    vec3 shape = cornerShape(radius, halfSize);
    vec2 r = shape.xy;
    vec2 edge = abs(p - bounds.xy - halfSize) - halfSize;
    vec2 corner = edge + r;
    vec2 normal = edge.x > edge.y ? vec2(1.0, 0.0) : vec2(0.0, 1.0);
    if (min(r.x, r.y) > 0.0 && min(corner.x, corner.y) > 0.0)
        normal = cornerNormal(corner / r, r, shape.z);
    float t = -roundedDistance(p, bounds, radius) - inset;
    vec2 extent = abs(normal) * (0.5 * pixelSize);
    float a = max(extent.x, extent.y);
    float b = min(extent.x, extent.y);
    if (b < 0.001)
        return clamp(0.5 + t / (2.0 * a), 0.0, 1.0);
    float u = abs(t);
    if (u >= a + b)
        return t > 0.0 ? 1.0 : 0.0;
    if (u <= a - b)
        return 0.5 + t / (2.0 * a);
    float tail = (a + b - u) * (a + b - u) / (8.0 * a * b);
    return t > 0.0 ? 1.0 - tail : tail;
}

float roundedCoverage(vec2 p, vec4 bounds, vec2 radius, float inset) {
    float distance = roundedDistance(p, bounds, radius) + inset;
    if (distance < -1.0) return 1.0;
    if (distance > 1.0) return 0.0;
    vec2 r = cornerExtent(radius, bounds.zw * 0.5);
    vec2 corner = abs(p - bounds.xy - bounds.zw * 0.5) - bounds.zw * 0.5 + r;
    if (min(r.x, r.y) <= 0.0 || min(corner.x, corner.y) < -0.5)
        return tangentCoverage(p, bounds, radius, inset, 1.0);
    return 0.25 * (
        tangentCoverage(p + vec2(-0.25, -0.25), bounds, radius, inset, 0.5) +
        tangentCoverage(p + vec2( 0.25, -0.25), bounds, radius, inset, 0.5) +
        tangentCoverage(p + vec2(-0.25,  0.25), bounds, radius, inset, 0.5) +
        tangentCoverage(p + vec2( 0.25,  0.25), bounds, radius, inset, 0.5));
}

float windowCoverage() {
    if (uClipCount <= 0 && uOutlineWidth <= 0.0)
        return 1.0;
    // Overflow fails closed rather than silently dropping an ancestor clip.
    if (uClipCount > 16)
        return 0.0;
    vec2 p = vec2(gl_FragCoord.x - uViewportRect.x,
                  uViewportRect.y + uViewportRect.w - gl_FragCoord.y);
    if (uOutputTransform == 1) p = vec2(uViewportRect.w - p.y, p.x);
    else if (uOutputTransform == 2) p = uViewportRect.zw - p;
    else if (uOutputTransform == 3) p = vec2(p.y, uViewportRect.z - p.x);
    float coverage = 1.0;
    for (int i = 0; i < 16; ++i) {
        if (i >= uClipCount)
            break;
        vec4 bounds = uClips[i];
        if (bounds.z < 0.0) {
            bounds.z = -bounds.z;
            coverage = min(coverage, 1.0 - roundedCoverage(p, bounds, uClipRadii[i], 0.0));
        } else {
            coverage = min(coverage, roundedCoverage(p, bounds, uClipRadii[i], 0.0));
        }
    }
    if (uOutlineWidth > 0.0) {
        coverage = min(coverage, roundedCoverage(p, uOutlineBounds, uOutlineRadius, 0.0)
                      - roundedCoverage(p, uOutlineBounds, uOutlineRadius, uOutlineWidth));
    }
    return coverage;
}
