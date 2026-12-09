// SPDX-FileCopyrightText: 2026 Jordi Gomez <gnugomez@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "shell/shell_glass.h"

#include <algorithm>

#include "shell/shell_data.h"
#include "ui/theme.h"

namespace cutefish::shell {

namespace {

// The modules' tint is dark glass's grey a little denser, so white ink holds
// over a white window while a dark backdrop is lifted rather than sunk.
constexpr double kModuleTintDensity = 1.15;
constexpr double kModuleSaturation = 1.6;

render::GlassParams panelGlass(const render::GlassShape &shape, bool darkMode)
{
    render::GlassParams glass = render::glassMaterial(shape, render::GlassStyle::Regular, darkMode);
    if (glass.ignoresOpaqueBackdrop)
        return glass;
    // Enough blur that text over a busy window stays readable, under the
    // kernel's limit.
    glass.blurSigma = 5.0f;
    glass.saturation = 1.5f;
    glass.tintRed = glass.tintGreen = glass.tintBlue = darkMode ? 0.13f : 0.98f;
    glass.tintAlpha = darkMode ? 0.5f : 0.45f;
    // Tinted glass shows its lens but no edge lines; those are clear glass's.
    glass.rim = 0;
    return glass;
}

render::GlassParams moduleGlass(const render::GlassShape &shape)
{
    render::GlassParams glass = render::glassMaterial(shape, render::GlassStyle::Regular, true);
    if (glass.ignoresOpaqueBackdrop)
        return glass;
    glass.tintAlpha = std::min(1.0f, glass.tintAlpha * float(kModuleTintDensity));
    glass.saturation = float(kModuleSaturation);
    return glass;
}

// The dock keeps the lens and frost it had before glass took roles: a steeper
// lip and a lighter blur than the material's, so along its long straight
// edges the windows behind it gather into a thin rim rather than a stripe.
render::GlassParams dockGlass(const render::GlassShape &shape, bool darkMode, double tint)
{
    render::GlassParams glass = render::glassMaterial(shape, render::GlassStyle::Regular, darkMode, tint);
    if (glass.ignoresOpaqueBackdrop)
        return glass;
    const double side = std::max(1.0, std::min(shape.width, shape.height));
    glass.bevel = float(std::min(14.0, side / 2));
    glass.depth = glass.bevel * 16.0f / 14.0f;
    glass.profile = 2.5f;
    glass.displacement = float(render::glassTintBlend(tint, 36, 36, 0));
    glass.blurSigma = float(render::glassTintBlend(tint, 0.6, 1.0, 8.0));
    glass.chroma = 0;
    // Its edge lines, fainter than the Control Center's.
    glass.rim = 0.5f;
    // A faint wash of the appearance: white in light, black in dark.
    glass.tintRed = glass.tintGreen = glass.tintBlue = darkMode ? 0.04f : 1.0f;
    glass.tintAlpha *= 0.85f;
    return glass;
}

render::GlassParams roleGlass(GlassRole role, const render::GlassShape &shape, double tint)
{
    const bool darkMode = ui::Theme::current().darkMode;
    switch (role) {
    case GlassRole::Dock:
        return dockGlass(shape, darkMode, tint);
    case GlassRole::Panel:
        return panelGlass(shape, darkMode);
    case GlassRole::Module:
        return moduleGlass(shape);
    case GlassRole::Knob:
        return render::glassMaterial(shape, render::GlassStyle::Clear, darkMode);
    }
    return render::glassMaterial(shape, render::GlassStyle::Regular, darkMode);
}

} // namespace

render::GlassParams shellGlass(GlassRole role, const render::GlassShape &shape, double tint)
{
    return wireGlass(roleGlass(role, shape, tint));
}

} // namespace cutefish::shell
