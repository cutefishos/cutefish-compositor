// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/controlcenter/panel_style.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <unordered_set>

#include "shell/shell_data.h"
#include "shell/shell_style.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace cutefish::shell::panel {

static ui::Color rgba(double red, double green, double blue, double alpha)
{
    return {uint8_t(std::lround(red * 255)), uint8_t(std::lround(green * 255)),
            uint8_t(std::lround(blue * 255)), uint8_t(std::lround(alpha * 255))};
}

bool dark()
{
    return ui::Theme::current().darkMode;
}

ui::Color tileColor()
{
    return dark() ? rgba(1, 1, 1, 0.12) : rgba(1, 1, 1, 0.55);
}

ui::Color tileInkColor()
{
    return ui::Theme::current().secondBackground;
}

ui::Color secondaryTextColor()
{
    return dark() ? rgba(1, 1, 1, 0.6) : ui::Theme::current().disabledText;
}

render::GlassParams panelGlass()
{
    return dark() ? popupGlass(0.17, 0.17, 0.19, 0.6) : popupGlass(1, 1, 1, 0.6);
}

ui::Color statusSurfaceColor()
{
    return dark() ? ui::Color::rgb(0x242529) : ui::Color::rgb(0xFAFAFC);
}

ui::Color textColor(double opacity)
{
    const ui::Color text = ui::Theme::current().text;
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

void paintTile(ui::Painter &painter, const ui::RectF &rect)
{
    // One gap from the Control Center's corner, whatever radius the look gives it.
    const double radius =
            std::max(0.0, componentRadius(ShellComponent::ControlCenter, kPanelRadius) - (kPanelRadius - kTileRadius));
    painter.drawOuterShadow(rect, radius, ui::themeCorners(), kTileShadowSigma,
                            dark() ? rgba(0, 0, 0, 0.24) : rgba(0, 0, 0, 0.08), {0, kTileShadowOffset});
    painter.fillRoundedRect(rect, radius, tileColor(), ui::themeCorners());
}

// The SVG files of the look's icons folder, as paths under it: listed once
// for each style set, so finding an icon reads no disk.
static const std::unordered_set<std::string> &packIcons()
{
    static std::unordered_set<std::string> s_icons;
    static uint64_t s_generation = ~uint64_t(0);
    if (s_generation == shellStyleGeneration())
        return s_icons;
    s_generation = shellStyleGeneration();
    s_icons.clear();
    const std::string &directory = shellStyle().controlCenter.iconsDirectory;
    if (directory.empty())
        return s_icons;
    for (const char *folder : {"", "light/", "dark/"}) {
        std::error_code error;
        for (std::filesystem::directory_iterator entry(directory + "/" + folder, error), end; !error && entry != end;
             entry.increment(error)) {
            const std::filesystem::path &path = entry->path();
            std::error_code ignored;
            if (path.extension() == ".svg" && entry->is_regular_file(ignored) && !entry->is_symlink(ignored)
                && entry->file_size(ignored) <= kPackIconBytes)
                s_icons.insert(folder + path.filename().string());
        }
    }
    return s_icons;
}

static std::string packOrBuiltIn(const std::string &file)
{
    const std::string &directory = shellStyle().controlCenter.iconsDirectory;
    if (!directory.empty() && packIcons().contains(file))
        return directory + "/" + file;
    return shellDataFile("controlcenter/" + file);
}

std::string artwork(std::string_view name, bool white)
{
    return packOrBuiltIn((white ? "dark/" : "light/") + std::string(name) + ".svg");
}

std::string artwork(std::string_view name)
{
    return packOrBuiltIn(std::string(name) + ".svg");
}

bool hasPackArtwork(std::string_view name)
{
    if (shellStyle().controlCenter.iconsDirectory.empty())
        return false;
    const std::unordered_set<std::string> &icons = packIcons();
    return icons.contains("light/" + std::string(name) + ".svg") && icons.contains("dark/" + std::string(name) + ".svg");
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
