// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "scene/surface_node.h"
#include "base/region.h"
#include "ui/geometry_conversions.h"

namespace cutefish::scene {

SurfaceNode::SurfaceNode(std::string name)
    : Node(std::move(name))
{
}

SurfaceNode::~SurfaceNode() = default;

void SurfaceNode::setTexture(std::shared_ptr<render::Texture> texture)
{
    const bool mappingChanged = bool(m_texture) != bool(texture);
    m_texture = std::move(texture);
    if (m_texture)
        m_texture->contentOpaque = m_opaque;
    if (mappingChanged)
        notifyChanged();
}

std::shared_ptr<render::Texture> SurfaceNode::takeTexture()
{
    notifyChanged();
    return std::move(m_texture);
}

void SurfaceNode::setScanoutBuffer(std::shared_ptr<render::ScanoutBuffer> buffer)
{
    if (m_scanoutBuffer == buffer)
        return;
    ++m_scanoutRevision;
    m_scanoutBuffer = std::move(buffer);
}

void SurfaceNode::setOpaque(bool opaque)
{
    if (m_opaque == opaque)
        return;
    m_opaque = opaque;
    if (m_texture)
        m_texture->contentOpaque = opaque;
    notifyChanged();
}

void SurfaceNode::setBackgroundBlur(const base::Rect &rect, int radius, const render::GlassParams &glass,
                                    const ui::Path &shape, const std::vector<render::BackdropItem> &items)
{
    if (m_blurRect == rect && m_blurRadius == radius && m_glass == glass && m_blurShape == shape
        && m_blurItems == items)
        return;
    // As glass comes and goes only the glass over the blur changes:
    // it repaints, and the blur kept behind it stays.
    const bool resampled = m_blurRect != rect || m_blurShape != shape || !render::samplesAlike(m_glass, glass);
    m_blurRect = rect;
    m_blurRadius = radius;
    m_blurShape = shape;
    m_blurItems = items;
    m_glass = glass;
    if (resampled)
        notifyChanged();
    else
        notifyDamage(rect.united(ui::toBase(shape.boundingRect()).toEnclosingRect()));
}

void SurfaceNode::setSubsurfaceBlur(const base::Rect &rect, int radius, const ui::Path &shape,
                                    const render::GlassParams &fill)
{
    if (m_subsurfaceBlurRect == rect && m_subsurfaceBlurRadius == radius && m_subsurfaceBlurShape == shape
        && m_subsurfaceBlurFill == fill)
        return;
    m_subsurfaceBlurRect = rect;
    m_subsurfaceBlurRadius = radius;
    m_subsurfaceBlurShape = shape;
    m_subsurfaceBlurFill = fill;
    notifyChanged();
}

void SurfaceNode::setContentGlass(const std::vector<render::BackdropItem> &items, const render::GlassParams &glass)
{
    base::RectF bounds;
    std::vector<render::BackdropItem> shown;
    for (const render::BackdropItem &item : items) {
        const base::RectF visible = item.clip.isEmpty() ? item.rect : item.rect.intersected(item.clip);
        if (item.opacity <= 0.001f || visible.isEmpty())
            continue;
        shown.push_back(item);
        bounds = bounds.isEmpty() ? visible : bounds.united(visible);
    }
    const base::Rect rect = bounds.isEmpty() ? base::Rect() : bounds.toEnclosingRect();
    if (m_contentGlassItems == shown && m_contentGlass == glass && m_contentGlassRect == rect)
        return;
    // Only where the lens was and is repaints, not the whole surface, nor
    // its background blur.
    base::Region repaint(m_contentGlassRect);
    repaint += rect;
    m_contentGlassItems = std::move(shown);
    m_contentGlass = glass;
    m_contentGlassRect = rect;
    ++m_contentGlassRevision;
    notifyDamage(repaint);
}

void SurfaceNode::render(render::Renderer &renderer) const
{
    if (!isVisible() && m_hiddenWithWindow && renderer.revealHiddenSurfaces) {
        renderSubtree(renderer);
        return;
    }
    Node::render(renderer);
}

// Only the first child above the parent can cover it without an
// intervening draw sampling the parent as a backdrop.
static const SurfaceNode *coveringChild(const SurfaceNode &node, const render::Renderer &renderer)
{
    const size_t first = node.childrenBelowParent();
    if (first >= node.children().size() || renderer.capturing || renderer.revealHiddenSurfaces
        || renderer.opacityScale != 1 || renderer.overwriteOpaque
        || !node.contentGlassRect().isEmpty())
        return nullptr;

    // A non-surface sibling can replace the sibling draw path (e.g. an
    // animation snapshot), so it cannot establish ordinary subsurface coverage.
    for (size_t i = first; i < node.children().size(); ++i)
        if (!dynamic_cast<const SurfaceNode *>(node.children()[i]))
            return nullptr;

    const auto *child = static_cast<const SurfaceNode *>(node.children()[first]);
    return child->isVisible() && !child->childrenBelowParent()
            && !child->isPromotedToOverlay() && !child->isExcludedFromCapture()
            && child->content() == Node::Content::Opaque && child->alpha() == 1
            && !child->hasSubsurfaceBlur() && child->contentGlassRect().isEmpty()
            && child->textureMapping().isIdentity()
            && child->geometry() == base::Rect(base::Point(), node.geometry().size()) ? child : nullptr;
}

void SurfaceNode::paint(render::Renderer &renderer, const base::Rect &absoluteGeometry) const
{
    // Content on a hardware plane must not also be composited.
    if (!m_texture || absoluteGeometry.isEmpty() || (isPromotedToOverlay() && !renderer.capturing))
        return;
    if (!renderer.drawsInto(absoluteGeometry)) {
        if (m_alpha > 0)
            renderer.recordPresentation(m_presentationContent, absoluteGeometry);
        return;
    }
    // The wait is queued on the GPU, so composition does not block.
    renderer.waitFence(m_acquireFence);
    const float alpha = m_alpha * renderer.opacityScale;
    if (m_contentShape) {
        const auto region = *m_contentShape & base::Region(base::Rect(base::Point(), absoluteGeometry.size()));
        for (const auto &rect : region) {
            renderer.pushRoundedClip({base::RectF(rect.translated(absoluteGeometry.topLeft())), 0});
            renderer.drawTextureMapped(m_texture.get(), absoluteGeometry, alpha, m_textureMapping);
            renderer.popRoundedClip();
        }
    } else if (const auto *child = coveringChild(*this, renderer);
               !child || !renderer.drawCoveredTexture(m_texture.get(), child->texture(),
                                                      absoluteGeometry, alpha, m_textureMapping)) {
        renderer.drawTextureMapped(m_texture.get(), absoluteGeometry, alpha, m_textureMapping);
    }
    paintContentGlass(renderer, absoluteGeometry);
    if (m_alpha > 0)
        renderer.recordPresentation(m_presentationContent, absoluteGeometry);
}

static std::vector<render::BackdropItem> translated(std::vector<render::BackdropItem> items,
                                                    const base::Point &origin)
{
    for (render::BackdropItem &item : items) {
        item.rect.translate(base::PointF(origin));
        if (!item.clip.isEmpty())
            item.clip.translate(base::PointF(origin));
    }
    return items;
}

void SurfaceNode::paintContentGlass(render::Renderer &renderer, const base::Rect &absoluteGeometry) const
{
    if (!readsContentGlass())
        return;
    const base::Rect bounds = m_contentGlassRect.translated(absoluteGeometry.topLeft());
    if (!renderer.drawsInto(bounds))
        return;
    // Part of the surface's own look, so drawn whatever its backdrop is, but
    // kept only when its blur is.
    renderer.drawBackgroundBlurItems(bounds, translated(m_contentGlassItems, absoluteGeometry.topLeft()),
                                     absoluteGeometry, m_contentGlass,
                                     renderer.suppressBackgroundBlur ? 0 : m_contentGlassId);
}

// Subsurfaces placed below this surface are drawn after the blur, not blurred into it.
void SurfaceNode::paintBackdrop(render::Renderer &renderer, const base::Rect &absoluteGeometry) const
{
    if (!m_texture || absoluteGeometry.isEmpty() || (isPromotedToOverlay() && !renderer.capturing))
        return;
    if (!renderer.drawsInto(absoluteGeometry) || !hasBackgroundBlur() || renderer.suppressBackgroundBlur)
        return;
    if (!m_blurItems.empty()) {
        renderer.drawBackgroundBlurItems(m_blurRect.translated(absoluteGeometry.topLeft()),
                                         translated(m_blurItems, absoluteGeometry.topLeft()), absoluteGeometry,
                                         m_glass, damageId());
        return;
    }
    renderer.drawBackgroundBlur(m_blurRect.translated(absoluteGeometry.topLeft()), m_blurRadius, absoluteGeometry,
                                m_glass, m_blurShape.translated(absoluteGeometry.x(), absoluteGeometry.y()),
                                damageId());
}

void SurfaceNode::paintOverChildrenBelow(render::Renderer &renderer, const base::Rect &absoluteGeometry) const
{
    if (!hasSubsurfaceBlur() || absoluteGeometry.isEmpty())
        return;
    const base::Rect bounds = m_subsurfaceBlurRect.translated(absoluteGeometry.topLeft());
    if (!renderer.drawsInto(bounds))
        return;
    renderer.drawBackgroundBlur(bounds, m_subsurfaceBlurRadius, absoluteGeometry, m_subsurfaceBlurFill,
                                m_subsurfaceBlurShape.translated(absoluteGeometry.x(), absoluteGeometry.y()),
                                renderer.suppressBackgroundBlur ? 0 : m_subsurfaceBlurId);
}

} // namespace cutefish::scene
