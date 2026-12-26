// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_DOCK_DOCK_SETTINGS_H_
#define CUTEFISH_SHELL_DOCK_DOCK_SETTINGS_H_

#include <string>

#include "base/signal.h"
#include "base/thread_pool.h"
#include "base/timer.h"
#include "scene/animation_types.h"

namespace cutefish::shell {

// Missing keys are written with their defaults; the defaults stand until
// isReady().
class DockSettings
{
public:
    enum Direction {
        Left = 0,
        Bottom,
        Right,
    };

    enum Visibility {
        AlwaysShow = 0,
        AlwaysHide,
        IntellHide,
    };

    enum Style {
        Floating = 0,
        Docked,
    };

    using MinimizeEffect = scene::MinimizeEffect;
    using enum scene::MinimizeEffect;

    static constexpr int kBaseIconSize = 54;
    static constexpr int kLargestMagnifiedIconSize = 128;
    static constexpr int kMaxIconGap = 48;

    explicit DockSettings(std::string path);

    bool isReady() const { return m_ready; }

    int iconSize() const { return m_iconSize; }
    void setIconSize(int iconSize);
    // -1 scales proportionally with iconSize.
    int iconGap() const { return m_iconGap; }
    void setIconGap(int iconGap);
    Direction direction() const { return m_direction; }
    void setDirection(Direction direction);
    Visibility visibility() const { return m_visibility; }
    void setVisibility(Visibility visibility);
    Style style() const { return m_style; }
    void setStyle(Style style);
    int edgeMargins() const { return m_edgeMargins; }
    double glassTint() const { return m_glassTint; }
    // Clamped to 0..1; not a number is the default.
    void setGlassTint(double tint);
    bool minimizedArea() const { return m_minimizedArea; }
    void setMinimizedArea(bool enabled);
    bool showLaunchpad() const { return m_showLaunchpad; }
    void setShowLaunchpad(bool show);
    MinimizeEffect minimizeEffect() const { return m_minimizeEffect; }
    void setMinimizeEffect(MinimizeEffect effect);
    // 0 for none.
    int magnifiedIconSize() const { return m_magnifiedIconSize; }
    bool magnification() const { return m_magnifiedIconSize > 0; }
    void setMagnifiedIconSize(int size);

    base::Signal<> ready;
    base::Signal<> iconSizeChanged;
    base::Signal<> iconGapChanged;
    base::Signal<> directionChanged;
    base::Signal<> visibilityChanged;
    base::Signal<> styleChanged;
    base::Signal<> glassTintChanged;
    base::Signal<> minimizedAreaChanged;
    base::Signal<> showLaunchpadChanged;
    base::Signal<> minimizeEffectChanged;
    base::Signal<> magnifiedIconSizeChanged;

private:
    struct Values {
        int iconSize = kBaseIconSize;
        int iconGap = -1;
        Direction direction = Bottom;
        Visibility visibility = AlwaysShow;
        Style style = Floating;
        int edgeMargins = 10;
        double glassTint = 0.5;
        bool minimizedArea = true;
        bool showLaunchpad = true;
        MinimizeEffect minimizeEffect = Scale;
        int magnifiedIconSize = 0;
    };

    static Values load(const std::string &path);
    void write(const char *key, double value);

    std::string m_path;
    bool m_ready = false;
    int m_iconSize = kBaseIconSize;
    int m_iconGap = -1;
    Direction m_direction = Bottom;
    Visibility m_visibility = AlwaysShow;
    Style m_style = Floating;
    int m_edgeMargins = 10;
    double m_glassTint = 0.5;
    bool m_minimizedArea = true;
    bool m_showLaunchpad = true;
    MinimizeEffect m_minimizeEffect = Scale;
    int m_magnifiedIconSize = 0;
    base::Timer m_iconSizeSave;
    base::Timer m_iconGapSave;
    base::Timer m_magnifiedIconSizeSave;
    base::Job m_load;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_DOCK_DOCK_SETTINGS_H_
