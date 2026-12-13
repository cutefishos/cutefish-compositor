// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_SHELL_DATA_H_
#define CUTEFISH_SHELL_SHELL_DATA_H_

#include <string>
#include <string_view>

#include "render/glass.h"
#include "ui/geometry.h"
#include "ui/painter.h"

namespace cutefish::shell {

std::string shellDataFile(std::string_view name);
void setShellDataDirectoryForTesting(std::string directory);

// Every value goes through wl_fixed, as cutefish_surface_blur_v1 requests carry
// it.
float glassFixed(double value);

render::GlassParams fishuiGlass();
// `tint` is premultiplied, from rgba components rounded to 16 bits each.
render::GlassParams popupGlass(double red, double green, double blue, double alpha);

// The menu bar's fill: dark 0x202020, light 0xDADADA.
ui::Color menubarColor(bool darkMode);
// The shell's panels tinted with it: frosted with `alpha`, a solid of
// that colour under Reduce Transparency, so popups, the control centre
// and notifications take the menu bar's colour.
render::GlassParams menubarGlass(bool darkMode, double alpha);
// With the alpha the floating panels share.
render::GlassParams menubarGlass(bool darkMode);

// A step lighter than a panel of the menu bar's colour: what the control
// centre's tiles and the notification centre's cards are washed with. A
// translucent white laid over the panel, frosted or solid, so it follows
// the panel's colour; a light panel is bright already and needs more of
// it to stand away from the panel at all.
ui::Color panelStepColor(bool darkMode);

// The notification area's glass: the menu bar's colour, more opaque than the
// other panels (dark .78, light .74) so a card stays legible on a busy wallpaper.
render::GlassParams notificationGlass(bool darkMode);

// A card behind the lead of a stack, `level` cards back (1, 2): the colour the
// lead card has in front of it, solid, a little darker for each card back so
// the stack reads as layers.
ui::Color stackedCardColor(bool darkMode, int level);

// The soft shadow of the shell's cards, shared by the notification centre's
// and the control centre's tiles: a wide faint one with a thin contact shadow
// under it. `scale` shrinks the wide one, 1 for a card and less for a tile.
void paintCardShadow(ui::Painter &painter, const ui::RectF &rect, double radius, ui::Corners corners,
                     double scale = 1.0);
// What a card's shadow can reach around `rect`, for a view's visualRect().
ui::RectF cardShadowReach(const ui::RectF &rect, double scale = 1.0);

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_SHELL_DATA_H_
