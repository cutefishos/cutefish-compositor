// Copyright 2012 The Chromium Authors
// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/compositor_extra/shadow.{h,cc}
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "decoration/shadow_node.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <optional>
#include <utility>

#include "compositor/surface.h"
#include "ui/geometry_conversions.h"
#include "decoration/decoration_theme.h"
#include "decoration/shadow.h"
#include "wm/window.h"
#include "wm/window_visual_controller.h"

namespace cutefish::decoration {

namespace {

bool operator==(const Corners &a, const Corners &b)
{
    return a.topLeft == b.topLeft && a.topRight == b.topRight && a.bottomLeft == b.bottomLeft
            && a.bottomRight == b.bottomRight;
}

bool sameShadowStyle(const ShadowStyle &a, const ShadowStyle &b)
{
    // A fuzzy (or formatted) comparison here could retain the wrong input
    // geometry. Keep raw numeric identity; the asset key still uses its
    // original formatting and canonicalization.
    const auto bits = [](float value) {
        return std::bit_cast<std::array<std::byte, sizeof(float)>>(value);
    };
    return std::equal(a.begin(), a.end(), b.begin(), [&](const ShadowLayer &x, const ShadowLayer &y) {
        return bits(x.sigma) == bits(y.sigma) && x.offset == y.offset
                && bits(x.opacity) == bits(y.opacity);
    });
}

} // namespace

struct ShadowNode::CachedGeometry {
    base::Size size;
    int radius = 0;
    Corners corners;
    ShadowStyle style;
    int scale = 0;
    bool continuous = false;
    std::optional<ShadowGeometry> geometry;

