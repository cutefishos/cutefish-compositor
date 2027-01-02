// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_CONTROLCENTER_PANEL_STYLE_H_
#define CUTEFISH_SHELL_CONTROLCENTER_PANEL_STYLE_H_

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "render/glass.h"
#include "ui/geometry.h"

namespace cutefish::ui {
class Painter;
struct Theme;
class View;
}

namespace cutefish::shell::panel {

inline constexpr double kPopupMargin = 6;
inline constexpr double kPanelRadius = 16;
inline constexpr double kTileRadius = 12;
inline constexpr double kCardHeight = 56;
inline constexpr double kTileShadowSigma = 1.5;
inline constexpr double kTileShadowOffset = 1;
// Separate modules sit on a grid of these cells, this far from the screen's
// edge and below the bar.
inline constexpr double kModuleCell = 64;
inline constexpr double kModuleGap = 12;
inline constexpr double kModulesMargin = 16;
// Heavier than the toolkit's, so a separate module's ink holds over bright
// glass.
inline constexpr int kModuleTitleWeight = 700;
inline constexpr int kModuleDetailWeight = 500;
// How long a module's hover affordances (the chevron, a slider's knob) take
// to fade in or out.
inline constexpr std::chrono::milliseconds kHoverFade {150};

bool dark();
// Views under `root` are the Control Center's: where the look keeps it dark
// they take the dark palette whatever the appearance. The bar's own panels
// follow the appearance.
void setControlCenterRoot(const ui::View *root, bool controlCenter);
bool inControlCenter(const ui::View *view);
// Whether the Control Center's own surfaces are dark.
bool controlCenterDark();
// The colours `view` draws with: the theme, with the dark palette's where the
// Control Center keeps it; the accent stays.
const ui::Theme &palette(const ui::View *view);
bool dark(const ui::View *view);
// Whether `view` is in a Control Center the look keeps dark over a light
// appearance.
bool keptDark(const ui::View *view);
// A label's colour under `view` where the Control Center keeps a palette of
// its own; unset elsewhere, where a label follows the appearance by itself.
std::optional<ui::Color> ink(const ui::View *view);
ui::Color tileColor(const ui::View *view);
ui::Color tileInkColor(const ui::View *view);
ui::Color secondaryTextColor(const ui::View *view);
render::GlassParams panelGlass(bool dark);
render::GlassParams panelGlass();
// The Control Center's own glass, with the look's material.
render::GlassParams controlCenterGlass();
// Whether the look draws each Control Center module as its own glass.
bool separateModules();
// A separate module's glass, and its corner where it is neither a pill nor a
// circle; the media module has its own.
render::GlassParams moduleGlass();
render::GlassParams mediaGlass();
// `glass` on a module whose smaller side is `side`: its lens is kept within
// the module, with a lip of at most half the side that bends no further than
// nine tenths of it.
render::GlassParams fittedGlass(render::GlassParams glass, double side);
// A Control Center slider's glass: its track, the knob resting on it, the lens
// a held knob lifts into, and the capture parameters all of them share. `side`
// is the piece's smaller side.
render::GlassParams sliderTrackGlass(bool line, double side);
render::GlassParams sliderKnobGlass(bool line, double side);
render::GlassParams sliderLensGlass(double side);
render::GlassParams sliderGlassBackdrop();
double moduleRadius();
double mediaRadius();
// What the separate modules share: their blur, and the frost around them
// where the look gives one.
render::GlassParams moduleBackdrop();
// The disc of a module that is off, over the tile's ink.
ui::Color plateColor(const ui::View *view, bool pressed = false);
// A separate module's ink, the flat fill of its discs and the chevron it
// shows under the pointer: the look's colours, or the palette's text, a
// tile's disc and its secondary text.
ui::Color moduleTextColor(const ui::View *view);
ui::Color moduleFillColor(const ui::View *view, bool pressed = false);
ui::Color moduleChevronColor(const ui::View *view);
// The look's colours for a slider's line, its knob and the knob's shadow;
// unset, the level track's own.
std::optional<ui::Color> moduleTrackColor(const ui::View *view);
std::optional<ui::Color> moduleKnobColor(const ui::View *view);
std::optional<ui::Color> moduleKnobShadowColor(const ui::View *view);
// What is switched on under `view`: the accent, or white where the look
// lights the Control Center so. The bar's own panels keep the accent.
ui::Color moduleOnColor(const ui::View *view, bool pressed = false);
// The glyph on it: white on the accent; on white the accent, or a dark one
// where the module is `allDisc`.
ui::Color moduleOnGlyphColor(const ui::View *view, bool allDisc = false);
ui::Color statusSurfaceColor(const ui::View *view);
ui::Color textColor(const ui::View *view, double opacity = 1);

// WCAG relative luminance of sRGB 0-255 channels.
double relativeLuminance(double red, double green, double blue);
bool prefersWhite(double luminance);
bool isDark(ui::Color background);
ui::Color on(ui::Color background, double alpha);
ui::Color shade(ui::Color base, double amount);

ui::RectF parityPlate(const ui::RectF &slot, double glyph, double scale);
// A tile's corner, one gap inside the Control Center's.
double tileRadius();
// A module's own surface; a separate module's is its glass, which the window
// draws.
void paintTile(ui::Painter &painter, const ui::RectF &rect, const ui::View *view);
// A button's liquid glass, painted: a soft shadow under it, its colour
// rolling off like a cylinder's, a lit rim inside its edge and a gloss
// along its crown. `strength` fades the light, for a button at rest.
void paintGlassButton(ui::Painter &painter, const ui::RectF &rect, double radius, ui::Color base,
                      double strength = 1, bool shadow = true, bool continuous = false);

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
