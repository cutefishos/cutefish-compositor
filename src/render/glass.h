// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_RENDER_GLASS_H_
#define CUTEFISH_RENDER_GLASS_H_

#include <algorithm>
#include <optional>

#include "base/geometry.h"

namespace cutefish::render {

// What the lit part of the rim shows.
enum class GlassRim {
    // A bright line along the top edge, dimmer along the bottom.
    Line,
    // The top and bottom edges mirror what lies past the far edge, across the
    // glass.
    Reflection,
};

// Lengths are logical pixels and angles degrees; the defaults are the shell
// panel material.
struct GlassParams {
    bool enabled = false;
    // Backdrop softening before refraction. Far smaller than the plain blur
    // radius, which would leave nothing for the lens to bend.
    float blurSigma = 1.2f;
    // Clamped to half the smaller side of the rectangle; zero falls back to its
    // corner radius.
    float bevel = 14.0f;
    float depth = 16.0f;
    float ior = 1.7f;
    // Superellipse exponent of the surface profile.
    float profile = 2.5f;
    // Past about 4x local compression the lip smears into a second outline;
    // widen the bevel instead.
    float displacement = 36.0f;
    // Red/blue split as a fraction of the displacement.
    float chroma = 0.05f;
    float lightAngle = 50.0f;
    float specularIntensity = 0.0f;
    float shininess = 42.0f;
    float sheen = 0.0f;
    float ambientOcclusion = 0.0f;
    float ambientOcclusionRadius = 4.0f;
    // 1 leaves the backdrop as it is.
    float saturation = 1.0f;
    // When set it replaces the window outline.
    float rim = 0.0f;
    GlassRim rimStyle = GlassRim::Line;
    float tintRed = 1.0f;
    float tintGreen = 1.0f;
    float tintBlue = 1.0f;
    float tintAlpha = 0.12f;
    float opacity = 1.0f;
    float plainSigma = 30.0f;
    // Premultiplied; `fillMode` blends a straight colour over it.
    float fillTint[4] = {0, 0, 0, 0};
    int fillMode = 0;
    float fillColor[4] = {0, 0, 0, 0};
    // The shell's own; the wire protocol never sets it.
    bool ignoresOpaqueBackdrop = false;
    // Soft contour-hugging blurred aura around each BackdropItem (logical pixels; 0 for none).
    float auraSpread = 0.0f;
    // Straight RGBA tint blended over the blurred aura.
    float auraTint[4] = {0, 0, 0, 0};
    // The aura's own blur of the backdrop as captured, apart from the glass's
    // (logical pixels); 0 shows the glass's blur.
    float auraSigma = 0.0f;
    // One aura over all the items' bounds instead of one hugging each, so the gaps have no seams.
    bool auraJoined = false;
    // The aura's own opacity, so it can come and go apart from the items.
    float auraOpacity = 1.0f;
    // The items read the aura they sit on; off, only the glass's own blur,
    // so their blur and the aura can come and go apart.
    bool itemsReadAura = true;
    // Over an opaque backdrop (Reduce Transparency) the colour laid where the
    // backdrop was, rather than the theme's: a surface that is light or dark by
    // its own tint stays so, as a solid.
    bool opaqueOverride = false;
    float opaqueColor[3] = {0, 0, 0};
    // How far past its lens the glass samples (logical pixels); 0 for
    // kBackdropBlurSupport. Only for glass whose blur and bend stay within.
    float sampleReach = 0.0f;
};

// As the W3C compositing modes do.
enum class BackdropBlend {
    None,
    Normal,
    Multiply,
    Screen,
    Overlay,
    Darken,
    Lighten,
    ColorDodge,
    ColorBurn,
    HardLight,
    SoftLight,
    Difference,
    Exclusion,
    Hue,
    Saturation,
    Color,
    Luminosity,
};

inline bool operator==(const GlassParams &a, const GlassParams &b)
{
    return a.enabled == b.enabled && a.blurSigma == b.blurSigma && a.bevel == b.bevel
            && a.depth == b.depth && a.ior == b.ior && a.profile == b.profile
            && a.displacement == b.displacement && a.chroma == b.chroma
            && a.lightAngle == b.lightAngle && a.specularIntensity == b.specularIntensity
            && a.shininess == b.shininess && a.sheen == b.sheen
            && a.ambientOcclusion == b.ambientOcclusion
            && a.ambientOcclusionRadius == b.ambientOcclusionRadius
            && a.saturation == b.saturation && a.rim == b.rim && a.rimStyle == b.rimStyle
            && a.tintRed == b.tintRed
            && a.tintGreen == b.tintGreen && a.tintBlue == b.tintBlue && a.tintAlpha == b.tintAlpha
            && a.opacity == b.opacity && a.plainSigma == b.plainSigma && a.fillMode == b.fillMode
            && a.ignoresOpaqueBackdrop == b.ignoresOpaqueBackdrop
            && a.auraSpread == b.auraSpread && a.auraSigma == b.auraSigma
            && a.auraJoined == b.auraJoined && a.auraOpacity == b.auraOpacity
            && a.itemsReadAura == b.itemsReadAura && a.sampleReach == b.sampleReach
            && std::equal(a.auraTint, a.auraTint + 4, b.auraTint)
            && a.opaqueOverride == b.opaqueOverride
            && std::equal(a.opaqueColor, a.opaqueColor + 3, b.opaqueColor)
            && std::equal(a.fillTint, a.fillTint + 4, b.fillTint)
            && std::equal(a.fillColor, a.fillColor + 4, b.fillColor);
}

inline bool operator!=(const GlassParams &a, const GlassParams &b)
{
    return !(a == b);
}

// Whether a backdrop captured and blurred for `a` serves `b` as it is: they
// differ only in the glass drawn over it.
inline bool samplesAlike(const GlassParams &a, const GlassParams &b)
{
    return a.enabled == b.enabled && a.blurSigma == b.blurSigma && a.plainSigma == b.plainSigma
            && a.ignoresOpaqueBackdrop == b.ignoresOpaqueBackdrop && a.auraSpread == b.auraSpread
            && a.auraSigma == b.auraSigma && a.sampleReach == b.sampleReach;
}

// One rounded glass region within a surface's multi-region backdrop blur.
struct BackdropItem {
    base::RectF rect;
    double radius = 0.0;
    float opacity = 1.0f;
    // True for pills and circles, whose curve stays circular even when the theme uses continuous corners.
    bool circular = false;
    // Surface-local clip; empty uses the surface clip.
    base::RectF clip;
    // This item's own material, for pieces of different sizes sharing one
    // backdrop; the blur and the aura stay the surface's.
    std::optional<GlassParams> glass;
    // A scrolling list's edges, as the toolkit's EdgeFade, surface-local: the item
    // is 0 on the `fadeTop` line and rises over `fadeLength`; at the bottom it is
    // 0 on the boundary of a shape whose bottom edge is the `fadeBottom` line,
    // between the `fadeLeft` and `fadeRight` lines, its bottom corners rounded by
    // `fadeCorner`, and rises over `fadeLength` from it. The rise is the square of
    // a straight ramp. No length, no fade.
    double fadeTop = 0.0;
    double fadeBottom = 0.0;
    double fadeLength = 0.0;
    double fadeLeft = 0.0;
    double fadeRight = 0.0;
    double fadeCorner = 0.0;

    bool operator==(const BackdropItem &other) const = default;

    // Whether the fade can change the item, or what lies `margin` around it (its
    // halo): the fade is below one only within `fadeLength` of the top line and
    // within `fadeLength` plus the corner radius of the bottom line. Anything else
    // is drawn as if it had no fade, which is what it comes to.
    bool fadeTouches(double margin) const
    {
        return fadeLength > 0
                && (rect.y() - margin < fadeTop + fadeLength
                    || rect.bottom() + margin > fadeBottom - fadeCorner - fadeLength - 1);
    }

    // Moves the fade's lines with the item.
    void shiftFade(double dx, double dy)
    {
        fadeTop += dy;
        fadeBottom += dy;
        fadeLeft += dx;
        fadeRight += dx;
    }
};

} // namespace cutefish::render

#endif // CUTEFISH_RENDER_GLASS_H_
