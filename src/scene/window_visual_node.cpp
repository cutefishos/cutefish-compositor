// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "scene/window_visual_node.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <utility>
#include <vector>

#include "render/ring_image.h"
#include "render/shape_mask.h"
#include "base/geometry.h"
#include "base/transform.h"
#include "ui/geometry_conversions.h"

namespace cutefish::scene {

namespace {

constexpr int64_t kDimDurationMs = 200;

} // namespace

namespace {

// The outline and highlight as the eight pieces of one baked image: two
// shaded rings are two draws, two program changes, per window; this is one
// draw of the program the window itself uses. False where the image cannot
// stand in (a width or corner that is not whole pixels, a window too small to
// have a straight run), and the rings are shaded as before.
bool paintRingImage(render::Renderer &renderer, const render::RoundedShape &inner,
                    const render::RoundedShape &outer, const WindowVisualState &state,
                    float opacity)
{
    if (!render::ringImagesEnabled())
        return false;
    const double scale = renderer.rasterScale();
    const int width = int(std::lround(state.outlineWidthPx));
    if (scale < 1 || scale > 4 || width < 1 || width > 4
        || std::abs(state.outlineWidthPx - width) > 1e-6)
        return false;
    const double radiusScale = inner.radiusScale.width();
    if (std::abs(radiusScale - inner.radiusScale.height()) > 1e-6)
        return false;
    // A quarter pixel of radius is finer than the edge's own antialiasing, and
    // keeps a window that scales through the overview to a few images.
    const double radius = std::round(inner.radius * radiusScale * scale * 4) / 4;
    const int corner = render::ringCornerSize(radius, width);
    const int side = 2 * corner + 1;
    const double deviceWidth = outer.bounds.width() * scale;
    const double deviceHeight = outer.bounds.height() * scale;
    const int widthPx = int(std::lround(deviceWidth));
    const int heightPx = int(std::lround(deviceHeight));
    if (side > 192 || std::abs(deviceWidth - widthPx) > 1e-3 || std::abs(deviceHeight - heightPx) > 1e-3
        || widthPx < side + 1 || heightPx < side + 1)
        return false;
    const bool continuous = render::continuousCorners();
    const auto color = [](const render::Color &c) {
        return std::format(":{},{},{},{}", c.r, c.g, c.b, c.a);
    };
    const std::string key = std::format("ring:{}:{}:{}", radius, width, continuous)
            + color(state.outlineColor) + color(state.highlightColor);
    const auto &textures = renderer.cachedTextureSet(key, [&] {
        const ui::Bitmap image = render::renderRingImage(side, radius, width, continuous,
                                                         state.outlineColor, state.highlightColor);
        render::Renderer::TextureSet set;
        if (!image.isNull())
            set.push_back(render::labelled(
                    renderer.createTexture(image.size(), image.constBits(), int(image.stride()),
                                           render::PixelFormat::Rgba8888),
                    "window ring"));
        return set;
    });
    if (textures.empty() || !textures.front())
        return false;
    if (opacity <= 0)
        return true;

    // Pieces of the image and where they go, in physical pixels from the
    // outer corner. The ring is 2 * width deep on each edge.
    const int band = 2 * width;
    const double factor = 1.0 / scale;
    std::vector<render::Renderer::MappedRect> pieces;
    const auto add = [&](int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh) {
        if (dw <= 0 || dh <= 0)
            return;
        const base::RectF target(outer.bounds.x() + dx * factor, outer.bounds.y() + dy * factor,
                                 dw * factor, dh * factor);
        if (!renderer.drawsInto(target.toEnclosingRect()))
            return;
        pieces.push_back({target,
                          base::AffineTransform(double(sw) / side, 0, 0, double(sh) / side,
                                                double(sx) / side, double(sy) / side)});
    };
    const int run = widthPx - 2 * corner;
    const int rise = heightPx - 2 * corner;
    add(0, 0, corner, corner, 0, 0, corner, corner);
    add(corner + 1, 0, corner, corner, widthPx - corner, 0, corner, corner);
    add(0, corner + 1, corner, corner, 0, heightPx - corner, corner, corner);
    add(corner + 1, corner + 1, corner, corner, widthPx - corner, heightPx - corner, corner, corner);
    add(corner, 0, 1, band, corner, 0, run, band);
    add(corner, side - band, 1, band, corner, heightPx - band, run, band);
    add(0, corner, band, 1, 0, corner, band, rise);
    add(side - band, corner, band, 1, widthPx - band, corner, band, rise);
    if (!pieces.empty())
        renderer.drawTextureMappedRects(textures.front().get(), pieces, opacity);
    return true;
}

} // namespace

void paintWindowOutline(render::Renderer &renderer, const render::RoundedShape &shape,
                        const WindowVisualState &state, float opacity)
{
    const double stroke = state.outlineWidthPx / renderer.rasterScale();
    auto inner = shape;
    inner.bounds = renderer.pixelsInside(shape.bounds);
    auto outer = inner;
    outer.bounds = outer.bounds.adjusted(-stroke, -stroke, stroke, stroke);
    if (shape.radius > 0)
        outer.radius += stroke / std::max(shape.radiusScale.width(), shape.radiusScale.height());
    const base::Rect reach = outer.bounds.toEnclosingRect().adjusted(-1, -1, 1, 1);
    if (!renderer.drawsInto(reach))
        return;
    // A window an opaque one covers has its outline covered too: no fill.
    if (!renderer.occluders.empty() && !renderer.capturing) {
        base::Region visible(renderer.paintClip ? reach.intersected(*renderer.paintClip) : reach);
        for (const base::Rect &cover : renderer.occluders)
            visible -= base::Region(cover);
        if (visible.isEmpty())
            return;
    }
    if (paintRingImage(renderer, inner, outer, state, opacity))
        return;
    auto outline = state.outlineColor;
    outline.a *= opacity;
    renderer.drawRoundedOutline(outer, outline, state.outlineWidthPx);
    if (state.highlightColor.a <= 0)
        return;
    auto highlight = state.highlightColor;
    highlight.a *= opacity;
    renderer.drawRoundedOutline(inner, highlight, state.outlineWidthPx);
}

void paintShapeOutline(render::Renderer &renderer, const WindowVisualState &state,
                       const base::AffineTransform &transform, float opacity)
{
    const auto raster =
            render::ShapeRaster::covering(ui::toBase(state.outlinePath.boundingRect()), renderer.rasterScale(),
                                          int(std::ceil(state.outlineWidthPx)) + 1);
    const auto color = [](const render::Color &c) {
        return std::format(":{},{},{},{}", c.r, c.g, c.b, c.a);
    };
    const std::string key = "shape-outline:" + render::shapeKey(state.outlinePath) + raster.key()
            + color(state.outlineColor) + color(state.highlightColor)
            + std::format("{}", state.outlineWidthPx);
    const auto &textures = renderer.cachedTextureSet(key, [&] {
        const ui::Bitmap image =
                render::rasterizeShapeOutline(state.outlinePath, raster, state.outlineWidthPx,
                                              state.outlineColor, state.highlightColor);
        render::Renderer::TextureSet set;
        set.push_back(render::labelled(renderer.createTexture(image.size(), image.constBits(), int(image.stride()),
                                                              render::PixelFormat::Rgba8888),
                                       "window outline"));
        return set;
    });
    const base::RectF target = transform.mapRect(raster.target());
    if (!textures.front() || !renderer.drawsInto(target.toEnclosingRect()))
        return;
    if (!renderer.occluders.empty() && !renderer.capturing) {
        const base::Rect enclosing = target.toEnclosingRect();
        base::Region visible(renderer.paintClip ? enclosing.intersected(*renderer.paintClip) : enclosing);
        for (const base::Rect &cover : renderer.occluders)
            visible -= base::Region(cover);
        if (visible.isEmpty())
            return;
    }
    renderer.drawTextureF(textures.front().get(), target, opacity);
}

base::PointF clientBodySnap(const render::Renderer &renderer, const WindowVisualState &state,
                       const base::PointF &position)
{
    const base::PointF surface = position + state.surfaceOrigin;
    return renderer.pixelAligned(surface) - surface;
}

float WindowVisualNode::presentedDim(const render::Renderer &renderer) const
{
    if (!m_dimFading)
        return m_dimPresented;
    if (renderer.frameTime < 0) {
        m_dimFading = false;
        return m_dimPresented = m_state.dimOpacity;
    }
    if (m_dimStarted < 0)
        m_dimStarted = renderer.frameTime;
    const double progress =
            std::clamp((renderer.frameTime - m_dimStarted) / kDimDurationMs, 0.0, 1.0);
    m_dimPresented = m_dimFrom + (m_state.dimOpacity - m_dimFrom) * float(progress);
    if (progress >= 1)
        m_dimFading = false;
    else
        notifyChanged();
    return m_dimPresented;
}

void WindowVisualNode::render(render::Renderer &renderer) const
{
    if (!isVisible())
        return;
    const base::PointF position = absolutePosition();
    const base::PointF placed = position + clientBodySnap(renderer, m_state, position);
    auto shape = m_state.shape;
    shape.bounds = renderer.pixelsInside(shape.bounds.translated(placed));
    const auto corners = std::exchange(renderer.windowCorners, std::nullopt);
    if (corners) {
        shape.radius = corners->radius;
        shape.radiusScale = corners->radiusScale;
    }
    const bool clip = m_state.clipContent || corners;
    if (clip)
        renderer.pushRoundedClip(shape);
    Node::render(renderer);
    if (const float dim = presentedDim(renderer);
        dim > 0 && renderer.drawsInto(shape.bounds.toEnclosingRect()))
        renderer.fillRectF(shape.bounds, {0, 0, 0, dim});
    if (clip)
        renderer.popRoundedClip();
    if (m_state.drawOutline && !renderer.suppressWindowOutlines && !m_state.outlinePath.isEmpty()) {
        auto state = m_state;
        state.outlinePath.translate(placed.x(), placed.y());
        paintShapeOutline(renderer, state, base::AffineTransform());
    } else if (m_state.drawOutline && !renderer.suppressWindowOutlines) {
        auto outline = m_state.outlined();
        outline.bounds.translate(placed);
        const bool cut = !m_state.outlineClip.isEmpty();
        if (cut)
            renderer.pushRoundedClip({m_state.outlineClip.translated(placed), 0});
        paintWindowOutline(renderer, outline, m_state);
        if (cut)
            renderer.popRoundedClip();
    }
}

} // namespace cutefish::scene
