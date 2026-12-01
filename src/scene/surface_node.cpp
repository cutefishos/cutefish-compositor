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

const SurfaceNode *SurfaceNode::forcedGlassOwner() const
{
    // Subsurfaces (including Chromium's GPU content) inherit the material's
    // opacity without painting another backdrop. New children need no scan.
    for (const Node *node = this; node; node = node->parent())
        if (const auto *surface = dynamic_cast<const SurfaceNode *>(node);
            surface && surface->forcedGlass()) return surface;
    return nullptr;
}

void SurfaceNode::setForcedGlass(const base::Rect &rect, int radius,
                                 const render::GlassParams &glass, float opacity, bool backgroundOnly)
{
    if (m_forcedRect == rect && m_forcedRadius == radius && m_forcedGlass == glass
        && m_forcedOpacity == opacity && m_forcedBackgroundOnly == backgroundOnly) return;
    m_forcedRect = rect;
    m_forcedRadius = radius;
    m_forcedGlass = glass;
    m_forcedOpacity = opacity;
    m_forcedBackgroundOnly = backgroundOnly;
    // The scene damage planner observes this revision, invalidates the backdrop
    // cache and damages the previous and new paint bounds, even with idle clients.
    notifyChanged();
}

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
                                    const ui::Path &shape)
{
    if (m_blurRect == rect && m_blurRadius == radius && m_glass == glass && m_blurShape == shape)
        return;
    m_blurRect = rect;
    m_blurRadius = radius;
    m_blurShape = shape;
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
        if (contentAlpha() > 0)
            renderer.recordPresentation(m_presentationContent, absoluteGeometry);
        return;
    }
    // The wait is queued on the GPU, so composition does not block.
    renderer.waitFence(m_acquireFence);
    const auto *owner = forcedGlassOwner();
    const float savedBackgroundOpacity = renderer.crystalBackgroundOpacity;
    const bool selective = selectiveGlass();
    renderer.crystalBackgroundOpacity = selective ? owner->m_forcedOpacity : 1.0f;
    // alpha() remains the conservative opacity for occlusion and scanout.
    // In selective mode the shader applies the Crystal factor per pixel;
    // client opacity and animation opacity still affect the whole surface.
    const float alpha = contentAlpha() * renderer.opacityScale;
    if (m_contentShape) {
        const auto region = *m_contentShape & base::Region(base::Rect(base::Point(), absoluteGeometry.size()));
        for (const auto &rect : region) {
            renderer.pushRoundedClip({base::RectF(rect.translated(absoluteGeometry.topLeft())), 0});
            renderer.drawTextureMapped(m_texture.get(), absoluteGeometry, alpha, m_textureMapping);
            renderer.popRoundedClip();
        }
    } else {
        renderer.drawTextureMapped(m_texture.get(), absoluteGeometry, alpha, m_textureMapping);
    }
    renderer.crystalBackgroundOpacity = savedBackgroundOpacity;
    if (contentAlpha() > 0)
        renderer.recordPresentation(m_presentationContent, absoluteGeometry);
}

// Subsurfaces placed below this surface are drawn after the blur, not blurred into it.
void SurfaceNode::paintBackdrop(render::Renderer &renderer, const base::Rect &absoluteGeometry) const
{
    if (!m_texture || absoluteGeometry.isEmpty() || (isPromotedToOverlay() && !renderer.capturing))
        return;
    if (!renderer.drawsInto(absoluteGeometry) || !hasBackgroundBlur() || renderer.suppressBackgroundBlur)
        return;
    renderer.drawBackgroundBlur(backgroundBlurRect().translated(absoluteGeometry.topLeft()), backgroundBlurRadius(), absoluteGeometry,
                                glass(), backgroundBlurShape().translated(absoluteGeometry.x(), absoluteGeometry.y()),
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
