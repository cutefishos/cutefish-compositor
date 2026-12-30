// Copyright 2014 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/ozone/platform/drm/gpu/hardware_display_controller.cc
//           (SetCursor, MoveCursor, NextCursorBuffer, DrawCursor)
//           chromium/src/ui/ozone/platform/drm/gpu/drm_dumb_buffer.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "backend/drm/drm_cursor.h"

#include <algorithm>
#include <cstring>
#include <limits>

#include "backend/drm/drm_framebuffer.h"
#include "backend/drm/drm_multi_device_planner.h"

#include "core/logging.h"

namespace cutefish::backend {

std::optional<AtomicCursorPlane> AtomicDrmCursor::prepare(const render::CursorImage &image,
                                                        const base::Point &position,
                                                        const base::Size &outputSize)
{
    return prepareImage(image, position, outputSize, {});
}

std::optional<AtomicCursorPlane> AtomicDrmCursor::prepareSnapshot(
        const std::shared_ptr<const render::CursorImageStorage> &snapshot,
        const base::Point &position, const base::Size &outputSize)
{
    // view() assumes a representable tight stride. Check that the storage
    // covers the complete image before giving the upload path a raw view.
    if (!snapshot || snapshot->size.isEmpty()
        || snapshot->size.width() > std::numeric_limits<int>::max() / 4
        || uint64_t(snapshot->size.width()) * snapshot->size.height() * 4 != snapshot->pixels.size())
        return std::nullopt;
    return prepareImage(snapshot->view(), position, outputSize, snapshot);
}

std::optional<AtomicCursorPlane> AtomicDrmCursor::prepareImage(const render::CursorImage &image,
        const base::Point &position, const base::Size &outputSize,
        const std::shared_ptr<const render::CursorImageStorage> &snapshot)
{
    if (!m_device || !image.pixels || image.size.isEmpty() || outputSize.isEmpty()
        || image.stride <= 0 || int64_t(image.size.width()) * 4 > image.stride
        || !base::Rect(image.size).contains(image.hotspot))
        return std::nullopt;
    const bool sameSnapshot = snapshot && snapshot == m_snapshot;
    const base::Size maximum = sameSnapshot ? m_bufferSize : m_device->maxCursorSize();
    if (maximum.isEmpty() || image.size.width() > maximum.width()
        || image.size.height() > maximum.height()
        || int64_t(maximum.width()) * maximum.height() > kMaximumCpuCopyPixels)
        return std::nullopt;

    // Use the visible image rather than transparent padding to decide if the
    // plane intersects the output. The kernel clips the full padded plane at
    // signed CRTC coordinates; TEST_ONLY can reject unsupported clipping.
    const int64_t left = int64_t(position.x()) - image.hotspot.x();
    const int64_t top = int64_t(position.y()) - image.hotspot.y();
    if (left >= outputSize.width() || top >= outputSize.height()
        || left + image.size.width() <= 0 || top + image.size.height() <= 0
        || left < std::numeric_limits<int>::min() || top < std::numeric_limits<int>::min()
        || left + maximum.width() > std::numeric_limits<int>::max()
        || top + maximum.height() > std::numeric_limits<int>::max())
        return std::nullopt;

    const size_t bufferStride = size_t(maximum.width()) * 4;
    const size_t rowBytes = size_t(image.size.width()) * 4;
    bool sameImage = m_framebuffer && m_imageSize == image.size && m_bufferSize == maximum;
    for (int y = 0; !sameSnapshot && sameImage && y < image.size.height(); ++y)
        sameImage = std::memcmp(m_pixels.data() + size_t(y) * bufferStride,
                                image.pixels + size_t(y) * image.stride, rowBytes) == 0;
    if (!sameImage) {
        std::vector<uint8_t> padded(bufferStride * size_t(maximum.height()), 0);
        for (int y = 0; y < image.size.height(); ++y)
            std::memcpy(padded.data() + size_t(y) * bufferStride,
                        image.pixels + size_t(y) * image.stride, rowBytes);
        auto replacement = DrmFramebuffer::fromPixels(m_device, maximum, padded.data(),
                                                       uint32_t(bufferStride), DRM_FORMAT_ARGB8888);
        if (!replacement)
            return std::nullopt;
        // Do not mutate the old framebuffer even if a new shape arrives
        // before its flip. Accepted requests still have their exact leases.
        m_framebuffer = std::move(replacement);
        m_pixels = std::move(padded);
        m_imageSize = image.size;
        m_bufferSize = maximum;
    }

    m_snapshot = snapshot; // Publish the identity only after preparation succeeds.
    return AtomicCursorPlane {m_framebuffer, base::Rect(maximum),
                              base::Rect(base::Point(int(left), int(top)), maximum)};
}

void AtomicDrmCursor::clearCache()
{
    m_snapshot.reset();
    m_framebuffer.reset();
    m_pixels.clear();
    m_imageSize = {};
    m_bufferSize = {};
}

DrmCursor::DrmCursor(DrmDeviceApi* device, uint32_t crtcId, const base::Size& size,
                     std::array<Buffer, 2> buffers)
    : m_device(device)
    , m_crtcId(crtcId)
    , m_size(size)
    , m_buffers(buffers)
{
}

DrmCursor::~DrmCursor()
{
    hide();
    for (Buffer& buffer : m_buffers) {
        m_device->unmapDumbBuffer(buffer.data, buffer.info.size);
        if (buffer.info.handle)
            m_device->destroyDumbBuffer(buffer.info.handle);
    }
}

std::unique_ptr<DrmCursor> DrmCursor::create(DrmDeviceApi* device, uint32_t crtcId)
{
    if (!device || !crtcId)
        return nullptr;

    const base::Size size = device->maxCursorSize();
    if (size.isEmpty())
        return nullptr;

    std::array<Buffer, 2> buffers = {};
    for (Buffer& buffer : buffers) {
        if (!device->createDumbBuffer(size, &buffer.info))
            break;
        buffer.data = device->mapDumbBuffer(buffer.info.handle, buffer.info.size);
        if (!buffer.data)
            break;
        std::memset(buffer.data, 0, buffer.info.size);
    }

    const bool allocated = buffers[0].data && buffers[1].data;
    if (!allocated) {
        for (Buffer& buffer : buffers) {
            device->unmapDumbBuffer(buffer.data, buffer.info.size);
            if (buffer.info.handle)
                device->destroyDumbBuffer(buffer.info.handle);
        }
        CF_INFO(cfDrm) << "No hardware cursor buffers; the cursor stays composited";
        return nullptr;
    }

    return std::unique_ptr<DrmCursor>(new DrmCursor(device, crtcId, size, buffers));
}

bool DrmCursor::setImage(const uint8_t* pixels, const base::Size& size, int stride,
                         const base::Point& hotspot)
{
    if (m_failed || !pixels || size.isEmpty())
        return false;
    if (size.width() > m_size.width() || size.height() > m_size.height())
        return false;

    const size_t bytes = size_t(stride) * (size.height() - 1) + size_t(size.width()) * 4;
    if (m_visible && size == m_imageSize && stride == m_imageStride && hotspot == m_hotspot
        && m_image.size() == bytes && std::memcmp(m_image.data(), pixels, bytes) == 0) {
        return true;
    }

    m_image.assign(reinterpret_cast<const char*>(pixels), bytes);
    m_imageSize = size;
    m_imageStride = stride;
    m_hotspot = hotspot;
    if (m_visible && holdsForFlip()) {
        m_uploadDeferred = true;
        return true;
    }
    return upload();
}

void DrmCursor::setTint(const render::ColorTransform& tint)
{
    if (tint == m_tint)
        return;
    m_tint = tint;
    if (!m_visible || m_image.empty())
        return;
    if (holdsForFlip())
        m_uploadDeferred = true;
    else
        upload();
}

bool DrmCursor::holdsForFlip() const
{
    return m_flipPending && m_device->cursorWaitsForFlips();
}

bool DrmCursor::upload()
{
    m_uploadDeferred = false;
    // Never write into the buffer the display is scanning out.
    const size_t back = m_visible ? (m_front ^ 1) : m_front;
    Buffer& buffer = m_buffers[back];

    std::memset(buffer.data, 0, buffer.info.size);
    auto* destination = static_cast<uint8_t*>(buffer.data);
    const auto* pixels = reinterpret_cast<const uint8_t*>(m_image.data());
    const int rowBytes = m_imageSize.width() * 4;
    for (int y = 0; y < m_imageSize.height(); ++y) {
        uint8_t* row = destination + static_cast<size_t>(y) * buffer.info.stride;
        std::memcpy(row, pixels + static_cast<size_t>(y) * m_imageStride,
                    static_cast<size_t>(rowBytes));
        if (m_tint.isIdentity())
            continue;
        const auto scaled = [](uint8_t value, float gain) {
            return uint8_t(std::min(255.0f, value * gain + 0.5f));
        };
        // The plane reads ARGB8888: blue, green, red and alpha in memory.
        for (int x = 0; x < rowBytes; x += 4) {
            row[x] = scaled(row[x], m_tint.blue);
            row[x + 1] = scaled(row[x + 1], m_tint.green);
            row[x + 2] = scaled(row[x + 2], m_tint.red);
        }
    }

    // Installing an image may disturb the native position, even when its
    // hotspot is unchanged.
    invalidatePosition();
    if (!m_device->setCursor(m_crtcId, buffer.info.handle, m_size, m_hotspot)) {
        CF_INFO(cfDrm) << "The driver rejected the hardware cursor; compositing it instead";
        m_failed = true;
        m_visible = false;
        return false;
    }

    m_front = back;
    m_visible = true;
    if (m_positioned) {
        m_moveDeferred = false;
        moveNative();
    }
    return true;
}

void DrmCursor::hide()
{
    invalidatePosition();
    m_uploadDeferred = false;
    m_moveDeferred = false;
    if (!m_visible)
        return;
    m_visible = false;
    m_device->setCursor(m_crtcId, 0, base::Size(-1, -1), base::Point());
}

void DrmCursor::move(const base::Point& position)
{
    m_position = position;
    m_positioned = true;
    if (!m_visible)
        return;
    if (holdsForFlip()) {
        m_moveDeferred = true;
        return;
    }
    moveNative();
}

void DrmCursor::moveNative()
{
    const base::Point native = m_position - m_hotspot;
    if (m_appliedPosition && *m_appliedPosition == native)
        return;
    if (m_device->moveCursor(m_crtcId, native))
        m_appliedPosition = native;
    else
        invalidatePosition();
}

void DrmCursor::setFlipPending(bool pending)
{
    m_flipPending = pending;
    if (pending)
        return;
    if (m_uploadDeferred) {
        upload();
        return;
    }
    if (!m_moveDeferred)
        return;
    m_moveDeferred = false;
    if (m_visible)
        moveNative();
}

} // namespace cutefish::backend
