// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/controlcenter/panel_style.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <unordered_set>
#include <vector>

#include "render/damage.h"
#include "render/renderer.h"
#include "shell/shell_data.h"
#include "shell/shell_style.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "ui/view.h"

namespace cutefish::shell::panel {

static ui::Color rgba(double red, double green, double blue, double alpha)
{
    return {uint8_t(std::lround(red * 255)), uint8_t(std::lround(green * 255)),
            uint8_t(std::lround(blue * 255)), uint8_t(std::lround(alpha * 255))};
}

static constexpr ui::Color kWhite = ui::Color::rgb(0xFFFFFF);

bool dark()
{
    return ui::Theme::current().darkMode;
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

static bool keepsDark()
{
    return shellStyle().controlCenter.appearance == PanelAppearance::Dark;
}

bool controlCenterDark()
{
    return keepsDark() || dark();
}

// The theme with the dark palette's colours, made once per theme.
static const ui::Theme &darkPalette()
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

// Only a look that keeps the Control Center dark has views look for it.
bool keptDark(const ui::View *view)
{
    return keepsDark() && !dark() && inControlCenter(view);
}

const ui::Theme &palette(const ui::View *view)
{
    return keptDark(view) ? darkPalette() : ui::Theme::current();
}

bool dark(const ui::View *view)
{
    return palette(view).darkMode;
}

std::optional<ui::Color> ink(const ui::View *view)
{
    return keptDark(view) ? std::optional<ui::Color>(darkPalette().text) : std::nullopt;
}

ui::Color tileColor(const ui::View *view)
{
    return dark(view) ? rgba(1, 1, 1, 0.12) : rgba(1, 1, 1, 0.55);
}

ui::Color tileInkColor(const ui::View *view)
{
    return palette(view).secondBackground;
}

ui::Color secondaryTextColor(const ui::View *view)
{
    return dark(view) ? rgba(1, 1, 1, 0.6) : palette(view).disabledText;
}

render::GlassParams panelGlass(bool dark)
{
    return dark ? popupGlass(0.17, 0.17, 0.19, 0.6) : popupGlass(1, 1, 1, 0.6);
}

render::GlassParams panelGlass()
{
    return panelGlass(dark());
}

render::GlassParams controlCenterGlass()
{
    const bool dark = controlCenterDark();
    return componentGlass(ShellComponent::ControlCenter, panelGlass(dark), dark);
}

bool separateModules()
{
    return shellStyle().controlCenter.modules == ModulesStyle::Separate;
}

render::GlassParams moduleGlass()
{
    const bool dark = controlCenterDark();
    return shell::moduleGlass(panelGlass(dark), dark);
}

render::GlassParams mediaGlass()
{
    const bool dark = controlCenterDark();
    return shell::mediaGlass(panelGlass(dark), dark);
}

render::GlassParams fittedGlass(render::GlassParams glass, double side)
{
    if (side <= 0)
        return glass;
    const float bevel = glassFixed(side / 2);
    if (bevel < glass.bevel) {
        // The lens keeps its depth in step with its lip.
        glass.depth = glassFixed(glass.depth * bevel / glass.bevel);
        glass.bevel = bevel;
    }
    glass.displacement = std::min(glass.displacement, glassFixed(0.9 * side));
    return glass;
}

static render::GlassParams liquidSliderGlass(render::GlassParams glass, double side)
{
    // The liquid-glass recipe: a 22 px lens band with a steep superellipse
    // dome (max_z 88) and a 10.5 px bend on large glass, scaled down together
    // for smaller pieces so a knob and a track keep the same slopes.
    const float band = float(std::max(1.0, std::min(22.0, side * 0.5)));
    const float lensScale = band / 22.0f;
    glass.bevel = glassFixed(band);
    glass.depth = glassFixed(band * 4.0f);
    glass.ior = 2.4f;
    glass.profile = 3.6f;
    glass.displacement = std::min(glass.displacement, glassFixed(10.5f * lensScale));
    glass.lightAngle = 90.0f;
    glass.backdropHighlight = 1.0f;
    glass.sampleReach = float(std::ceil(render::lensBend(glass))) + 2;
    return glass;
}

render::GlassParams sliderTrackGlass(bool line, double side)
{
    render::GlassParams glass;
    glass.enabled = true;
    glass.blurSigma = 0;
    glass.displacement = 10.5f;
    glass.chroma = 0.015f;
    glass.saturation = 1.1f;
    glass.rim = 0.52f;
    glass.rimWidth = line ? 1.4f : 1.6f;
    glass.rimStyle = render::GlassRim::Line;
    glass.tintRed = 0.98f;
    glass.tintGreen = 0.99f;
    glass.tintBlue = 1.0f;
    glass.tintAlpha = 0.02f;
    glass.specularIntensity = 0;
    glass.sheen = 0;
    glass.ambientOcclusion = 0.65f;
    glass.ambientOcclusionRadius = 1.0f;
    return liquidSliderGlass(glass, side);
}

render::GlassParams sliderKnobGlass(bool line, double side)
{
    render::GlassParams glass;
    glass.enabled = true;
    glass.blurSigma = 0;
    glass.displacement = 10.5f;
    glass.chroma = 0.02f;
    glass.saturation = 1.12f;
    glass.rim = 0.55f;
    glass.rimWidth = line ? 1.8f : 2.3f;
    glass.rimStyle = render::GlassRim::Line;
    glass.tintRed = 1;
    glass.tintGreen = 1;
    glass.tintBlue = 1;
    glass.tintAlpha = 0.04f;
    glass.specularIntensity = 0.12f;
    glass.shininess = 42;
    glass.sheen = 0.04f;
    glass.ambientOcclusion = 0.65f;
    glass.ambientOcclusionRadius = 1.2f;
    return liquidSliderGlass(glass, side);
}

render::GlassParams sliderLensGlass(double side)
{
    render::GlassParams glass;
    glass.enabled = true;
    glass.blurSigma = 0;
    glass.ignoresOpaqueBackdrop = true;
    glass.displacement = 10.5f;
    glass.chroma = 0.02f;
    glass.saturation = 1.12f;
    glass.rim = 0.6f;
    glass.rimWidth = 2.6f;
    glass.rimStyle = render::GlassRim::Line;
    glass.tintRed = 1;
    glass.tintGreen = 1;
    glass.tintBlue = 1;
    glass.tintAlpha = 0;
    glass.specularIntensity = 0.10f;
    glass.shininess = 42;
    glass.sheen = 0.03f;
    glass.ambientOcclusion = 0.65f;
    glass.ambientOcclusionRadius = 1.2f;
    return liquidSliderGlass(glass, side);
}

render::GlassParams sliderGlassBackdrop()
{
    render::GlassParams glass;
    glass.enabled = true;
    glass.blurSigma = 0;
    glass.ignoresOpaqueBackdrop = true;
    // The farthest bend and colour split any slider piece asks for, so the
    // window captures enough for the track, the knob and the lifted lens.
    glass.displacement = 10.5f;
    glass.chroma = 0.02f;
    glass.saturation = 1;
    glass.rim = 1;
    glass.rimStyle = render::GlassRim::Line;
    glass.tintAlpha = 0;
    glass.sampleReach = float(std::ceil(render::lensBend(glass))) + 2;
    return glass;
}

double moduleRadius()
{
    // Whole pixels, as the Control Center's own.
    if (const std::optional<double> radius = shellStyle().controlCenter.moduleRadius)
        return std::round(*radius);
    return componentRadius(ShellComponent::ControlCenter, kPanelRadius);
}

double mediaRadius()
{
    if (const std::optional<double> radius = shellStyle().controlCenter.mediaRadius)
        return std::round(*radius);
    return moduleRadius();
}

render::GlassParams moduleBackdrop()
{
    render::GlassParams glass = moduleGlass();
    const FrostStyle &frost = shellStyle().controlCenter.frost;
    if (!frost.spread || *frost.spread <= 0 || render::opaqueBackdrop())
        return glass;
    // One field behind all the modules, which keep to their own blur.
    glass.auraSpread = float(*frost.spread);
    glass.auraSigma = frost.blur ? glassFixed(*frost.blur) : 0;
    glass.auraJoined = true;
    glass.itemsReadAura = false;
    glass.auraTint[3] = float(frost.shade.value_or(0));
    return glass;
}

// The look's colours for the appearance `view` draws in.
static const ModuleColors &lookColors(const ui::View *view)
{
    const ControlCenterStyle &style = shellStyle().controlCenter;
    return dark(view) ? style.colorsDark : style.colorsLight;
}

static std::optional<ui::Color> lookColor(const std::optional<GlassColor> &color)
{
    if (!color)
        return std::nullopt;
    return rgba(color->red, color->green, color->blue, color->alpha);
}

ui::Color plateColor(const ui::View *view, bool pressed)
{
    const ui::Color surface = tileInkColor(view);
    const bool darkSurface = isDark(surface);
    return on(surface, pressed ? (darkSurface ? 0.22 : 0.18) : (darkSurface ? 0.11 : 0.08));
}

ui::Color moduleTextColor(const ui::View *view)
{
    return lookColor(lookColors(view).ink).value_or(palette(view).text);
}

ui::Color moduleFillColor(const ui::View *view, bool pressed)
{
    const ModuleColors &colors = lookColors(view);
    if (const std::optional<ui::Color> fill = lookColor(pressed ? colors.fillPressed : colors.fill))
        return *fill;
    return plateColor(view, pressed);
}

ui::Color moduleChevronColor(const ui::View *view)
{
    if (const std::optional<ui::Color> chevron = lookColor(lookColors(view).chevron))
        return *chevron;
    return secondaryTextColor(view);
}

std::optional<ui::Color> moduleTrackColor(const ui::View *view)
{
    return lookColor(lookColors(view).track);
}

std::optional<ui::Color> moduleKnobColor(const ui::View *view)
{
    return lookColor(lookColors(view).knob);
}

std::optional<ui::Color> moduleKnobShadowColor(const ui::View *view)
{
    return lookColor(lookColors(view).knobShadow);
}

static bool litWhite(const ui::View *view)
{
    return shellStyle().controlCenter.moduleOn == ModuleOnStyle::White && inControlCenter(view);
}

ui::Color moduleOnColor(const ui::View *view, bool pressed)
{
    if (litWhite(view)) {
        if (!pressed)
            return kWhite;
        return lookColor(lookColors(view).onPressed).value_or(shade(kWhite, 0.2));
    }
    const ui::Color highlight = ui::Theme::current().highlight;
    return pressed ? shade(highlight, 0.2) : highlight;
}

ui::Color moduleOnGlyphColor(const ui::View *view, bool allDisc)
{
    if (!litWhite(view))
        return kWhite;
    if (!allDisc)
        return ui::Theme::current().highlight;
    // The light palette's ink reads on white.
    static const ui::Color lightInk = ui::Theme::light().text;
    return lookColor(lookColors(view).onGlyph).value_or(lightInk);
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

double tileRadius()
{
    // One gap from the Control Center's corner, whatever radius the look gives it.
    return std::max(0.0, componentRadius(ShellComponent::ControlCenter, kPanelRadius) - (kPanelRadius - kTileRadius));
}

void paintGlassButton(ui::Painter &painter, const ui::RectF &rect, double radius, ui::Color base, double strength,
                      bool shadow, bool continuous)
{
    if (rect.width <= 0 || rect.height <= 0)
        return;
    const ui::Corners corners = continuous ? ui::Corners::Continuous : ui::Corners::Circular;
    const auto scaled = [](ui::Color color, double factor) {
        const auto channel = [factor](uint8_t value) {
            return uint8_t(std::max(0L, std::min(255L, std::lround(value * factor))));
        };
        return ui::Color {channel(color.r), channel(color.g), channel(color.b), color.a};
    };
    const auto alphaScaled = [](ui::Color color, double factor) {
        return ui::Color {color.r, color.g, color.b,
                          uint8_t(std::max(0L, std::min(255L, std::lround(color.a * factor))))};
    };
    if (shadow) {
        const double sigma = (3 * painter.scale() + 1) / 3.3333 / painter.scale();
        painter.drawShadow(rect, radius, sigma,
                           rgba(0, 0, 0, 0.18 * strength * (base.a / 255.0)), {0, 1});
    }
    // Tinted glass: only a slight crown-to-foot variation, never a white cap.
    const ui::Color top = base.a < 250
            ? alphaScaled(base, 1.18)
            : ui::Color {uint8_t(std::lround(base.r + (255 - base.r) * 0.07)),
                         uint8_t(std::lround(base.g + (255 - base.g) * 0.07)),
                         uint8_t(std::lround(base.b + (255 - base.b) * 0.07)), base.a};
    const ui::Color bottom = base.a < 250 ? alphaScaled(base, 0.86) : scaled(base, 0.90);
    const ui::LinearGradient cylinder {{rect.x, rect.y},
                                       {rect.x, rect.bottom()},
                                       {{0, top}, {0.45, base}, {1, bottom}}};
    painter.fillRoundedRect(rect, radius, cylinder, corners);
    // The lit rim: bright inside the top edge, shaded inside the bottom.
    const double inset = std::max(1.0, std::round(painter.scale())) / painter.scale();
    if (rect.width > 2 * inset && rect.height > 2 * inset && strength > 0) {
        ui::Path outer;
        outer.addRoundedRect(rect, radius, radius);
        const ui::RectF inner = rect.adjusted(inset, inset, -inset, -inset);
        const double innerRadius = std::max(0.0, radius - inset);
        ui::Path core;
        core.addRoundedRect(inner, innerRadius, innerRadius);
        const ui::LinearGradient rim {{rect.x, rect.y},
                                      {rect.x, rect.bottom()},
                                      {{0, kWhite.withAlpha(0.20 * strength)},
                                       {0.35, kWhite.withAlpha(0)},
                                       {0.72, kWhite.withAlpha(0)},
                                       {1, rgba(0, 0, 0, 0.10 * strength)}}};
        painter.fillPath(outer.subtracted(core), rim);
        // The gloss along the crown.
        painter.save();
        painter.clipRoundedRect(rect, radius, corners);
        const ui::RectF glossRect {rect.x, rect.y, rect.width, rect.height * 0.62};
        const ui::LinearGradient gloss {{glossRect.x, glossRect.y},
                                        {glossRect.x, glossRect.bottom()},
                                        {{0, kWhite.withAlpha(0.10 * strength)}, {1, kWhite.withAlpha(0)}}};
        painter.fillRoundedRect(glossRect, std::max(0.0, radius * 0.7), gloss, corners);
        painter.restore();
    }
}

void paintTile(ui::Painter &painter, const ui::RectF &rect, const ui::View *view)
{
    if (separateModules())
        return;
    const double radius = tileRadius();
    painter.drawOuterShadow(rect, radius, ui::themeCorners(), kTileShadowSigma,
                            dark(view) ? rgba(0, 0, 0, 0.24) : rgba(0, 0, 0, 0.08), {0, kTileShadowOffset});
    paintGlassButton(painter, rect, radius, tileColor(view), dark(view) ? 0.35 : 0.55, false, true);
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
