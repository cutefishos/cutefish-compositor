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

#include "backend/drm/drm_device_api.h"
#include "render/color_transform.h"

namespace cutefish::backend {

struct DrmPlane;

class DrmCursor
{
public:
    DrmCursor(const DrmCursor&) = delete;
    DrmCursor& operator=(const DrmCursor&) = delete;
    ~DrmCursor();

    struct AtomicState {
        bool visible = false;
        uint32_t fbId = 0;
        base::Rect source;
        base::Rect destination;
    };

    // Null when the device has no cursor plane or its buffers cannot be
    // allocated. When `cursorPlane` supports ARGB8888 + linear, cursor updates
    // are staged as atomic plane state instead of legacy cursor ioctls.
    static std::unique_ptr<DrmCursor> create(DrmDeviceApi* device, uint32_t crtcId,
                                             const DrmPlane* cursorPlane = nullptr);

    // `pixels` is premultiplied ARGB32; false when the image is larger than the
    // plane can show.
    bool setImage(const uint8_t* pixels, const base::Size& size, int stride,
                  const base::Point& hotspot);

    void setTint(const render::ColorTransform& tint);

    void hide();

    // `position` is where the hotspot should land, in output pixels.
    void move(const base::Point& position);

    // On a device whose cursor ioctls wait for flips, a visible cursor keeps
    // only the newest image and position until the flip lands.
    void setFlipPending(bool pending);

    bool isVisible() const { return m_visible; }
    bool hasFailed() const { return m_failed; }
    bool isPositioned() const { return m_positioned; }
    bool hasImage() const { return !m_image.empty(); }
    bool restore();
    bool isAtomic() const { return m_atomic; }
    uint32_t planeId() const { return m_planeId; }
    AtomicState atomicState() const;
    bool hasPendingAtomicUpdate() const { return m_atomic && m_atomicDirty; }
    void markAtomicCommitted()
    {
        m_atomicDirty = false;
        m_committedFront = m_front;
        m_hasCommittedFront = m_visible;
    }

private:
    struct Buffer {
        DumbBufferInfo info;
        void* data = nullptr;
        uint32_t fbId = 0;
    };

    DrmCursor(DrmDeviceApi* device, uint32_t crtcId, const base::Size& size,
              std::array<Buffer, 2> buffers, bool atomic, uint32_t planeId);
    bool holdsForFlip() const;
    bool upload();

    DrmDeviceApi* m_device = nullptr;
    uint32_t m_crtcId = 0;
    base::Size m_size;
    std::array<Buffer, 2> m_buffers;
    size_t m_front = 0;
    size_t m_committedFront = 0;
    std::string m_image;
    base::Size m_imageSize;
    int m_imageStride = 0;
    render::ColorTransform m_tint;
    base::Point m_hotspot;
    base::Point m_position;
    // Until the first move the plane stays where the previous DRM master left it.
    bool m_positioned = false;
    bool m_visible = false;
    bool m_flipPending = false;
    bool m_uploadDeferred = false;
    bool m_moveDeferred = false;
    bool m_failed = false;
    bool m_atomic = false;
    uint32_t m_planeId = 0;
    bool m_atomicDirty = false;
    bool m_hasUploaded = false;
    bool m_hasCommittedFront = false;
};

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_DRM_CURSOR_H_
