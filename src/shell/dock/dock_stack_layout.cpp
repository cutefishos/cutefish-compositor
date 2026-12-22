// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/dock/dock_stack_layout.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace cutefish::shell {

namespace {

constexpr double kRadians = std::numbers::pi / 180;

} // namespace

ui::PointF FanLayout::Row::upright(ui::PointF point) const
{
    const double dx = point.x - centre.x;
    const double dy = point.y - centre.y;
    const double cosine = std::cos(angle * kRadians);
    const double sine = std::sin(angle * kRadians);
    return {dx * cosine + dy * sine, -dx * sine + dy * cosine};
}

ui::RectF FanLayout::Row::bounds() const
{
    const double half = kIconSize / 2;
    const double left = std::min(label.x, -half);
    const double right = std::max(label.right(), half);
    const double top = std::min(label.y, -half);
    const double bottom = std::max(label.bottom(), half);
    const double cosine = std::cos(angle * kRadians);
    const double sine = std::sin(angle * kRadians);
    double minX = 0, maxX = 0, minY = 0, maxY = 0;
    bool first = true;
    for (const ui::PointF corner : {ui::PointF {left, top}, ui::PointF {right, top}, ui::PointF {left, bottom},
                                    ui::PointF {right, bottom}}) {
        const double x = corner.x * cosine - corner.y * sine;
        const double y = corner.x * sine + corner.y * cosine;
        minX = first ? x : std::min(minX, x);
        maxX = first ? x : std::max(maxX, x);
        minY = first ? y : std::min(minY, y);
        maxY = first ? y : std::max(maxY, y);
        first = false;
    }
    return {centre.x + minX, centre.y + minY, maxX - minX, maxY - minY};
}

bool FanLayout::Row::contains(ui::PointF point) const
{
    const ui::PointF local = upright(point);
    const double half = kIconSize / 2;
    if (std::abs(local.x) <= half && std::abs(local.y) <= half)
        return true;
    // The gap between the name and the icon belongs to the row too.
    const double left = std::min(label.x, -half);
    const double right = std::max(label.right(), half);
    return local.x >= left && local.x <= right && local.y >= label.y && local.y <= label.bottom();
}

int FanLayout::capacity(double height)
{
    return std::max(0, int(std::floor(height / (kIconSize + kRowGap))));
}

FanLayout FanLayout::make(const std::vector<ui::SizeF> &labels, double rise, bool mirrored)
{
    FanLayout layout;
    const double pitch = kIconSize + kRowGap;
    const double side = mirrored ? -1 : 1;
    const double half = kIconSize / 2;
    double left = -half, right = half, top = 0;
    for (size_t i = 0; i < labels.size(); ++i) {
        const double n = double(i);
        Row row;
        row.centre = {side * kBend * n * n, -rise - n * pitch - half};
        // The bend's slope halfway to the next row.
        row.angle = side * std::atan(kBend * (2 * n + 1) / pitch) / kRadians;
        const ui::SizeF &label = labels[i];
        row.label = {mirrored ? half + kLabelGap : -half - kLabelGap - label.width, -label.height / 2, label.width,
                     label.height};
        const ui::RectF bounds = row.bounds();
        left = std::min(left, bounds.x);
        right = std::max(right, bounds.right());
        top = std::min(top, bounds.y);
        layout.rows.push_back(row);
    }
    layout.bounds = {left, top, right - left, half - top};
    return layout;
}

ui::RectF GridLayout::cell(int index) const
{
    if (columns <= 0)
        return {};
    return {kPadding + (index % columns) * kCellWidth, (index / columns) * kCellHeight, kCellWidth, kCellHeight};
}

GridLayout GridLayout::make(int count, ui::SizeF available)
{
    GridLayout layout;
    const int fitting = int(std::floor((available.width - 2 * kPadding) / kCellWidth));
    const int most = std::clamp(fitting, 1, kMostColumns);
    const int wide = int(std::ceil(std::sqrt(1.5 * double(std::max(1, count)))));
    layout.columns = std::clamp(wide, std::min(kFewestColumns, most), most);
    layout.rows = std::max(1, (count + layout.columns - 1) / layout.columns);
    const int roomRows = int(std::floor((available.height - kHeaderHeight - kPadding) / kCellHeight));
    layout.shownRows = std::clamp(roomRows, 1, layout.rows);
    layout.size = {layout.columns * kCellWidth + 2 * kPadding,
                   kHeaderHeight + layout.shownRows * kCellHeight + kPadding};
    return layout;
}

} // namespace cutefish::shell
