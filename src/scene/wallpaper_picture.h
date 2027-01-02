// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#ifndef CUTEFISH_SCENE_WALLPAPER_PICTURE_H_
#define CUTEFISH_SCENE_WALLPAPER_PICTURE_H_

#include <memory>

#include "base/geometry.h"
#include "ui/bitmap.h"

namespace cutefish::render {
class Renderer;
class Texture;
}

namespace cutefish::scene {

// A decoded wallpaper shared by everything that shows it: one upload serves
// them all, and the decode goes once it is uploaded.
class WallpaperPicture
{
public:
    // Premultiplied 0xAARRGGBB; `barStrip`, what a bar `barRows` device pixels
    // high is judged from, and `thumbnail` stay once the decode is uploaded.
    WallpaperPicture(ui::Bitmap image, ui::Bitmap barStrip, int barRows, ui::Bitmap thumbnail = {});
    ~WallpaperPicture();

    WallpaperPicture(const WallpaperPicture &) = delete;
    WallpaperPicture &operator=(const WallpaperPicture &) = delete;

    base::Size size() const { return m_size; }
    // Null once uploaded.
    const ui::Bitmap &image() const { return m_image; }
    const ui::Bitmap &barStrip() const { return m_barStrip; }
    const ui::Bitmap &thumbnail() const { return m_thumbnail; }
    int barRows() const { return m_barRows; }
    // For a bar of another height, cut from a decode of the same picture.
    void setBarStrip(ui::Bitmap barStrip, int barRows);
    static ui::Bitmap makeThumbnail(const ui::Bitmap &image);

    // Uploaded on the first call; null on another renderer once the decode is gone.
    render::Texture *texture(render::Renderer &renderer);
    // Before the renderer goes: with the decode gone, it draws nothing after.
    void releaseTexture();

private:
    const base::Size m_size;
    ui::Bitmap m_image;
    ui::Bitmap m_barStrip;
    ui::Bitmap m_thumbnail;
    int m_barRows = 0;
    std::unique_ptr<render::Texture> m_texture;
    const render::Renderer *m_renderer = nullptr;
};

} // namespace cutefish::scene

#endif // CUTEFISH_SCENE_WALLPAPER_PICTURE_H_
