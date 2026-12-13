// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/shell_data.h"

#include <algorithm>
#include <cmath>

#include "render/renderer.h"
#include "ui/theme.h"

namespace cutefish::shell {

static std::string &dataDirectory()
{
    static std::string directory = CUTEFISH_SHELL_DATA_DIR;
    return directory;
}

std::string shellDataFile(std::string_view name)
{
    return dataDirectory() + "/" + std::string(name);
}

void setShellDataDirectoryForTesting(std::string directory)
{
    dataDirectory() = std::move(directory);
}

float glassFixed(double value)
{
    // wl_fixed_from_double: 24.8 fixed point, rounded.
    return float(std::round(value * 256.0) / 256.0);
}

static double colorComponent(double value)
{
    return std::round(value * 65535.0) / 65535.0;
}

render::GlassParams fishuiGlass()
{
    render::GlassParams glass;
    glass.enabled = true;
    glass.blurSigma = glassFixed(1.2);
    glass.bevel = glassFixed(14);
    glass.depth = glassFixed(16);
    glass.ior = glassFixed(1.7);
    glass.profile = glassFixed(2.5);
    glass.displacement = glassFixed(36);
    glass.chroma = glassFixed(0.05);
    glass.lightAngle = glassFixed(50);
    glass.specularIntensity = 0;
    glass.shininess = glassFixed(42);
    glass.sheen = 0;
    glass.ambientOcclusion = 0;
    glass.ambientOcclusionRadius = glassFixed(4);
    glass.saturation = glassFixed(1.0);
    glass.rim = 0;
    glass.tintRed = glassFixed(1);
    glass.tintGreen = glassFixed(1);
    glass.tintBlue = glassFixed(1);
    glass.tintAlpha = glassFixed(colorComponent(0.12));
    return glass;
}

render::GlassParams popupGlass(double red, double green, double blue, double alpha)
{
    render::GlassParams glass = fishuiGlass();
    glass.blurSigma = glassFixed(6.0);
    glass.displacement = glassFixed(20.0);
    glass.chroma = glassFixed(0.03);
    glass.saturation = glassFixed(1.2);
    glass.tintRed = glassFixed(colorComponent(red));
    glass.tintGreen = glassFixed(colorComponent(green));
    glass.tintBlue = glassFixed(colorComponent(blue));
    glass.tintAlpha = glassFixed(colorComponent(alpha));
    return glass;
}

ui::Color menubarColor(bool darkMode)
{
    return darkMode ? ui::Color::rgb(0x202020) : ui::Color::rgb(0xDADADA);
}

render::GlassParams menubarGlass(bool darkMode, double alpha)
{
    const ui::Color color = menubarColor(darkMode);
    return popupGlass(color.r / 255.0, color.g / 255.0, color.b / 255.0, alpha);
}

render::GlassParams menubarGlass(bool darkMode)
{
    return menubarGlass(darkMode, darkMode ? 0.62 : 0.6);
}

ui::Color panelStepColor(bool darkMode)
{
    return ui::Color::rgb(0xFFFFFF).withAlpha(darkMode ? 0.12 : 0.55);
}

render::GlassParams notificationGlass(bool darkMode)
{
    return menubarGlass(darkMode, darkMode ? 0.78 : 0.74);
}

static ui::Color mixColor(ui::Color from, ui::Color to, double amount)
{
    const auto channel = [amount](uint8_t a, uint8_t b) { return uint8_t(a + (b - a) * amount + 0.5); };
    return {channel(from.r, to.r), channel(from.g, to.g), channel(from.b, to.b), 255};
}

ui::Color stackedCardColor(bool darkMode, int level)
{
    ui::Color color = menubarColor(darkMode);
    // Over a solid panel (Reduce Transparency) the lead card is that colour
    // washed with the step; over glass it is the glass.
    if (render::opaqueBackdrop().has_value()) {
        const ui::Color step = panelStepColor(darkMode);
        color = mixColor(color, ui::Color::rgb(0xFFFFFF), step.a / 255.0);
    }
    return mixColor(color, ui::Color::rgb(0x000000), level * (darkMode ? 0.08 : 0.05));
}

static constexpr double kCardShadowSigma = 5.0;
static constexpr double kCardShadowOffset = 2.0;

void paintCardShadow(ui::Painter &painter, const ui::RectF &rect, double radius, ui::Corners corners,
                     double scale)
{
    if (rect.width <= 0 || rect.height <= 0)
        return;
    const bool dark = ui::Theme::current().darkMode;
    // The wide shadow and the thin one under it, as one cached mask.
    painter.drawOuterShadow(rect, radius, corners,
                            {kCardShadowSigma * scale, dark ? 0.26 : 0.10, {0, kCardShadowOffset * scale}},
                            {1.5, dark ? 0.16 : 0.06, {0, 1.0}});
}

ui::RectF cardShadowReach(const ui::RectF &rect, double scale)
{
    const double sigma = kCardShadowSigma * scale;
    const double offset = kCardShadowOffset * scale;
    const double reach = ui::Painter::shadowReach(sigma);
    return rect.adjusted(-reach, std::min(0.0, offset - reach), reach, offset + reach);
}

} // namespace cutefish::shell
