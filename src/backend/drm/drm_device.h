// Copyright 2023 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/ozone/platform/drm/common/drm_wrapper.h
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#ifndef CUTEFISH_BACKEND_DRM_DRM_DEVICE_H_
#define CUTEFISH_BACKEND_DRM_DRM_DEVICE_H_

#include <functional>
#include <memory>

#include "backend/drm/drm_device_api.h"
#include "backend/drm/legacy_modeset.h"

namespace cutefish::backend {

// The fd is owned by the session and the GBM device by DrmBackend.
class DrmDevice final : public DrmDeviceApi, private LegacyKms
{
public:
    // `atomic` says whether the file took DRM_CLIENT_CAP_ATOMIC.
    DrmDevice(int fd, gbm_device *gbm, bool atomic);
    ~DrmDevice() override;

    int fd() const override { return m_fd; }

    gbm_device *gbmDevice() const override { return m_gbm; }
    bool canPrimeFallback() const override { return m_canPrimeFallback; }

    bool addFramebuffer(const FramebufferParams &params, uint32_t *framebufferId) override;
    bool removeFramebuffer(uint32_t framebufferId) override;
    bool exportCrtcFramebuffer(uint32_t crtcId, render::DmaBufAttributes *attributes) override;

    bool primeFdToHandle(int fd, uint32_t *handle) override;
    bool closeHandle(uint32_t handle) override;

    bool createPropertyBlob(const void *data, size_t size, uint32_t *id) override;
    void destroyPropertyBlob(uint32_t id) override;

    bool atomicCommit(const AtomicRequest &request, uint32_t flags, void *userData) override;

    bool setCursor(uint32_t crtcId, uint32_t handle, const base::Size &size,
                   const base::Point &hotspot) override;
    bool moveCursor(uint32_t crtcId, const base::Point &position) override;
    bool cursorWaitsForFlips() const override { return m_cursorWaitsForFlips; }
    bool flipTimesMarkRefresh() const override { return m_flipTimesMarkRefresh; }

    base::Size maxCursorSize() const override { return m_maxCursorSize; }

    bool createDumbBuffer(const base::Size &size, DumbBufferInfo *info) override;
    bool destroyDumbBuffer(uint32_t handle) override;
    void *mapDumbBuffer(uint32_t handle, uint64_t size) override;
    void unmapDumbBuffer(void *data, uint64_t size) override;

    void invalidate() { m_fd = -1; }

    // Null on a driver with atomic modesetting.
    LegacyModeset *legacy() const { return m_legacy.get(); }
    // See LegacyKms::waitForFlip().
    void setFlipWaiter(std::function<bool()> waiter) { m_flipWaiter = std::move(waiter); }

private:
    bool setCrtc(uint32_t crtcId, uint32_t framebufferId, const base::Point &offset,
                 std::vector<uint32_t> connectors, const drmModeModeInfo *mode) override;
    bool pageFlip(uint32_t crtcId, uint32_t framebufferId, void *userData) override;
    bool readMode(uint32_t blobId, drmModeModeInfo *mode) override;
    bool waitForFlip() override { return m_flipWaiter && m_flipWaiter(); }

    int m_fd = -1;
    gbm_device *m_gbm = nullptr;
    std::unique_ptr<LegacyModeset> m_legacy;
    std::function<bool()> m_flipWaiter;
    base::Size m_maxCursorSize;
    // Without drmModeSetCursor2 the caller folds the hotspot into the position.
    bool m_hasCursor2 = true;
    bool m_cursorWaitsForFlips = false;
    bool m_flipTimesMarkRefresh = false;
    bool m_canPrimeFallback = false;
};

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_DRM_DEVICE_H_
