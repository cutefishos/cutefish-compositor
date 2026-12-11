// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_CONTROLCENTER_PANEL_STYLE_H_
#define CUTEFISH_SHELL_CONTROLCENTER_PANEL_STYLE_H_

#include <cstdint>
#include <string>
#include <string_view>

#include "render/glass.h"
#include "ui/geometry.h"

namespace cutefish::ui {
class Painter;
}

namespace cutefish::shell::panel {

inline constexpr double kPopupMargin = 6;
inline constexpr double kPanelRadius = 16;
inline constexpr double kTileRadius = 12;
// A tile's share of the shell's card shadow: about the width it always had.
inline constexpr double kTileShadowScale = 0.3;

bool dark();
ui::Color tileColor();
ui::Color tileInkColor();
ui::Color secondaryTextColor();
render::GlassParams panelGlass();
ui::Color statusSurfaceColor();
ui::Color textColor(double opacity = 1);

// WCAG relative luminance of sRGB 0-255 channels.
double relativeLuminance(double red, double green, double blue);
bool prefersWhite(double luminance);
bool isDark(ui::Color background);
ui::Color on(ui::Color background, double alpha);
ui::Color shade(ui::Color base, double amount);

ui::RectF parityPlate(const ui::RectF &slot, double glyph, double scale);
void paintTile(ui::Painter &painter, const ui::RectF &rect);

double cubicBezier(double x1, double y1, double x2, double y2, double t);
double glide(double t);

// `white` picks dark/<name>.svg, else light/<name>.svg, under controlcenter/;
// the look's own file of that name where its pack holds one.
std::string artwork(std::string_view name, bool white);
std::string artwork(std::string_view name);
// Whether the look's pack holds `name` for both surfaces, for artwork that
// has no built-in file to fall back to.
bool hasPackArtwork(std::string_view name);
// A pack's icon larger than this is left out.
inline constexpr uintmax_t kPackIconBytes = 64 * 1024;

} // namespace cutefish::shell::panel

#endif // CUTEFISH_SHELL_CONTROLCENTER_PANEL_STYLE_H_
