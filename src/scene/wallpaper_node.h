// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SCENE_WALLPAPER_NODE_H_
#define CUTEFISH_SCENE_WALLPAPER_NODE_H_

#include <memory>
#include <optional>

#include "scene/node.h"
#include "scene/wallpaper_picture.h"

namespace cutefish::scene {

class WallpaperNode final : public Node
{
public:
    WallpaperNode();
    ~WallpaperNode() override;

    // Covering the node; null shows the colour instead.
    static constexpr double kPictureFadeMs = 800.0;
    void setPicture(std::shared_ptr<WallpaperPicture> picture, bool crossfade = false);
    const std::shared_ptr<WallpaperPicture> &picture() const { return m_picture; }
    void setColor(const render::Color &color);
    render::Color color() const { return m_color; }

    // `height` is in logical pixels.
    struct Gradient {
        ui::Color color;
        int height = 0;

        bool operator==(const Gradient &) const = default;
    };
    void setGradient(std::optional<Gradient> gradient);
    const std::optional<Gradient> &gradient() const { return m_gradient; }

    void renderMapped(render::Renderer &renderer, const base::RectF &target) const;

    Content content() const override { return Content::Opaque; }
    bool acceptsInput(const base::PointF &) const override { return false; }
    void releaseRenderResources() override;

protected:
    void paint(render::Renderer &renderer, const base::Rect &absoluteGeometry) const override;

private:
    render::Texture *pictureTexture(render::Renderer &renderer) const;
    render::Texture *gradientTexture(render::Renderer &renderer) const;
    void paintInto(render::Renderer &renderer, const base::RectF &target, bool mapped) const;

    std::shared_ptr<WallpaperPicture> m_picture;
    // One previous frame, retained only for the finite transition.
    mutable std::shared_ptr<WallpaperPicture> m_previousPicture;
    double m_pictureFadeStart = 0;
    render::Color m_color {0, 0, 0, 1};
    std::optional<Gradient> m_gradient;

    mutable std::unique_ptr<render::Texture> m_gradientTexture;
    mutable const render::Renderer *m_gradientRenderer = nullptr;
    mutable std::optional<Gradient> m_gradientDrawn;
    mutable int m_gradientRows = 0;
};

} // namespace cutefish::scene

#endif // CUTEFISH_SCENE_WALLPAPER_NODE_H_
