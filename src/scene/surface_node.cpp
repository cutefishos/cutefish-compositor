// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "scene/surface_node.h"
#include "base/region.h"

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
    m_scanoutBuffer = std::move(buffer);
}

void SurfaceNode::setFractionalOffset(const base::PointF &offset)
{
    if (base::fuzzyCompare(m_fractionalOffset, offset))
        return;
    m_fractionalOffset = offset;
    notifyChanged();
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
    m_blurRect = rect;
    m_blurRadius = radius;
    m_blurShape = shape;
    m_blurItems = items;
    m_glass = glass;
    notifyChanged();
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

void SurfaceNode::render(render::Renderer &renderer) const
{
    if (!isVisible() && m_hiddenWithWindow && renderer.revealHiddenSurfaces) {
        renderSubtree(renderer);
        return;
    }
    Node::render(renderer);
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
    } else if (m_textureMapping.isIdentity()
               && (m_fractionalOffset.x() != 0 || m_fractionalOffset.y() != 0)) {
        renderer.drawTextureF(m_texture.get(),
                              base::RectF(absoluteGeometry).translated(m_fractionalOffset), alpha);
    } else {
        renderer.drawTextureMapped(m_texture.get(), absoluteGeometry, alpha, m_textureMapping);
    }
    if (m_alpha > 0)
        renderer.recordPresentation(m_presentationContent, absoluteGeometry);
}

// Subsurfaces placed below this surface are drawn after the blur, not blurred into it.
void SurfaceNode::paintBackdrop(render::Renderer &renderer, const base::Rect &absoluteGeometry) const
{
    if (!m_texture || absoluteGeometry.isEmpty() || (isPromotedToOverlay() && !renderer.capturing))
        return;
    if (!renderer.drawsInto(absoluteGeometry) || !hasBackgroundBlur() || renderer.suppressBackgroundBlur)
        return;
    if (!m_blurItems.empty()) {
        std::vector<render::BackdropItem> items = m_blurItems;
        const base::PointF origin(absoluteGeometry.topLeft());
        for (render::BackdropItem &item : items) {
            item.rect.translate(origin);
            if (!item.clip.isEmpty())
                item.clip.translate(origin);
        }
        renderer.drawBackgroundBlurItems(m_blurRect.translated(absoluteGeometry.topLeft()), items,
                                         absoluteGeometry, m_glass, damageId());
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
