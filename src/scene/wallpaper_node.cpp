// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "scene/wallpaper_node.h"

#include <algorithm>
#include <cmath>
#include <chrono>
#include <vector>

#include "render/texture.h"
#include "scene/motion.h"

namespace cutefish::scene {

static double gradientStrength(double position)
{
    static constexpr double kStops[] = {1.0, 0.896, 0.648, 0.352, 0.104, 0.0};
    static constexpr int kLast = 5;
    const double at = std::clamp(position, 0.0, 1.0) * kLast;
    const int index = std::min(int(at), kLast - 1);
    const double t = at - index;
    return kStops[index] + (kStops[index + 1] - kStops[index]) * t;
}

WallpaperNode::WallpaperNode()
    : Node("wallpaper")
{
}

WallpaperNode::~WallpaperNode() = default;

static double wallpaperClock()
{
    return std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now().time_since_epoch()).count();
}

void WallpaperNode::setPicture(std::shared_ptr<WallpaperPicture> picture, bool crossfade)
{
    if (picture == m_picture)
        return;
    m_previousPicture = crossfade && picture ? m_picture : nullptr;
    m_pictureFadeStart = wallpaperClock();
    m_picture = std::move(picture);
    notifyChanged();
}

void WallpaperNode::setColor(const render::Color &color)
{
    if (color.r == m_color.r && color.g == m_color.g && color.b == m_color.b && color.a == m_color.a)
        return;
    m_color = color;
    if (!m_picture)
        notifyChanged();
}

void WallpaperNode::setGradient(std::optional<Gradient> gradient)
{
    if (gradient == m_gradient)
        return;
    m_gradient = gradient;
    notifyChanged();
}

void WallpaperNode::releaseRenderResources()
{
    if (m_picture)
        m_picture->releaseTexture();
    if (m_previousPicture)
        m_previousPicture->releaseTexture();
    m_previousPicture.reset();
    m_gradientTexture.reset();
    m_gradientRenderer = nullptr;
    m_gradientDrawn.reset();
}

render::Texture *WallpaperNode::pictureTexture(render::Renderer &renderer) const
{
    return m_picture ? m_picture->texture(renderer) : nullptr;
}

render::Texture *WallpaperNode::gradientTexture(render::Renderer &renderer) const
{
    if (!m_gradient || m_gradient->height <= 0)
        return nullptr;
    const int rows = std::max(1, int(std::lround(m_gradient->height * renderer.rasterScale())));
    if (m_gradientTexture && m_gradientRenderer == &renderer && m_gradientDrawn == m_gradient
        && m_gradientRows == rows)
        return m_gradientTexture.get();
    std::vector<uint8_t> pixels(size_t(rows) * 4);
    const ui::Color color = m_gradient->color;
    for (int row = 0; row < rows; ++row) {
        const double alpha = color.a / 255.0 * gradientStrength((row + 0.5) / rows);
        uint8_t *texel = pixels.data() + size_t(row) * 4;
        texel[0] = uint8_t(std::lround(color.r * alpha));
        texel[1] = uint8_t(std::lround(color.g * alpha));
        texel[2] = uint8_t(std::lround(color.b * alpha));
        texel[3] = uint8_t(std::lround(255 * alpha));
    }
    m_gradientTexture = render::labelled(
            renderer.createTexture(base::Size(1, rows), pixels.data(), 4, render::PixelFormat::Rgba8888),
            "wallpaper gradient");
    m_gradientRenderer = m_gradientTexture ? &renderer : nullptr;
    m_gradientDrawn = m_gradient;
    m_gradientRows = rows;
    return m_gradientTexture.get();
}

void WallpaperNode::paintInto(render::Renderer &renderer, const base::RectF &target, bool mapped) const
{
    const float scale = renderer.opacityScale;
    render::Texture *texture = pictureTexture(renderer);
    render::Texture *previous = m_previousPicture ? m_previousPicture->texture(renderer) : nullptr;
    if (texture) {
        const double now = renderer.frameTime >= 0 ? renderer.frameTime : wallpaperClock();
        const double duration = std::max(1.0, kPictureFadeMs * motion::durationScale());
        const double t = std::clamp((now - m_pictureFadeStart) / duration, 0.0, 1.0);
        if (previous && t < 1) {
            const float blend = float(t * t * (3 - 2 * t));
            renderer.drawCrossFade(previous, target, texture, target, blend, scale);
            // A changed revision drives damage-aware scheduling, even when
            // only the blend factor changes. No timer or idle redraw remains.
            notifyChanged();
        } else {
            renderer.drawTextureF(texture, target, scale);
            m_previousPicture.reset();
        }
    } else if (previous) {
        // An upload failure cannot replace a displayed image with black.
        renderer.drawTextureF(previous, target, scale);
    } else {
        render::Color color = m_color;
        if (renderer.overwriteOpaque && color.a >= 1) {
            color.r *= scale;
            color.g *= scale;
            color.b *= scale;
        } else {
            color.a *= scale;
        }
        renderer.fillRectF(target, color);
    }

    if (render::Texture *texture = gradientTexture(renderer)) {
        const double height = mapped ? m_gradient->height * target.height() / std::max(1, geometry().height())
                                     : m_gradient->height;
        const bool black = m_gradient->color.r == 0 && m_gradient->color.g == 0 && m_gradient->color.b == 0;
        renderer.drawTextureF(texture, base::RectF(target.x(), target.y(), target.width(), height),
                              black ? 1.0f : scale);
    }
}

void WallpaperNode::paint(render::Renderer &renderer, const base::Rect &absoluteGeometry) const
{
    if (absoluteGeometry.isEmpty() || !renderer.drawsInto(absoluteGeometry))
        return;
    paintInto(renderer, base::RectF(absoluteGeometry), false);
}

void WallpaperNode::renderMapped(render::Renderer &renderer, const base::RectF &target) const
{
    if (!isVisible() || target.isEmpty())
        return;
    paintInto(renderer, target, true);
}

} // namespace cutefish::scene
