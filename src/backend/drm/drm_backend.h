// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_BACKEND_DRM_DRM_BACKEND_H_
#define CUTEFISH_BACKEND_DRM_DRM_BACKEND_H_

#include "backend/drm/drm_output.h"
#include "backend/drm/drm_vrr_faults.h"
#include "base/signal.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct gbm_device;

namespace cutefish::render {
class EglRenderer;
}

namespace cutefish::testing { struct NativeOutputFixture; }

namespace cutefish::backend {

class AmdgpuBoost;
class DrmDevice;
class DrmDeviceApi;
class DrmOutput;
class DrmHotplugMonitor;
class Session;

class DrmBackend
{
public:
    explicit DrmBackend(Session *session);
    ~DrmBackend();

    DrmBackend(const DrmBackend &) = delete;
    DrmBackend &operator=(const DrmBackend &) = delete;

    // An empty `devicePath` picks the first card with atomic modesetting.
    bool open(const std::string &devicePath = {});

    bool createOutputs();
    bool tryNextConfigurationResources();
    // Callers must not withdraw routing/cursor state while a native owner
    // installation or a libdrm event batch still prevents replacement.
    bool canReprobe() const;
    bool reprobe();
    void retainFlipEvent(std::unique_ptr<DrmOutput::FlipEvent> event);

    bool initRenderer();
    bool refreshDevices();
    std::vector<DrmOutput *> allOutputs(bool retiring = false) const;

    bool hasMonotonicPresentationClock() const { return m_monotonicPresentationClock; }

    int fd() const { return m_fd; }

    const std::string &devicePath() const { return m_devicePath; }

    std::string deviceKey() const;

    const std::string &driverName() const { return m_driverName; }

    uint64_t topologyEpoch() const { return m_topologyEpoch; }

    gbm_device *gbmDevice() const { return m_renderBackend ? m_renderBackend->gbmDevice() : m_gbm; }

    bool usesForeignRenderer() const { return m_renderBackend != nullptr; }

    uint32_t format() const { return m_format; }

    Session *session() const { return m_session; }

    render::EglRenderer *renderer() const
    {
        return m_renderBackend ? m_renderBackend->renderer() : m_renderer.get();
    }

    // Valid between open() and destruction.
    DrmDeviceApi *device() const;

    DrmOutput *primaryOutput() const
    {
        const auto outputs = allOutputs();
        return outputs.empty() ? nullptr : outputs.front();
    }

    const std::vector<std::unique_ptr<DrmOutput>> &outputs() const { return m_outputs; }

    const std::vector<std::unique_ptr<DrmOutput>> &retiringOutputs() const
    {
        return m_retiringOutputs;
    }

    void expectAnimation();
    void setSleeping(bool sleeping);
    bool sleepPreparationReady() const;
    base::Signal<> sleepPreparationChanged;
    // Applies to this device and any present or future secondary devices.
    void setFrameRateCap(double hz, std::optional<double> interactiveHz = std::nullopt);
    // Set before creating outputs (including secondary devices).
    void setExperimentalVrr(bool enabled);
    void setSessionBlocked(bool blocked);

    base::Signal<> outputsInvalidated;
    // Optional predicate is evaluated on the same posted turn as the actual
    // invalidation, not before another unguarded post.
    void invalidateOutputsLater(std::function<bool()> stillValid = {});

private:
    friend struct testing::NativeOutputFixture; // supplies an owned fake-device output in native binding tests
    friend class DrmBackendTestAccess;
    void invalidateOutputs();
    void stopWatching();
    void onDrmEvent();
    void onSessionActiveChanged(bool active);
    void closeDevice();
    // Revoke the session-owned DRM fd before destroying uncertain native owners.
    // No ordinary frame commit uses this device/topology mutation guard.
    void revokeNativeDevice();
    bool retireDevice();
    bool topologyBusy() const;
    bool createOutputsImpl();
    bool refreshDevicesImpl();
    void bindVrrFaultRoute(DrmOutput &output);

    static void pageFlipHandler(int fd, unsigned int sequence, unsigned int tvSec,
                                unsigned int tvUsec, unsigned int crtcId, void *userData);

    Session *m_session = nullptr;
    DrmBackend *m_renderBackend = nullptr;
    double m_frameRateCap = 0;
    double m_interactiveFrameRateCap = 0;
    bool m_experimentalVrr = false;
    // All native backends in this compositor share the persistent registry,
    // not their individual route fault flags. Capture physical device
    // identity at open: hot-unplug cannot turn this into a different key.
    std::shared_ptr<DrmVrrFaultRegistry> m_vrrFaults = std::make_shared<DrmVrrFaultRegistry>();
    std::string m_vrrFaultDeviceKey;
    bool m_autoDevices = false;
    int m_routeAlternative = 0;
    bool m_linearAttempt = false;
    std::vector<std::unique_ptr<DrmBackend>> m_devices;
    std::vector<std::unique_ptr<DrmBackend>> m_retiredDevices;

    bool m_monotonicPresentationClock = false;
    int m_fd = -1;
    int m_deviceId = -1;
    std::string m_devicePath;
    std::string m_driverName;

    std::unique_ptr<DrmDevice> m_device;
    std::unique_ptr<AmdgpuBoost> m_boost;
    base::Subscription m_boostSleepChanged;
    gbm_device *m_gbm = nullptr;
    uint32_t m_format = 0;

    int m_watch = 0;
    base::Subscription m_sessionActive;
    base::Subscription m_forwardInvalidation;
    std::vector<base::Subscription> m_hotplugSubscriptions;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    std::unique_ptr<render::EglRenderer> m_renderer;
    std::vector<std::unique_ptr<DrmOutput>> m_outputs;
    std::vector<std::unique_ptr<DrmOutput>> m_retiringOutputs;
    std::unique_ptr<DrmHotplugMonitor> m_hotplugMonitor;
    uint64_t m_topologyEpoch = 0;
    bool m_topologyChanging = false;
    unsigned m_drmEventDispatchDepth = 0;
    std::vector<std::unique_ptr<DrmOutput::FlipEvent>> m_retiredEvents;
};

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_DRM_BACKEND_H_
