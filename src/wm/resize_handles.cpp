// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "wm/resize_handles.h"

#include <algorithm>
#include <cmath>

#include "compositor/surface.h"
#include "wm/window.h"
#include "wm/window_modality_controller.h"
#include "wm/window_state.h"
#include "wm/window_visual_controller.h"

namespace cutefish::wm {

namespace {

ResizeEdge edgeFor(bool left, bool right, bool top, bool bottom)
{
    if (top && left)
        return ResizeEdge::TopLeft;
    if (top && right)
        return ResizeEdge::TopRight;
    if (bottom && left)
        return ResizeEdge::BottomLeft;
    if (bottom && right)
        return ResizeEdge::BottomRight;
    if (top)
        return ResizeEdge::Top;
    if (bottom)
        return ResizeEdge::Bottom;
    if (left)
        return ResizeEdge::Left;
    if (right)
        return ResizeEdge::Right;
    return ResizeEdge::None;
}

bool isCorner(ResizeEdge edge)
{
    return edge == ResizeEdge::TopLeft || edge == ResizeEdge::TopRight
            || edge == ResizeEdge::BottomLeft || edge == ResizeEdge::BottomRight;
}

} // namespace

ResizeEdge resizeEdgeFor(const render::RoundedShape &shape, const base::Rect &frame,
                         const base::Point &point, int inside, int corner)
{
    if (shape.distance(base::PointF(point) + base::PointF(0.5, 0.5)) <= -inside)
        return ResizeEdge::None;

    const auto reach = [&](double radius, double halfSize) {
        const double arc = render::cornerExtent(radius, halfSize);
        return std::max(corner, int(std::ceil(arc)) + inside);
    };
    const int cornerX = reach(shape.radius * shape.radiusScale.width(), shape.bounds.width() / 2);
    const int cornerY = reach(shape.radius * shape.radiusScale.height(), shape.bounds.height() / 2);
    const bool nearLeft = point.x() < frame.left() + cornerX;
    const bool nearRight = point.x() >= frame.right() - cornerX;
    const bool nearTop = point.y() < frame.top() + cornerY;
    const bool nearBottom = point.y() >= frame.bottom() - cornerY;
    if ((nearLeft || nearRight) && (nearTop || nearBottom)) {
        const base::Point center = centerPixel(frame);
        const bool left = point.x() <= center.x();
        const bool top = point.y() <= center.y();
        return edgeFor(left, !left, top, !top);
    }

    return edgeFor(point.x() < frame.left() + inside, point.x() >= frame.right() - inside,
                   point.y() < frame.top() + inside, point.y() >= frame.bottom() - inside);
}

ResizeEdge serverResizeEdgeAt(const Window &window, const decoration::WindowVisualStyle &style,
                              const base::PointF &location, bool touch)
{
    const compositor::Surface *surface = window.rootSurface();
    if (!surface || window.isDecorated() || window.isPopup()
        || window.role() != WindowRole::Normal || !window.isVisible() || !window.isResizable()
        || window.state()->isFullscreen() || window.state()->isMinimized()
        || modalTransient(&window))
        return ResizeEdge::None;

    // Window coordinates: the shape is relative to the window's origin.
    const base::Point point = location.toPoint() - window.bounds().topLeft();
    const auto visual = WindowVisualController::evaluate(window, style);
    // A client drops its own resize borders once maximized, so a maximized
    // window gets these whether or not it asked.
    const bool allEdges = surface->serverResize() || window.state()->isMaximized();
    // Otherwise only the corners: we round them, so the client's own grip
    // sits outside the curve.
    if (!allEdges && visual.shape.radius <= 0)
        return ResizeEdge::None;
    const base::Rect body = visual.shape.bounds.toEnclosingRect();
    const int outside = touch ? kResizeOutsideBoundsSize * kResizeOutsideBoundsScaleForTouch
                              : kResizeOutsideBoundsSize;
    if (!body.adjusted(-outside, -outside, outside, outside).contains(point))
        return ResizeEdge::None;
    const ResizeEdge edge = resizeEdgeFor(visual.shape, body, point, kResizeInsideBoundsSize,
                                          kResizeAreaCornerSize);
    return allEdges || isCorner(edge) ? edge : ResizeEdge::None;
}

} // namespace cutefish::wm
