// Copyright 2014 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/ozone/platform/drm/gpu/hardware_display_controller.cc
//           (SetCursor, MoveCursor, NextCursorBuffer, DrawCursor)
//           chromium/src/ui/ozone/platform/drm/gpu/drm_dumb_buffer.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a
//
// Adapted for Cutefish: one cursor buffer size from the device maximum instead
// of the Intel cursor-size table.

#ifndef CUTEFISH_BACKEND_DRM_DRM_CURSOR_H_
#define CUTEFISH_BACKEND_DRM_DRM_CURSOR_H_

#include <string>

#include "base/geometry.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "backend/drm/drm_device_api.h"
#include "render/color_transform.h"
#include "render/cursor_sink.h"

namespace cutefish::backend {

class DrmFramebuffer;

// An immutable candidate for the output's own cursor plane. Keep this shared
// framebuffer in the accepted/pending native transaction until actual
// retirement. The old owner and this candidate never share writable storage.
struct AtomicCursorPlane {
    std::shared_ptr<const DrmFramebuffer> framebuffer;
    base::Rect sourceRect;
    base::Rect displayRect;
};

// Prepares, but never submits or hides, an atomic cursor plane. The last
// prepared image is cached so movement or hotspot changes issue no allocation
// or pixel upload. Old images survive cache replacement through native owners.
// Use one cache per physical output and discard it with that output's native
// authority; the device must outlive all its framebuffer owners.
class AtomicDrmCursor
{
public:
    explicit AtomicDrmCursor(DrmDeviceApi *device) : m_device(device) {}

    AtomicDrmCursor(const AtomicDrmCursor &) = delete;
    AtomicDrmCursor &operator=(const AtomicDrmCursor &) = delete;

    // Native hotspot coordinates may lie beyond an edge if part of the cursor
    // image still intersects the output. A null result is a software fallback
    // (or offscreen cursor); the caller always decides the committed state.
    std::optional<AtomicCursorPlane> prepare(const render::CursorImage &image,
                                              const base::Point &position,
                                              const base::Size &outputSize);
    // Only this overload takes identity as evidence of identical bytes: the
    // immutable snapshot is owned, not a pointer into a caller's staging area.
    std::optional<AtomicCursorPlane> prepareSnapshot(
            const std::shared_ptr<const render::CursorImageStorage> &snapshot,
            const base::Point &position, const base::Size &outputSize);
    void clearCache();

private:
    std::optional<AtomicCursorPlane> prepareImage(const render::CursorImage &image,
            const base::Point &position, const base::Size &outputSize,
            const std::shared_ptr<const render::CursorImageStorage> &snapshot);

    DrmDeviceApi *m_device;
    std::shared_ptr<const render::CursorImageStorage> m_snapshot;
    base::Size m_imageSize;
    base::Size m_bufferSize;
    std::vector<uint8_t> m_pixels;
    std::shared_ptr<const DrmFramebuffer> m_framebuffer;
};

class DrmCursor
{
public:
    DrmCursor(const DrmCursor&) = delete;
    DrmCursor& operator=(const DrmCursor&) = delete;
    ~DrmCursor();

    // Null when the device has no cursor plane or its buffers cannot be
    // allocated.
    static std::unique_ptr<DrmCursor> create(DrmDeviceApi* device, uint32_t crtcId);

    // `pixels` is premultiplied ARGB32; false when the image is larger than the
    // plane can show.
    bool setImage(const uint8_t* pixels, const base::Size& size, int stride,
                  const base::Point& hotspot);

    void setTint(const render::ColorTransform& tint);

    void hide();

    // A blocking atomic Off already detached every plane. Forget the
    // legacy cursor cache without issuing another ioctl against that CRTC.
    void resetAfterAtomicOff()
    {
        m_visible = false;
        m_flipPending = false;
        m_uploadDeferred = false;
        m_moveDeferred = false;
        invalidatePosition();
    }

    // `position` is where the hotspot should land, in output pixels.
    void move(const base::Point& position);

    // A modeset (even a compensated one) can change the plane independently
    // of our last successful legacy cursor move.
    void invalidatePosition() { m_appliedPosition.reset(); }

    // On a device whose cursor ioctls wait for flips, a visible cursor keeps
    // only the newest image and position until the flip lands.
    void setFlipPending(bool pending);

    bool isVisible() const { return m_visible; }

private:
    struct Buffer {
        DumbBufferInfo info;
        void* data = nullptr;
    };

    DrmCursor(DrmDeviceApi* device, uint32_t crtcId, const base::Size& size,
              std::array<Buffer, 2> buffers);
    bool holdsForFlip() const;
    bool upload();
    void moveNative();

    DrmDeviceApi* m_device = nullptr;
    uint32_t m_crtcId = 0;
    base::Size m_size;
    std::array<Buffer, 2> m_buffers;
    size_t m_front = 0;
    std::string m_image;
    base::Size m_imageSize;
    int m_imageStride = 0;
    render::ColorTransform m_tint;
    base::Point m_hotspot;
    base::Point m_position;
    // Buffer top-left actually accepted by the last native move. Never
    // deduplicate against the requested position alone.
    std::optional<base::Point> m_appliedPosition;
    // Until the first move the plane stays where the previous DRM master left it.
    bool m_positioned = false;
    bool m_visible = false;
    bool m_flipPending = false;
    bool m_uploadDeferred = false;
    bool m_moveDeferred = false;
    bool m_failed = false;
};

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_DRM_CURSOR_H_
