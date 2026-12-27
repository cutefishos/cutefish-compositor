// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_RENDER_CURSOR_SINK_H_
#define CUTEFISH_RENDER_CURSOR_SINK_H_


#include <cstdint>
#include <memory>
#include <vector>
#include "base/geometry.h"

namespace cutefish::render {

// Premultiplied RGBA8888 in increasing address order, matching the compositor's
// own texture upload format.
struct CursorImage {
    // Premultiplied ARGB32, which is the plane's ARGB8888 in memory.
    const uint8_t* pixels = nullptr;
    base::Size size;
    int stride = 0;
    base::Point hotspot;
};

// Owned, tightly packed pixels for a system cursor image. Accepted plane
// plans may retain this snapshot even after the theme or shape changes.
struct CursorImageStorage {
    std::vector<uint8_t> pixels;
    base::Size size;
    base::Point hotspot;

    CursorImage view() const { return {pixels.data(), size, size.width() * 4, hotspot}; }
};

// Logical presentation of the compositor's system cursor, not a client
// cursor surface. An empty logicalBounds means there is no system cursor.
// Pixels may be absent even with nonempty bounds (software fallback).
struct CursorSnapshot {
    std::shared_ptr<const CursorImageStorage> image;
    base::PointF logicalPosition;
    base::RectF logicalBounds;
    double scale = 1;
};

// Every method may fail; the cursor then goes back into the scene.
class CursorSink
{
public:
    virtual ~CursorSink() = default;

    // False when the sink cannot show this image; the caller must composite it.
    virtual bool setCursorImage(const CursorImage& image) = 0;

    virtual void hideCursor() = 0;

    // A routed sink can remember the current pointer before the first image
    // upload after a software interval. Do not activate an old native image
    // in this method. Unrouted sinks retain their existing motion behavior.
    virtual void prepareCursorPosition(const base::PointF&) { }

    // Logical desktop coordinates for the cursor's own sink, output pixels for
    // an output.
    virtual void moveCursor(const base::PointF& position) = 0;
};

} // namespace cutefish::render

#endif // CUTEFISH_RENDER_CURSOR_SINK_H_
