// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_BACKEND_DRM_AMDGPU_BOOST_H_
#define CUTEFISH_BACKEND_DRM_AMDGPU_BOOST_H_

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "backend/drm/gpu_boost_policy.h"
#include "base/signal.h"
#include "base/timer.h"
#include "core/main_loop.h"

namespace cutefish::backend {

// Holds an amdgpu device at its peak stable pstate: under CPU load the SMU
// otherwise gives the power budget to the CPU and frames are missed.
class AmdgpuBoost
{
public:
    // Null when the device refuses a context, or the peak pstate would run
    // its fan at full speed.
    static std::unique_ptr<AmdgpuBoost> create(int fd);
    // Calls setPeak on a worker; true means the driver accepted that state.
    // A failed command never certifies the clock as released.
    explicit AmdgpuBoost(std::function<bool(bool)> setPeak);
    ~AmdgpuBoost();

    AmdgpuBoost(const AmdgpuBoost &) = delete;
    AmdgpuBoost &operator=(const AmdgpuBoost &) = delete;

    void compositorFrame();
    void expectAnimation();
    void setActive(bool active);
    // Requests release without blocking the display/event loop. SleepLock
    // keeps its existing delay inhibitor until this is confirmed or its
    // bounded preparation deadline expires.
    void setSleeping(bool sleeping);
    bool sleepReleaseConfirmed() const;
    // Main-loop readiness notification, only while a sleep request is active.
    base::Signal<> sleepReleaseChanged;
    void setSessionBlocked(bool blocked);

private:
    void updateActive();
    void update(GpuBoostPolicy::Time now);
    void onReleaseTimeout();
    void want(bool peak);
    void run(std::weak_ptr<bool> alive);

    const std::function<bool(bool)> m_setPeak;
    base::EventLoop *const m_loop = core::mainLoop();
    // The worker only sees a copy of the weak pointer. Invalidate before
    // joining; posted tasks never use an already-destroyed boost.
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    GpuBoostPolicy m_policy;
    bool m_active = true;
    bool m_sleeping = false;
    bool m_sessionBlocked = false;
    bool m_wanted = false;
    base::Timer m_release {core::mainLoop()};

    mutable std::mutex m_mutex;
    std::condition_variable m_changed;
    bool m_peak = false;
    // The last attempted command coalesces demand even on failure; the
    // driver's accepted state (new context starts at NONE) is separate.
    bool m_attemptedPeak = false;
    std::optional<bool> m_acceptedPeak = false;
    bool m_applying = false;
    bool m_retryRelease = false;
    bool m_sleepAwaiting = false;
    bool m_quit = false;
    std::thread m_thread;
};

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_AMDGPU_BOOST_H_
