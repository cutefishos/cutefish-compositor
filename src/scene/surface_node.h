// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SCENE_SURFACE_NODE_H_
#define CUTEFISH_SCENE_SURFACE_NODE_H_

#include <memory>
#include <optional>


#include "render/glass.h"
#include "render/presentation.h"
#include "render/renderer.h"
#include "render/scanout.h"
#include "render/sync_fence.h"
#include "scene/node.h"
#include "base/region.h"
#include "base/transform.h"
#include "ui/path.h"

namespace cutefish::scene {

// Unlike TextureNode it owns its texture.
class SurfaceNode : public Node
{
public:
    explicit SurfaceNode(std::string name = {});
    ~SurfaceNode() override;

    const base::AffineTransform &textureMapping() const { return m_textureMapping; }

    void setTextureMapping(const base::AffineTransform &mapping)
    {
        if (m_textureMapping == mapping)
            return;
        m_textureMapping = mapping;
        notifyChanged();
    }

    const std::shared_ptr<render::PresentationContent> &presentationContent() const
    {
        return m_presentationContent;
    }

    void setPresentationContent(std::shared_ptr<render::PresentationContent> content)
    {
        m_presentationContent = std::move(content);
    }

    render::Texture *texture() const { return m_texture.get(); }

    // Shared: a DMA-BUF texture is owned by the wl_buffer, which may outlive a commit.
    void setTexture(std::shared_ptr<render::Texture> texture);
    std::shared_ptr<render::Texture> takeTexture();

    // `shape` is surface-local; empty for the rounded rectangle.
    void setBackgroundBlur(const base::Rect &rect, int radius, const render::GlassParams &glass = {},
                           const ui::Path &shape = {});

    void setForcedGlass(const base::Rect &rect, int radius, const render::GlassParams &glass,
                        float opacity, bool backgroundOnly = false);
    bool forcedGlass() const { return !m_forcedRect.isEmpty(); }
    const SurfaceNode *forcedGlassOwner() const;
    bool selectiveGlass() const {
        const auto *owner = forcedGlassOwner();
        return owner && owner->m_forcedBackgroundOnly;
    }
    bool hasBackgroundBlur() const { return !backgroundBlurRect().isEmpty(); }
    bool readsBackgroundBlur() const
    {
        return hasBackgroundBlur() && !render::usesOpaqueBackdrop(glass());
    }
    base::Rect backgroundBlurRect() const { return forcedGlass() ? m_forcedRect : m_blurRect; }
    int backgroundBlurRadius() const { return forcedGlass() ? m_forcedRadius : m_blurRadius; }
    const render::GlassParams &glass() const { return forcedGlass() ? m_forcedGlass : m_glass; }
    const ui::Path &backgroundBlurShape() const { return forcedGlass() ? m_forcedShape : m_blurShape; }

    // Surface-local; drawn before this surface's own content.
    void setSubsurfaceBlur(const base::Rect &rect, int radius, const ui::Path &shape = {},
                           const render::GlassParams &fill = {});
    bool hasSubsurfaceBlur() const { return !forcedGlassOwner() && !m_subsurfaceBlurRect.isEmpty(); }
    bool readsSubsurfaceBlur() const
    {
        return hasSubsurfaceBlur() && !render::usesOpaqueBackdrop(m_subsurfaceBlurFill);
    }
    base::Rect subsurfaceBlurRect() const { return m_subsurfaceBlurRect; }
    int subsurfaceBlurRadius() const { return m_subsurfaceBlurRadius; }
    uint64_t subsurfaceBlurId() const { return m_subsurfaceBlurId; }
    const render::GlassParams &subsurfaceBlurFill() const { return m_subsurfaceBlurFill; }
    // Several areas in the rect, or empty for its rounded rect alone.
    const ui::Path &subsurfaceBlurShape() const { return m_subsurfaceBlurShape; }

    void setHiddenWithWindow(bool hidden) { m_hiddenWithWindow = hidden; }
    bool isHiddenWithWindow() const { return m_hiddenWithWindow; }

    float alpha() const {
        const auto *owner = forcedGlassOwner();
        return m_alpha * (owner ? owner->m_forcedOpacity : 1.0f);
    }

    // Maximum visible content opacity; alpha() is the minimum used for occlusion.
    float contentAlpha() const { return selectiveGlass() ? m_alpha : alpha(); }

    void setAlpha(float alpha)
    {
        if (m_alpha != alpha) {
            m_alpha = alpha;
            notifyChanged();
        }
    }

    // Null for shm content and for anything the compositor drew.
    const std::shared_ptr<render::ScanoutBuffer> &scanoutBuffer() const { return m_scanoutBuffer; }

    void setScanoutBuffer(std::shared_ptr<render::ScanoutBuffer> buffer);

    bool isOpaque() const { return m_opaque && !m_contentShape && alpha() >= 1.0f; }

    void setContentShape(std::optional<base::Region> shape)
    {
        if (m_contentShape == shape)
            return;
        m_contentShape = std::move(shape);
        notifyChanged();
    }

    bool hasContentShape() const { return m_contentShape.has_value(); }

    void setOpaque(bool opaque);

    // Every reader waits on it first.
    const render::SyncFence &acquireFence() const { return m_acquireFence; }

    void setAcquireFence(render::SyncFence fence) { m_acquireFence = std::move(fence); }

    Content content() const override
    {
        if (!m_texture)
            return Content::None;
        return !hasBackgroundBlur() && isOpaque() && alpha() >= 1.0f ? Content::Opaque
                                                                     : Content::Translucent;
    }

    void render(render::Renderer &renderer) const override;

protected:
    void paint(render::Renderer &renderer, const base::Rect &absoluteGeometry) const override;
    void paintBackdrop(render::Renderer &renderer, const base::Rect &absoluteGeometry) const override;
    void paintOverChildrenBelow(render::Renderer &renderer, const base::Rect &absoluteGeometry) const override;

private:
    base::Rect m_forcedRect;
    int m_forcedRadius = 0;
    render::GlassParams m_forcedGlass;
    ui::Path m_forcedShape;
    float m_forcedOpacity = 1;
    bool m_forcedBackgroundOnly = false;
    base::Rect m_subsurfaceBlurRect;
    int m_subsurfaceBlurRadius = 0;
    ui::Path m_subsurfaceBlurShape;
    render::GlassParams m_subsurfaceBlurFill;
    const uint64_t m_subsurfaceBlurId = nextDamageId();
    std::shared_ptr<render::PresentationContent> m_presentationContent;
    base::AffineTransform m_textureMapping;
    std::shared_ptr<render::Texture> m_texture;
    std::shared_ptr<render::ScanoutBuffer> m_scanoutBuffer;
    render::SyncFence m_acquireFence;
    base::Rect m_blurRect;
    int m_blurRadius = 0;
    bool m_hiddenWithWindow = false;
    ui::Path m_blurShape;
    render::GlassParams m_glass;
    float m_alpha = 1.0f;
    bool m_opaque = false;
    std::optional<base::Region> m_contentShape;
};

} // namespace cutefish::scene

#endif // CUTEFISH_SCENE_SURFACE_NODE_H_
