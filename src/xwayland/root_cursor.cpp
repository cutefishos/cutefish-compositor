// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "xwm.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <xcb/render.h>

#include "cursor/theme.h"

namespace cutefish::xwayland {

void Xwm::findCursorFormat()
{
    const auto *render = xcb_get_extension_data(m_connection, &xcb_render_id);
    if (!render || !render->present)
        return;
    auto *formats = xcb_render_query_pict_formats_reply(
            m_connection, xcb_render_query_pict_formats(m_connection), nullptr);
    if (!formats)
        return;
    for (auto it = xcb_render_query_pict_formats_formats_iterator(formats); it.rem;
         xcb_render_pictforminfo_next(&it)) {
        const auto &format = *it.data;
        const auto &d = format.direct;
        if (format.type == XCB_RENDER_PICT_TYPE_DIRECT && format.depth == 32
            && d.red_shift == 16 && d.green_shift == 8 && d.blue_shift == 0 && d.alpha_shift == 24
            && d.red_mask == 255 && d.green_mask == 255 && d.blue_mask == 255 && d.alpha_mask == 255) {
            m_cursorFormat = format.id;
            break;
        }
    }
    std::free(formats);
}

void Xwm::updateRootCursor()
{
    if (m_cursorFormat == XCB_NONE)
        return;

    auto frames = cursor::load(input::CursorShape::Default, base::roundToInt(m_cursorSize * m_scale),
                               m_cursorTheme);
    if (frames.empty())
        return;
    const auto &frame = frames.front();
    const auto &image = frame.image;
    if (image.isNull() || image.width() > 256 || image.height() > 256)
        return;

    const size_t row = image.width() * 4;
    const size_t limit = xcb_get_setup(m_connection)->maximum_request_length * 4;
    if (limit < row + sizeof(xcb_put_image_request_t))
        return;
    const int rowsPerRequest = int((limit - sizeof(xcb_put_image_request_t)) / row);
    std::vector<uint8_t> pixels(row * image.height());
    for (int y = 0; y < image.height(); ++y)
        std::memcpy(pixels.data() + row * y, image.constScanLine(y), row);

    const auto pixmap = xcb_generate_id(m_connection);
    const auto gc = xcb_generate_id(m_connection);
    const auto picture = xcb_generate_id(m_connection);
    const auto arrow = xcb_generate_id(m_connection);
    xcb_create_pixmap(m_connection, 32, pixmap, m_root, image.width(), image.height());
    xcb_create_gc(m_connection, gc, pixmap, 0, nullptr);
    for (int y = 0; y < image.height(); y += rowsPerRequest) {
        const int rows = std::min(rowsPerRequest, image.height() - y);
        xcb_put_image(m_connection, XCB_IMAGE_FORMAT_Z_PIXMAP, pixmap, gc, image.width(), rows,
                      0, y, 0, 32, rows * row, pixels.data() + y * row);
    }
    xcb_render_create_picture(m_connection, picture, pixmap, m_cursorFormat, 0, nullptr);
    xcb_render_create_cursor(m_connection, arrow, picture, frame.hotspot.x(), frame.hotspot.y());
    // The root retains the cursor until it is replaced, including for clients inheriting it.
    xcb_change_window_attributes(m_connection, m_root, XCB_CW_CURSOR, &arrow);
    xcb_free_cursor(m_connection, arrow);
    xcb_render_free_picture(m_connection, picture);
    xcb_free_gc(m_connection, gc);
    xcb_free_pixmap(m_connection, pixmap);
    xcb_flush(m_connection);
}

} // namespace cutefish::xwayland
