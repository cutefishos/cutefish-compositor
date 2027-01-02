// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "scene/wallpaper_picture.h"

#include <algorithm>
#include <cmath>

#include "render/renderer.h"
#include "render/texture.h"

namespace cutefish::scene {

WallpaperPicture::WallpaperPicture(ui::Bitmap image, ui::Bitmap barStrip, int barRows, ui::Bitmap thumbnail)
    : m_size(image.size())
    , m_image(std::move(image))
    , m_barStrip(std::move(barStrip))
    , m_thumbnail(thumbnail.isNull() && !m_image.isNull() ? makeThumbnail(m_image) : std::move(thumbnail))
    , m_barRows(barRows)
{
}

WallpaperPicture::~WallpaperPicture() = default;

ui::Bitmap WallpaperPicture::makeThumbnail(const ui::Bitmap &image)
{
    if (image.isNull() || image.width() <= 0 || image.height() <= 0)
        return {};
    const int width = std::min(64, image.width());
    const int height = std::clamp(int(std::lround(double(width) * image.height() / image.width())), 1,
                                  image.height());
    return image.scaled(width, height, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
}

void WallpaperPicture::setBarStrip(ui::Bitmap barStrip, int barRows)
{
    m_barStrip = std::move(barStrip);
    m_barRows = barRows;
}

render::Texture *WallpaperPicture::texture(render::Renderer &renderer)
{
    if (m_texture && m_renderer == &renderer)
        return m_texture.get();
    if (m_image.isNull())
        return nullptr;
    // Premultiplied 0xAARRGGBB is BGRA in memory; drawn as XRGB, the picture
    // is opaque.
    m_texture = render::labelled(renderer.createTexture(m_image.size(), m_image.constBits(),
                                                        int(m_image.stride()), render::PixelFormat::Bgrx8888),
                                 "wallpaper");
    m_renderer = m_texture ? &renderer : nullptr;
    if (m_texture)
        m_image = {};
    return m_texture.get();
}

void WallpaperPicture::releaseTexture()
{
    m_texture.reset();
    m_renderer = nullptr;
}

} // namespace cutefish::scene
