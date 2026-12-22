// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/dock/dock_stack_fan.h"

#include "ui/path.h"

namespace cutefish::shell::stack {

// Fast away, settling in.
double eased(double t)
{
    t = 1 - std::clamp(t, 0.0, 1.0);
    return 1 - t * t;
}

ui::Color faded(ui::Color color, double opacity)
{
    color.a = uint8_t(std::lround(color.a * std::clamp(opacity, 0.0, 1.0)));
    return color;
}

// The picture whole inside `box`, on a soft shadow.
void paintPicture(ui::Painter &painter, const ui::Image &image, const ui::RectF &box)
{
    const double scale = std::min(box.width / image.width(), box.height / image.height());
    const ui::SizeF size {std::max(1.0, std::round(image.width() * scale)),
                          std::max(1.0, std::round(image.height() * scale))};
    const ui::RectF rect {box.x + (box.width - size.width) / 2, box.y + (box.height - size.height) / 2, size.width,
                          size.height};
    const double radius = std::min(5.0, std::min(size.width, size.height) / 4);
    painter.drawShadow(rect, radius, 4, ui::Color {0, 0, 0, 70}, {0, 1});
    painter.save();
    painter.clipRoundedRect(rect, radius);
    painter.drawImage(image, rect);
    painter.restore();
}

// The way into the folder itself: an arrow in a ring.
void paintOpener(ui::Painter &painter, const ui::RectF &box, ui::Color ink, ui::Color disc, ui::Color rim)
{
    const double side = std::min(box.width, box.height) - 2;
    const ui::RectF ring {box.x + (box.width - side) / 2, box.y + (box.height - side) / 2, side, side};
    ui::Path circle;
    circle.addEllipse(ring);
    if (disc.a > 0)
        painter.fillPath(circle, disc);
    painter.strokePath(circle, rim, std::max(1.0, side * 0.022));
    const auto at = [&ring](double x, double y) { return ui::PointF {ring.x + ring.width * x, ring.y + ring.height * y}; };
    // A tail that swells from its tip into a broad head pointing ahead.
    ui::Path arrow;
    arrow.moveTo(at(0.22, 0.68));
    arrow.quadTo(at(0.24, 0.38), at(0.54, 0.38));
    arrow.lineTo(at(0.54, 0.26));
    arrow.lineTo(at(0.78, 0.47));
    arrow.lineTo(at(0.54, 0.68));
    arrow.lineTo(at(0.54, 0.56));
    arrow.quadTo(at(0.36, 0.55), at(0.22, 0.68));
    arrow.close();
    painter.fillPath(arrow, ink);
    // Rounds its corners.
    painter.strokePath(arrow, ink, side * 0.035);
}

// Whether a held pointer has gone far enough to be carrying what it pressed.
bool pulled(ui::PointF from, ui::PointF to)
{
    constexpr double kSlack = 6;
    return std::hypot(to.x - from.x, to.y - from.y) > kSlack;
}

} // namespace cutefish::shell::stack
