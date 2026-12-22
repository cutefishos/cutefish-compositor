// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_DOCK_DOCK_STACK_LAYOUT_H_
#define CUTEFISH_SHELL_DOCK_DOCK_STACK_LAYOUT_H_

#include <vector>

#include "ui/geometry.h"

namespace cutefish::shell {

// A folder's entries fanned out above its icon: a column that bends away as it
// rises, every row turned to follow the bend, its name beside the icon on the
// inner side. Everything is relative to the centre of the dock icon the fan
// rises from.
struct FanLayout {
    static constexpr double kIconSize = 56;
    static constexpr double kRowGap = 8;
    static constexpr double kLabelGap = 10;
    // A fan shows this many entries at most, however tall the screen.
    static constexpr int kMostEntries = 12;
    // Row n stands this far times n squared to the side.
    static constexpr double kBend = 1.0;

    struct Row {
        // The icon's centre.
        ui::PointF centre;
        // Clockwise, in degrees; the row turns about its icon's centre.
        double angle = 0;
        // The name's box before the row is turned, relative to `centre`.
        ui::RectF label;

        // `point` as the row sees itself, upright, relative to `centre`.
        ui::PointF upright(ui::PointF point) const;
        // What holds the turned icon and name.
        ui::RectF bounds() const;
        bool contains(ui::PointF point) const;
    };

    // The first is the nearest to the dock.
    std::vector<Row> rows;
    // What holds every row and the dock icon.
    ui::RectF bounds;

    // How many rows fit in `height` above the dock icon.
    static int capacity(double height);
    // `labels` are the sizes of the rows' names; `rise` is how far above the
    // dock icon's centre the first row's lower edge is. Bends left, with the
    // names on the right, when `mirrored`.
    static FanLayout make(const std::vector<ui::SizeF> &labels, double rise, bool mirrored);
};

// A folder's entries in a grid of equal cells under the folder's name, wider
// than tall, scrolling once its rows no longer fit.
struct GridLayout {
    static constexpr double kCellWidth = 98;
    static constexpr double kCellHeight = 98;
    static constexpr double kPadding = 10;
    static constexpr double kHeaderHeight = 26;
    static constexpr int kMostColumns = 9;
    static constexpr int kFewestColumns = 3;

    int columns = 0;
    int rows = 0;
    int shownRows = 0;
    // The body, without its arrow.
    ui::SizeF size;

    bool scrolls() const { return rows > shownRows; }
    // In the scrolled cells' coordinates.
    ui::RectF cell(int index) const;

    static GridLayout make(int count, ui::SizeF available);
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_DOCK_DOCK_STACK_LAYOUT_H_
