// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <algorithm>
#include <cmath>
#include "base/geometry.h"


namespace cutefish::render {

// decoration::ThemePreferences keeps it in step with the Appearance setting.
bool continuousCorners();
void setContinuousCorners(bool continuous);

// A corner's reach and superellipse exponent, easing to a circular arc where
// there is no room; keep in step with cornerShape() in shaders/rounded_clip.glsl.
struct CornerShape {
    double rx = 0;
    double ry = 0;
    double exponent = 2;
};

inline CornerShape cornerShape(double rx, double ry, double halfWidth, double halfHeight, bool continuous)
{
    halfWidth = std::max(halfWidth, double(0));
    halfHeight = std::max(halfHeight, double(0));
    // A radius past the shorter half shrinks as a whole, into a capsule.
    if (rx > 0 && ry > 0) {
        const double fit = std::min({double(1), halfWidth / rx, halfHeight / ry});
        rx *= fit;
        ry *= fit;
    }
    double smoothing = 0;
    if (continuous && rx > 0 && ry > 0) {
        const double room = std::min((halfWidth - rx) / (0.5 * rx), (halfHeight - ry) / (0.5 * ry));
        smoothing = std::clamp(room, double(0), double(1));
    }
    const double reach = 1 + 0.5 * smoothing;
    return {std::clamp(rx * reach, double(0), halfWidth), std::clamp(ry * reach, double(0), halfHeight),
            2 + smoothing};
}

inline CornerShape cornerShape(double rx, double ry, double halfWidth, double halfHeight)
{
    return cornerShape(rx, ry, halfWidth, halfHeight, continuousCorners());
}

// In output coordinates.
struct RoundedShape {
    base::RectF bounds;
    double radius = 0;
    base::SizeF radiusScale {1, 1};
    bool excluded = false;

    CornerShape corners() const
    {
        return cornerShape(radius * radiusScale.width(), radius * radiusScale.height(), bounds.width() / 2,
                           bounds.height() / 2);
    }

    bool contains(const base::PointF& point) const
    {
        // Inclusive of the right and bottom edges, unlike RectF::contains().
        if (bounds.isEmpty() || point.x() < bounds.left() || point.x() > bounds.right() || point.y() < bounds.top()
            || point.y() > bounds.bottom())
            return false;
        const CornerShape corner = corners();
        if (corner.rx <= 0 || corner.ry <= 0)
            return true;
        const base::PointF d = point - bounds.center();
        const double x = std::max(std::abs(d.x()) - bounds.width() / 2 + corner.rx, double(0)) / corner.rx;
        const double y = std::max(std::abs(d.y()) - bounds.height() / 2 + corner.ry, double(0)) / corner.ry;
        return std::pow(x, corner.exponent) + std::pow(y, corner.exponent) <= 1;
    }

    // Signed distance to the outline, negative inside; roundedDistance() in
    // shaders/rounded_clip.glsl.
    double distance(const base::PointF &point) const
    {
        const base::PointF half(bounds.width() / 2, bounds.height() / 2);
        const CornerShape corner = corners();
        const double rx = corner.rx;
        const double ry = corner.ry;
        const base::PointF d = point - bounds.center();
        const double ex = std::abs(d.x()) - half.x();
        const double ey = std::abs(d.y()) - half.y();
        if (rx <= 0 || ry <= 0 || ex + rx <= 0 || ey + ry <= 0)
            return std::max(ex, ey);
        const double n = corner.exponent;
        const double qx = (ex + rx) / rx;
        const double qy = (ey + ry) / ry;
        const double gx = std::pow(qx, n - 1);
        const double gy = std::pow(qy, n - 1);
        const double l = std::pow(gx * qx + gy * qy, 1 / n);
        return (l - 1) * std::pow(l, n - 1) / std::hypot(gx / rx, gy / ry);
    }

    friend bool operator==(const RoundedShape &, const RoundedShape &) = default;
};

} // namespace cutefish::render
