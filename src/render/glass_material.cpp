// SPDX-FileCopyrightText: 2026 Jordi Gomez <gnugomez@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "render/glass_material.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <optional>

#include "render/damage.h"
#include "render/renderer.h"

namespace cutefish::render {

namespace {

// How far along the tint the material is: most of the change sits near either end.
constexpr double kPace[] = {0.000, 0.048, 0.116, 0.174, 0.249, 0.314, 0.361,
                            0.398, 0.435, 0.469, 0.500, 0.587, 0.630, 0.666,
                            0.701, 0.739, 0.781, 0.827, 0.879, 0.931, 1.000};

// Under Reduce Transparency.
constexpr double kOpaqueLightShade = 1.06;
constexpr double kOpaqueBlurSigma = 30;
constexpr double kOpaqueTintAlpha = 0.7;

// Smaller sides from which glass counts as a small control or as a large
// panel; between them it thickens smoothly.
constexpr double kSmallSide = 24;
constexpr double kLargeSide = 160;

double amountFor(double tint)
{
    const int last = int(std::size(kPace)) - 1;
    const double x = std::clamp(tint, 0.0, 1.0) * last;
    const int i = std::min(int(std::floor(x)), last - 1);
    return kPace[i] + (x - i) * (kPace[i + 1] - kPace[i]);
}

// Through clear (0), default (0.5) and tinted (1), as a monotone cubic.
double blend(double amount, double clearValue, double defaultValue, double tintedValue)
{
    const double d0 = 2.0 * (defaultValue - clearValue);
    const double d1 = 2.0 * (tintedValue - defaultValue);
    const double middle = d0 * d1 > 0 ? 2.0 * d0 * d1 / (d0 + d1) : 0.0;
    const bool upper = amount > 0.5;
    const double t = upper ? 2.0 * amount - 1.0 : 2.0 * amount;
    const double y0 = upper ? defaultValue : clearValue;
    const double y1 = upper ? tintedValue : defaultValue;
    const double m0 = 0.5 * (upper ? middle : d0);
    const double m1 = 0.5 * (upper ? d1 : middle);
    const double t2 = t * t;
    const double t3 = t2 * t;
    return (2.0 * t3 - 3.0 * t2 + 1.0) * y0 + (t3 - 2.0 * t2 + t) * m0
            + (3.0 * t2 - 2.0 * t3) * y1 + (t3 - t2) * m1;
}

double mix(double a, double b, double t)
{
    return a + (b - a) * t;
}

} // namespace

double glassTintBlend(double tint, double clear, double middle, double tinted)
{
    return blend(amountFor(tint), clear, middle, tinted);
}

GlassParams glassMaterial(const GlassShape &shape, GlassStyle style, bool darkMode, double tint)
{
    const double side = std::max(1.0, std::min(shape.width, shape.height));
    // 0 for a small control, 1 for a large panel.
    const double size = std::clamp((side - kSmallSide) / (kLargeSide - kSmallSide), 0.0, 1.0);

    GlassParams glass;
    glass.enabled = true;
    // A lip along the edge and flat inside, so the lensing gathers at the rim.
    glass.bevel = float(std::min(mix(12.0, 20.0, size), side / 2));
    glass.depth = float(glass.bevel * 16.0 / 14.0);
    glass.profile = 2.5f;
    glass.ior = 1.7f;
    glass.lightAngle = 50;
    glass.specularIntensity = 0;
    glass.sheen = 0;
    glass.ambientOcclusion = 0;
    glass.rim = 1.0f;

    if (style == GlassStyle::Clear) {
        glass.ignoresOpaqueBackdrop = true;
        glass.blurSigma = 0;
        glass.displacement = 10;
        glass.chroma = 0.02f;
        glass.saturation = 1;
        glass.tintRed = glass.tintGreen = glass.tintBlue = 1;
        glass.tintAlpha = 0;
        // Unblurred, it captures only as far as it bends.
        glass.sampleReach = float(std::ceil(lensBend(glass))) + 2;
        return glass;
    }

    if (const std::optional<Color> solid = opaqueBackdrop()) {
        const double shade = darkMode ? 1.0 : kOpaqueLightShade;
        glass.ignoresOpaqueBackdrop = true;
        glass.blurSigma = float(kOpaqueBlurSigma);
        glass.displacement = 0;
        glass.chroma = 0;
        glass.saturation = 1;
        glass.tintRed = float(std::clamp(solid->r / shade, 0.0, 1.0));
        glass.tintGreen = float(std::clamp(solid->g / shade, 0.0, 1.0));
        glass.tintBlue = float(std::clamp(solid->b / shade, 0.0, 1.0));
        glass.tintAlpha = float(kOpaqueTintAlpha);
        return glass;
    }

    const double amount = amountFor(tint);
    // A softer lip that bends far enough to mirror the content inward of it,
    // which reads as liquid; never further than the glass is thick.
    glass.profile = 2.0f;
    // Thicker glass bends light further; tint fills it in, so less shows through the lip.
    const double bend = std::min(mix(50.0, 80.0, size), 0.9 * side);
    glass.displacement = float(blend(amount, bend * 1.1, bend, bend * 0.3));
    // Thicker glass also scatters a little more. The blur kernel is 30 device
    // pixels wide, so a sigma past 8 truncates.
    glass.blurSigma = float(std::min(8.0, blend(amount, mix(0.5, 0.9, size), mix(0.8, 2.0, size), 8.0)));
    // A faint colour fringe along the lip, plainer on a large lens.
    glass.chroma = float(mix(0.04, 0.02, size));
    glass.saturation = float(blend(amount, 1.4, 1.3, 1.0));

    const double alpha = darkMode ? blend(amount, 0.12, 0.29, 0.50) : blend(amount, 0.16, 0.25, 0.53);
    const double value = (darkMode ? blend(amount, 0.046, 0.110, 0.190) : blend(amount, 0.060, 0.150, 0.530))
            / alpha;
    glass.tintRed = glass.tintGreen = glass.tintBlue = float(std::clamp(value, 0.0, 1.0));
    glass.tintAlpha = float(alpha);
    return glass;
}

} // namespace cutefish::render