    bool matches(const base::Size &size, int radius, const Corners &corners,
                 const ShadowStyle &style, int scale, bool continuous) const
    {
        return geometry && this->size == size && this->radius == radius
                && this->corners == corners && sameShadowStyle(this->style, style)
                && this->scale == scale && this->continuous == continuous;
    }
};

ShadowNode::ShadowNode(const Theme *theme)
    : scene::Node("shadow")
    , m_theme(theme)
{
}

ShadowNode::~ShadowNode() = default;

void ShadowNode::releaseRenderResources()
{
    for (auto &slot : m_geometryCache)
        slot.reset();
    scene::Node::releaseRenderResources();
}

void ShadowNode::update(const base::Rect &content, wm::ShadowElevation elevation,
                        const Corners &corners, int radius, const ui::Path &silhouette)
{
    if (content == m_content && elevation == m_requested && corners == m_corners
        && radius == m_radius && silhouette == m_silhouette)
        return;

    // Retain the lazy slot storage, not stale input geometry or its key.
    // This is deliberately conservative for every accepted update.
    for (auto &slot : m_geometryCache)
        if (slot)
            slot->geometry.reset();

    const ShadowGeometry geometry(content.size(), radius, m_theme->metrics().shadowFor(elevation),
                                  1, corners, silhouette);
    const bool visible =
            elevation != wm::ShadowElevation::None && !geometry.paintBounds().isEmpty();

    m_content = content;
    m_corners = corners;
    m_radius = radius;
    m_silhouette = silhouette;
    m_requested = elevation;
    m_elevation = visible ? elevation : wm::ShadowElevation::None;
    m_margins = visible ? geometry.margins() : base::Insets();

    // Hide before the geometry shrinks, so the repaint still covers what the
    // shadow used to reach.
    if (!visible)
        setVisible(false);
    // Relative to the window node, whose geometry is the outer window bounds.
    setGeometry(content.marginsAdded(m_margins));
    if (visible)
        setVisible(true);
    notifyChanged();
}

void ShadowNode::setSurfaceOrigin(const base::Point &origin)
{
    if (origin == m_surfaceOrigin)
        return;
    m_surfaceOrigin = origin;
    notifyChanged();
}

void ShadowNode::setOpacity(float opacity)
{
    if (opacity == m_opacity)
        return;
    m_opacity = opacity;
    notifyChanged();
}

void ShadowNode::paint(render::Renderer &renderer, const base::Rect &bounds) const
{
    if (m_elevation == wm::ShadowElevation::None || m_content.isEmpty())
        return;
    const auto style = m_theme->metrics().shadowFor(m_elevation);
    const int scale = int(std::ceil(renderer.rasterScale()));
    // paintShadow's target rects are already offset by the margins. These
    // placement and opacity values are live even when geometry is retained.
    const base::PointF surface(bounds.origin() + m_surfaceOrigin);
    const auto paint = [&](const ShadowGeometry &geometry) {
        paintShadow(renderer, geometry,
                    bounds.origin() + base::Point(m_margins.left(), m_margins.top()), m_opacity,
                    renderer.pixelAligned(surface) - surface);
    };

    // Do not retain client path data or its flattened geometry in this
    // cache. Nonempty silhouettes keep their existing transient path.
    if (!m_silhouette.isEmpty()) {
        paint(ShadowGeometry(m_content.size(), m_radius, style, scale, m_corners, m_silhouette));
        return;
    }

    const bool continuous = render::continuousCorners();
    // Theme style and global corners may change without an accepted update.
    for (auto &slot : m_geometryCache) {
        if (slot && slot->matches(m_content.size(), m_radius, m_corners, style, scale, continuous)) {
            std::swap(m_geometryCache.front(), slot);
            paint(*m_geometryCache.front()->geometry);
            return;
        }
    }

    ShadowGeometry geometry(m_content.size(), m_radius, style, scale, m_corners);
    if (geometry.paintBounds().isEmpty())
        return; // Invalid/empty inputs retain their original no-draw behavior.
    // Most recently used slot first. On a miss reuse an invalid front slot
    // or replace the older slot. Only the first two entries allocate storage.
    if (m_geometryCache.front() && m_geometryCache.front()->geometry)
        std::swap(m_geometryCache.front(), m_geometryCache.back());
    auto &slot = m_geometryCache.front();
    if (!slot)
        slot = std::make_unique<CachedGeometry>();
    slot->size = m_content.size();
    slot->radius = m_radius;
    slot->corners = m_corners;
    slot->style = style;
    slot->scale = scale;
    slot->continuous = continuous;
    slot->geometry.emplace(std::move(geometry));
    paint(*slot->geometry);
}

Shadow::Shadow(wm::Window *window, Theme *theme)
    : m_window(window)
    , m_theme(theme)
    , m_contentBounds(window->bounds())
{
    if (scene::Node *windowNode = m_window->node()) {
        m_node = static_cast<ShadowNode *>(
                windowNode->addChild(std::make_unique<ShadowNode>(m_theme)));
    }
    updateNode();
}

Shadow::~Shadow()
{
    if (!m_node)
        return;
    ShadowNode *node = m_node;
    m_node = nullptr;
    if (node->parent())
        node->parent()->removeChild(node);
}

void Shadow::setElevation(wm::ShadowElevation elevation)
{
    m_elevation = elevation;
    updateNode();
}

void Shadow::setOpacity(float opacity)
{
    if (m_node)
        m_node->setOpacity(opacity);
}

void Shadow::setContentBounds(const base::Rect &bounds)
{
    m_contentBounds = bounds;
    updateNode();
}

base::Rect Shadow::shadowBounds() const
{
    if (!m_node || !m_node->isVisible())
        return base::Rect();
    return m_node->geometry().translated(m_contentBounds.origin());
}

void Shadow::stackAtBottom()
{
    if (m_node && m_node->parent())
        m_node->parent()->lower(m_node);
}

void Shadow::updateNode()
{
    if (!m_node)
        return;
    // Sized from the presented bounds, so it never hugs an edge the client has
    // not reached yet.
    base::Rect content = m_window->presentedBounds();
    m_node->setSurfaceOrigin(m_window->frameInsets().topLeft() + m_window->surfaceOrigin());
    if (m_window->role() == wm::WindowRole::Dock && m_window->rootSurface()) {
        // The dock surface includes transparent space outside its rounded
        // panel.
        const base::Rect glass = m_window->rootSurface()->backgroundBlurRect();
        Corners corners;
        if (!glass.isEmpty()) {
            const bool left = glass.left() >= content.left();
            const bool right = glass.right() <= content.right();
            const bool top = glass.top() >= content.top();
            const bool bottom = glass.bottom() <= content.bottom();
            corners = Corners {left && top, right && top, left && bottom, right && bottom};
            content = content.intersected(glass);
        }
        m_node->update(content, m_elevation, corners, m_window->rootSurface()->backgroundBlurRadius());
        return;
    }
    const auto visual = wm::WindowVisualController::evaluate(*m_window, m_theme->visualStyle());
    if (!visual.outlinePath.isEmpty()) {
        const ui::Path &outline = visual.outlinePath;
        content = ui::toBase(outline.boundingRect()).toEnclosingRect();
        m_node->update(content, m_elevation, Corners::all(), 0,
                       outline.translated(-content.x(), -content.y()));
        return;
    }
    if (!visual.outlineShape.bounds.isEmpty()) {
        content = visual.outlineShape.bounds.toEnclosingRect();
        m_node->update(content, m_elevation, Corners::all(),
                       base::roundToInt(visual.outlineShape.radius));
        return;
    }
    content = visual.shape.bounds.toEnclosingRect();
    const int radius = m_window->isPopup() && m_window->rootSurface()
            ? m_window->rootSurface()->backgroundBlurRadius()
            : (visual.mode == scene::WindowVisualMode::PreserveClient
                       ? WindowVisualStyle::radiusFor(content.size())
                       : int(visual.shape.radius));
    m_node->update(content, m_elevation, Corners::all(), radius);
}

ShadowProvider::ShadowProvider(Theme *theme)
    : m_theme(theme)
{
}

std::unique_ptr<wm::WindowShadow> ShadowProvider::createShadow(wm::Window *window)
{
    return std::make_unique<Shadow>(window, m_theme);
}

} // namespace cutefish::decoration
