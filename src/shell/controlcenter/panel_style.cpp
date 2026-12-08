// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/controlcenter/panel_style.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "shell/shell_data.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "ui/view.h"

namespace cutefish::shell::panel {

static ui::Color rgba(double red, double green, double blue, double alpha)
{
    return {uint8_t(std::lround(red * 255)), uint8_t(std::lround(green * 255)),
            uint8_t(std::lround(blue * 255)), uint8_t(std::lround(alpha * 255))};
}

const ui::Theme &theme()
{
    static ui::Theme s_theme;
    static uint64_t s_generation = 0;
    if (s_generation != ui::Theme::generation() || !s_theme.darkMode) {
        const ui::Theme palette = ui::Theme::dark();
        s_theme = ui::Theme::current();
        s_theme.darkMode = true;
        s_theme.background = palette.background;
        s_theme.secondBackground = palette.secondBackground;
        s_theme.alternateBackground = palette.alternateBackground;
        s_theme.text = palette.text;
        s_theme.disabledText = palette.disabledText;
        s_generation = ui::Theme::generation();
    }
    return s_theme;
}

ui::Color tileInkColor()
{
    return theme().secondBackground;
}

static std::vector<const ui::View *> &controlCenterRoots()
{
    static std::vector<const ui::View *> roots;
    return roots;
}

void setControlCenterRoot(const ui::View *root, bool controlCenter)
{
    std::vector<const ui::View *> &roots = controlCenterRoots();
    std::erase(roots, root);
    if (controlCenter)
        roots.push_back(root);
}

bool inControlCenter(const ui::View *view)
{
    const std::vector<const ui::View *> &roots = controlCenterRoots();
    for (; view; view = view->parent()) {
        if (std::find(roots.begin(), roots.end(), view) != roots.end())
            return true;
    }
    return false;
}

const ui::Theme &palette(const ui::View *view)
{
    return inControlCenter(view) ? theme() : ui::Theme::current();
}

ui::Color levelFillColor(const ui::View *view)
{
    return inControlCenter(view) ? moduleOnColor() : ui::Theme::current().highlight;
}

bool dark(const ui::View *view)
{
    return palette(view).darkMode;
}

ui::Color secondaryTextColor(const ui::View *view)
{
    return dark(view) ? rgba(1, 1, 1, 0.6) : palette(view).disabledText;
}

render::GlassParams moduleBackdrop()
{
    render::GlassParams glass = shellGlass(GlassRole::Module, {kModuleCell, kModuleCell});
    glass.blurSigma = float(kModuleBlurSigma);
    glass.auraSpread = float(kAuraSpread);
    // The modules keep their own blur, so it and the frost come and go apart.
    glass.auraSigma = float(kFrostSigma);
    glass.auraJoined = true;
    glass.itemsReadAura = false;
    const float tint[4] = {0, 0, 0, float(kFrostShade)};
    std::copy(tint, tint + 4, glass.auraTint);
    return glass;
}

ui::Color moduleTextColor()
{
    return rgba(1, 1, 1, 0.95);
}

ui::Color moduleSecondaryTextColor()
{
    return rgba(1, 1, 1, 0.6);
}

ui::Color moduleFillColor(bool pressed)
{
    return rgba(1, 1, 1, pressed ? 0.26 : 0.16);
}

ui::Color moduleFillColor(const ui::View *view, bool pressed)
{
    if (dark(view))
        return moduleFillColor(pressed);
    return rgba(0, 0, 0, pressed ? 0.16 : 0.08);
}

ui::Color moduleOnColor(bool pressed)
{
    return pressed ? rgba(0.86, 0.86, 0.88, 1) : rgba(1, 1, 1, 1);
}

ui::Color moduleOnGlyphColor()
{
    return theme().highlight;
}

ui::Color moduleCircleOnGlyphColor()
{
    return rgba(0, 0, 0, 0.85);
}

ui::Color moduleChevronColor()
{
    return rgba(1, 1, 1, 0.55);
}

ui::Color statusSurfaceColor(const ui::View *view)
{
    return dark(view) ? ui::Color::rgb(0x242529) : ui::Color::rgb(0xFAFAFC);
}

ui::Color textColor(const ui::View *view, double opacity)
{
    const ui::Color text = palette(view).text;
    return text.withAlpha(text.a / 255.0 * opacity);
}

static double srgbToLinear(double value)
{
    return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
}

double relativeLuminance(double red, double green, double blue)
{
    return 0.2126 * srgbToLinear(red / 255.0) + 0.7152 * srgbToLinear(green / 255.0)
            + 0.0722 * srgbToLinear(blue / 255.0);
}

bool prefersWhite(double luminance)
{
    return 1.05 / (luminance + 0.05) >= 3.0;
}

bool isDark(ui::Color background)
{
    return prefersWhite(relativeLuminance(background.r, background.g, background.b));
}

ui::Color on(ui::Color background, double alpha)
{
    return isDark(background) ? rgba(1, 1, 1, alpha) : rgba(0, 0, 0, alpha);
}

ui::Color shade(ui::Color base, double amount)
{
    const double target = isDark(base) ? 1.0 : 0.0;
    const auto towards = [amount, target](uint8_t channel) {
        const double value = channel / 255.0;
        return uint8_t(std::lround((value + (target - value) * amount) * 255));
    };
    return {towards(base.r), towards(base.g), towards(base.b), base.a};
}

ui::RectF parityPlate(const ui::RectF &slot, double glyph, double scale)
{
    const int slotPixels = int(std::lround(slot.width * scale));
    const int pixels = slotPixels - ((slotPixels - int(std::lround(glyph * scale))) % 2);
    const double size = pixels / scale;
    return {slot.x + (slot.width - size) / 2, slot.y + (slot.height - size) / 2, size, size};
}

std::string artwork(std::string_view name, bool white)
{
    return shellDataFile(std::string("controlcenter/") + (white ? "dark/" : "light/") + std::string(name)
                         + ".svg");
}

std::string artwork(std::string_view name)
{
    return shellDataFile(std::string("controlcenter/") + std::string(name) + ".svg");
}

double cubicBezier(double x1, double y1, double x2, double y2, double t)
{
    const auto sample = [](double a, double b, double s) {
        return 3 * a * s * (1 - s) * (1 - s) + 3 * b * s * s * (1 - s) + s * s * s;
    };
    double low = 0;
    double high = 1;
    double s = t;
    for (int i = 0; i < 40; ++i) {
        const double x = sample(x1, x2, s);
        if (std::abs(x - t) < 1e-7)
            break;
        if (x < t)
            low = s;
        else
            high = s;
        s = (low + high) / 2;
    }
    return sample(y1, y2, s);
}

double glide(double t)
{
    return cubicBezier(0.25, 1, 0.5, 1, t);
}

} // namespace cutefish::shell::panel
