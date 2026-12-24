// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/dock/dock_settings.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cmath>

#include "base/settings.h"
#include "shell/common/file_thread.h"

namespace cutefish::shell {

static constexpr std::chrono::milliseconds kIconSizeSaveDelay(300);

DockSettings::DockSettings(std::string path)
    : m_path(std::move(path))
{
    m_iconSizeSave.setSingleShot(true);
    m_iconSizeSave.onTimeout = [this] { write("Dock/IconSize", m_iconSize); };
    m_iconGapSave.setSingleShot(true);
    m_iconGapSave.onTimeout = [this] { write("Dock/IconGap", m_iconGap); };
    m_magnifiedIconSizeSave.setSingleShot(true);
    m_magnifiedIconSizeSave.onTimeout = [this] { write("Dock/MagnifiedIconSize", m_magnifiedIconSize); };

    m_load = runOnFileThread([path = m_path] { return load(path); },
                             [this](Values values) {
                                 const bool iconSize = values.iconSize != m_iconSize;
                                 const bool iconGap = values.iconGap != m_iconGap;
                                 const bool direction = values.direction != m_direction;
                                 const bool visibility = values.visibility != m_visibility;
                                 const bool style = values.style != m_style;
                                 const bool tint = values.glassTint != m_glassTint;
                                 const bool area = values.minimizedArea != m_minimizedArea;
                                 const bool launchpad = values.showLaunchpad != m_showLaunchpad;
                                 const bool effect = values.minimizeEffect != m_minimizeEffect;
                                 const bool magnifiedSize = values.magnifiedIconSize != m_magnifiedIconSize;
                                 m_iconSize = values.iconSize;
                                 m_iconGap = values.iconGap;
                                 m_direction = values.direction;
                                 m_visibility = values.visibility;
                                 m_style = values.style;
                                 m_edgeMargins = values.edgeMargins;
                                 m_glassTint = values.glassTint;
                                 m_minimizedArea = values.minimizedArea;
                                 m_showLaunchpad = values.showLaunchpad;
                                 m_minimizeEffect = values.minimizeEffect;
                                 m_magnifiedIconSize = values.magnifiedIconSize;
                                 m_ready = true;
                                 ready();
                                 if (iconSize)
                                     iconSizeChanged();
                                 if (iconGap)
                                     iconGapChanged();
                                 if (direction)
                                     directionChanged();
                                 if (visibility)
                                     visibilityChanged();
                                 if (style)
                                     styleChanged();
                                 if (tint)
                                     glassTintChanged();
                                 if (area)
                                     minimizedAreaChanged();
                                 if (launchpad)
                                     showLaunchpadChanged();
                                 if (effect)
                                     minimizeEffectChanged();
                                 if (magnifiedSize)
                                     magnifiedIconSizeChanged();
                             });
}

DockSettings::Values DockSettings::load(const std::string &path)
{
    base::Settings settings(path);
    if (!settings.contains("Dock/IconSize"))
        settings.setValue("Dock/IconSize", kBaseIconSize);
    if (!settings.contains("Dock/Direction"))
        settings.setValue("Dock/Direction", int(Bottom));
    if (!settings.contains("Dock/Visibility"))
        settings.setValue("Dock/Visibility", int(AlwaysShow));
    if (!settings.contains("Dock/Style"))
        settings.setValue("Dock/Style", int(Floating));
    if (!settings.contains("Dock/EdgeMargins"))
        settings.setValue("Dock/EdgeMargins", 10);
    if (!settings.contains("Dock/GlassTint"))
        settings.setValue("Dock/GlassTint", 0.5);
    if (!settings.contains("Dock/MinimizedArea"))
        settings.setValue("Dock/MinimizedArea", true);
    if (!settings.contains("Dock/ShowLaunchpad"))
        settings.setValue("Dock/ShowLaunchpad", true);
    if (!settings.contains("Dock/MinimizeEffect"))
        settings.setValue("Dock/MinimizeEffect", int(Scale));
    if (!settings.contains("Dock/MagnifiedIconSize"))
        settings.setValue("Dock/MagnifiedIconSize", 0);
    settings.sync();

    Values values;
    values.iconSize = int(settings.intValue("Dock/IconSize", kBaseIconSize));
    if (settings.contains("Dock/IconGap"))
        values.iconGap = int(std::clamp<int64_t>(settings.intValue("Dock/IconGap", -1), -1, kMaxIconGap));
    values.direction = Direction(settings.intValue("Dock/Direction", Bottom));
    values.visibility = Visibility(settings.intValue("Dock/Visibility", AlwaysShow));
    values.style = settings.intValue("Dock/Style", Floating) == int(Docked) ? Docked : Floating;
    values.edgeMargins = int(settings.intValue("Dock/EdgeMargins", 10));
    values.glassTint = std::clamp(settings.doubleValue("Dock/GlassTint", 0.5), 0.0, 1.0);
    values.minimizedArea = settings.boolValue("Dock/MinimizedArea", true);
    values.showLaunchpad = settings.boolValue("Dock/ShowLaunchpad", true);
    values.minimizeEffect =
            scene::minimizeEffectFromInt(int(settings.intValue("Dock/MinimizeEffect", int(Scale))));
    values.magnifiedIconSize = int(std::clamp<int64_t>(settings.intValue("Dock/MagnifiedIconSize", 0), 0,
                                                       kLargestMagnifiedIconSize));
    return values;
}

void DockSettings::write(const char *key, double value)
{
    const std::string name = key;
    writeSettings(m_path, [name, value](base::Settings &settings) {
        if (name == "Dock/GlassTint")
            settings.setValue(name, value);
        else
            settings.setValue(name, int64_t(value));
    });
}

void DockSettings::setIconSize(int iconSize)
{
    if (m_iconSize == iconSize)
        return;
    m_iconSize = iconSize;
    m_iconSizeSave.start(kIconSizeSaveDelay);
    iconSizeChanged();
}

void DockSettings::setIconGap(int iconGap)
{
    iconGap = iconGap < 0 ? -1 : std::clamp(iconGap, 0, kMaxIconGap);
    if (m_iconGap == iconGap)
        return;
    m_iconGap = iconGap;
    m_iconGapSave.start(kIconSizeSaveDelay);
    iconGapChanged();
}

void DockSettings::setDirection(Direction direction)
{
    if (m_direction == direction)
        return;
    m_direction = direction;
    write("Dock/Direction", direction);
    directionChanged();
}

void DockSettings::setVisibility(Visibility visibility)
{
    if (m_visibility == visibility)
        return;
    m_visibility = visibility;
    write("Dock/Visibility", visibility);
    visibilityChanged();
}

void DockSettings::setStyle(Style style)
{
    style = style == Docked ? Docked : Floating;
    if (m_style == style)
        return;
    m_style = style;
    write("Dock/Style", style);
    styleChanged();
}

void DockSettings::setGlassTint(double tint)
{
    tint = std::isfinite(tint) ? std::clamp(tint, 0.0, 1.0) : 0.5;
    if (std::abs(m_glassTint - tint) < 1e-12)
        return;
    m_glassTint = tint;
    write("Dock/GlassTint", tint);
    glassTintChanged();
}

void DockSettings::setMinimizedArea(bool enabled)
{
    if (m_minimizedArea == enabled)
        return;
    m_minimizedArea = enabled;
    writeSettings(m_path, [enabled](base::Settings &settings) { settings.setValue("Dock/MinimizedArea", enabled); });
    minimizedAreaChanged();
}

void DockSettings::setShowLaunchpad(bool show)
{
    if (m_showLaunchpad == show)
        return;
    m_showLaunchpad = show;
    writeSettings(m_path, [show](base::Settings &settings) { settings.setValue("Dock/ShowLaunchpad", show); });
    showLaunchpadChanged();
}

void DockSettings::setMinimizeEffect(MinimizeEffect effect)
{
    effect = scene::minimizeEffectFromInt(int(effect));
    if (m_minimizeEffect == effect)
        return;
    m_minimizeEffect = effect;
    write("Dock/MinimizeEffect", int(effect));
    minimizeEffectChanged();
}

void DockSettings::setMagnifiedIconSize(int size)
{
    size = std::clamp(size, 0, kLargestMagnifiedIconSize);
    if (m_magnifiedIconSize == size)
        return;
    m_magnifiedIconSize = size;
    m_magnifiedIconSizeSave.start(kIconSizeSaveDelay);
    magnifiedIconSizeChanged();
}

} // namespace cutefish::shell
