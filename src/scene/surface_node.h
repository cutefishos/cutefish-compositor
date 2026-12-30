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
#include "base/weak_ptr.h"
#include "ui/path.h"

namespace cutefish::scene {

// Unlike TextureNode it owns its texture.
class SurfaceNode : public Node
{
public:
    explicit SurfaceNode(std::string name = {});
    ~SurfaceNode() override;

    base::WeakPtr<SurfaceNode> weakPtr() { return m_weakFactory.getWeakPtr(); }
    uint64_t scanoutRevision() const { return m_scanoutRevision; }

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
        if (m_presentationContent != content)
            ++m_scanoutRevision;
        m_presentationContent = std::move(content);
    }

    render::Texture *texture() const { return m_texture.get(); }

    // Shared: a DMA-BUF texture is owned by the wl_buffer, which may outlive a commit.
    void setTexture(std::shared_ptr<render::Texture> texture);
    std::shared_ptr<render::Texture> takeTexture();

    // `shape` is surface-local; empty for the rounded rectangle.
    void setBackgroundBlur(const base::Rect &rect, int radius, const render::GlassParams &glass = {},
                           const ui::Path &shape = {},
                           const std::vector<render::BackdropItem> &items = {});

    bool hasBackgroundBlur() const { return !m_blurRect.isEmpty(); }
    bool usesBackdropPaint() const override
    {
        return hasBackgroundBlur() || hasSubsurfaceBlur() || !m_contentGlassRect.isEmpty();
    }
    bool readsBackgroundBlur() const
    {
        return hasBackgroundBlur() && !render::usesOpaqueBackdrop(m_glass);
    }
    base::Rect backgroundBlurRect() const { return m_blurRect; }
    int backgroundBlurRadius() const { return m_blurRadius; }
    const render::GlassParams &glass() const { return m_glass; }
    const ui::Path &backgroundBlurShape() const { return m_blurShape; }
    const std::vector<render::BackdropItem> &backgroundBlurItems() const { return m_blurItems; }

    // Surface-local; drawn before this surface's own content.
    void setSubsurfaceBlur(const base::Rect &rect, int radius, const ui::Path &shape = {},
                           const render::GlassParams &fill = {});
    bool hasSubsurfaceBlur() const { return !m_subsurfaceBlurRect.isEmpty(); }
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

    // Surface-local glass drawn over this surface's own content, refracting
    // it: a slider's knob lifted into a lens over its track.
    void setContentGlass(const std::vector<render::BackdropItem> &items, const render::GlassParams &glass = {});
    bool readsContentGlass() const
    {
        return !m_contentGlassRect.isEmpty() && !render::usesOpaqueBackdrop(m_contentGlass);
    }
    base::Rect contentGlassRect() const { return m_contentGlassRect; }
    uint64_t contentGlassId() const { return m_contentGlassId; }
    // Changes whenever the content glass does, so it samples afresh.
    uint64_t contentGlassRevision() const { return m_contentGlassRevision; }
    const render::GlassParams &contentGlass() const { return m_contentGlass; }
    const std::vector<render::BackdropItem> &contentGlassItems() const { return m_contentGlassItems; }

    void setHiddenWithWindow(bool hidden) { m_hiddenWithWindow = hidden; }
    bool isHiddenWithWindow() const { return m_hiddenWithWindow; }

    float alpha() const { return m_alpha; }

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

    // Advisory tie-break when otherwise eligible surfaces compete for planes.
    // Changing this never weakens any geometry, shape or effect requirement.
    bool prefersMediaOverlay() const { return m_prefersMediaOverlay; }
    void setPrefersMediaOverlay(bool preferred)
    {
        if (m_prefersMediaOverlay == preferred)
            return;
        m_prefersMediaOverlay = preferred;
        notifyChanged();
    }

    bool isOpaque() const { return m_opaque && !m_contentShape; }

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

    void setAcquireFence(render::SyncFence fence)
    {
        // A newly prepared attachment may reuse the very same buffer (and
        // even have no fence). It is not the previous scanout selection.
        ++m_scanoutRevision;
        m_acquireFence = std::move(fence);
    }

    Content content() const override
    {
        if (!m_texture)
            return Content::None;
        return !hasBackgroundBlur() && isOpaque() && m_alpha >= 1.0f ? Content::Opaque
                                                                     : Content::Translucent;
    }

    void render(render::Renderer &renderer) const override;

protected:
    void paint(render::Renderer &renderer, const base::Rect &absoluteGeometry) const override;
    void paintBackdrop(render::Renderer &renderer, const base::Rect &absoluteGeometry) const override;
    void paintOverChildrenBelow(render::Renderer &renderer, const base::Rect &absoluteGeometry) const override;
    void paintContentGlass(render::Renderer &renderer, const base::Rect &absoluteGeometry) const;

private:
    base::Rect m_subsurfaceBlurRect;
    int m_subsurfaceBlurRadius = 0;
    ui::Path m_subsurfaceBlurShape;
    render::GlassParams m_subsurfaceBlurFill;
    const uint64_t m_subsurfaceBlurId = nextDamageId();
    std::vector<render::BackdropItem> m_contentGlassItems;
    render::GlassParams m_contentGlass;
    base::Rect m_contentGlassRect;
    const uint64_t m_contentGlassId = nextDamageId();
    uint64_t m_contentGlassRevision = 0;
    std::shared_ptr<render::PresentationContent> m_presentationContent;
    base::AffineTransform m_textureMapping;
    std::shared_ptr<render::Texture> m_texture;
    std::shared_ptr<render::ScanoutBuffer> m_scanoutBuffer;
    render::SyncFence m_acquireFence;
    base::Rect m_blurRect;
    int m_blurRadius = 0;
    bool m_hiddenWithWindow = false;
    ui::Path m_blurShape;
    std::vector<render::BackdropItem> m_blurItems;
    render::GlassParams m_glass;
    float m_alpha = 1.0f;
    bool m_opaque = false;
    bool m_prefersMediaOverlay = false;
    std::optional<base::Region> m_contentShape;
    uint64_t m_scanoutRevision = 0;
    base::WeakPtrFactory<SurfaceNode> m_weakFactory {this};
};

} // namespace cutefish::scene

#endif // CUTEFISH_SCENE_SURFACE_NODE_H_
