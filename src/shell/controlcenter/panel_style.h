// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_CONTROLCENTER_PANEL_STYLE_H_
#define CUTEFISH_SHELL_CONTROLCENTER_PANEL_STYLE_H_

#include <chrono>
#include <string>
#include <string_view>

#include "render/glass.h"
#include "shell/shell_glass.h"
#include "ui/geometry.h"
#include "ui/theme.h"

namespace cutefish::ui {
class Painter;
class View;
}

namespace cutefish::shell::panel {

inline constexpr double kPopupMargin = 6;
inline constexpr double kPanelRadius = 16;
// The Control Center's modules keep this far from the screen's edge and
// below the bar.
inline constexpr double kControlCenterMargin = 16;
// The Control Center's modules: a grid of separate glass pieces.
inline constexpr double kModuleCell = 64;
inline constexpr double kModuleGap = 12;
// A slider tile's corners, and Now Playing's, drawn as the theme's continuous corners.
inline constexpr double kModuleRadius = 22;
inline constexpr double kMediaRadius = 28;
// Heavier than the toolkit's, so white ink holds over bright glass.
inline constexpr int kModuleTitleWeight = 700;
inline constexpr int kModuleDetailWeight = 500;
// The faded frost behind the modules reaches this far past them, a long
// fade so it has no visible start.
inline constexpr double kAuraSpread = 160;
// The frost darkens what is behind it this much at its strongest, so the
// modules' white ink reads over a white window.
inline constexpr double kFrostShade = 0.06;
// The frost's blur of what is behind it; the modules' own, apart from it, as
// they had over the frost before.
inline constexpr double kFrostSigma = 1.6;
inline constexpr double kModuleBlurSigma = 2.3;

// The Control Center wears one material whatever the appearance: the current
// theme with the dark palette's colours (the accent stays).
const ui::Theme &theme();
// Views under `root` take the Control Center's palette; the menu bar's own
// panels, shown on their own, follow the appearance.
void setControlCenterRoot(const ui::View *root, bool controlCenter);
bool inControlCenter(const ui::View *view);
// The Control Center's palette inside it, else the appearance's.
const ui::Theme &palette(const ui::View *view);
// A level's fill and a selected choice: white inside the Control Center, the
// accent in a menu bar panel on its own.
ui::Color levelFillColor(const ui::View *view);
bool dark(const ui::View *view);
ui::Color tileInkColor();
ui::Color secondaryTextColor(const ui::View *view);
// The modules' shared backdrop, their blur and the frost that fades out
// around them; presentSurface() takes it to a presence.
render::GlassParams moduleBackdrop();
// The flat discs and fills on module glass.
ui::Color moduleTextColor();
ui::Color moduleSecondaryTextColor();
ui::Color moduleFillColor(bool pressed = false);
ui::Color moduleFillColor(const ui::View *view, bool pressed = false);
ui::Color moduleOnColor(bool pressed = false);
// A glyph on a pill's white disc: the accent.
ui::Color moduleOnGlyphColor();
// A glyph on a lit circle module, which is all disc: near black, not the
// accent.
ui::Color moduleCircleOnGlyphColor();
// The chevron a module shows under the pointer when it opens a detail page.
ui::Color moduleChevronColor();
// How long a module's hover affordances (the chevron, a slider's knob) take
// to fade in or out.
inline constexpr std::chrono::milliseconds kHoverFade {150};
ui::Color statusSurfaceColor(const ui::View *view);
ui::Color textColor(const ui::View *view, double opacity = 1);

// WCAG relative luminance of sRGB 0-255 channels.
double relativeLuminance(double red, double green, double blue);
bool prefersWhite(double luminance);
bool isDark(ui::Color background);
ui::Color on(ui::Color background, double alpha);
ui::Color shade(ui::Color base, double amount);

ui::RectF parityPlate(const ui::RectF &slot, double glyph, double scale);

double cubicBezier(double x1, double y1, double x2, double y2, double t);
double glide(double t);

// `white` picks dark/<name>.svg, else light/<name>.svg, under controlcenter/.
std::string artwork(std::string_view name, bool white);
std::string artwork(std::string_view name);

} // namespace cutefish::shell::panel

#endif // CUTEFISH_SHELL_CONTROLCENTER_PANEL_STYLE_H_
