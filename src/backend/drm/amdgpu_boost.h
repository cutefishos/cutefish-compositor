// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_BACKEND_DRM_AMDGPU_BOOST_H_
#define CUTEFISH_BACKEND_DRM_AMDGPU_BOOST_H_

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "backend/drm/gpu_boost_policy.h"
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
    // Calls setPeak on a thread of its own, since the pstate ioctl blocks for
    // milliseconds.
    explicit AmdgpuBoost(std::function<void(bool)> setPeak);
    ~AmdgpuBoost();

    AmdgpuBoost(const AmdgpuBoost &) = delete;
    AmdgpuBoost &operator=(const AmdgpuBoost &) = delete;

    void compositorFrame();
    void expectAnimation();
    void setActive(bool active);
    void setPerformanceProfile(bool performance);
    // Returns with the peak pstate given back when sleeping: holding it keeps
    // the GPU out of GFXOFF, which suspend-to-idle relies on.
    void setSleeping(bool sleeping);
    void setSessionBlocked(bool blocked);

private:
    void updateActive();
    void update(GpuBoostPolicy::Time now);
    void onReleaseTimeout();
    void want(bool peak);
    void run();

    const std::function<void(bool)> m_setPeak;
    GpuBoostPolicy m_policy;
    bool m_performance = false;
    bool m_active = true;
    bool m_sleeping = false;
    bool m_sessionBlocked = false;
    bool m_wanted = false;
    base::Timer m_release {core::mainLoop()};

    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::condition_variable m_settled;
    bool m_peak = false;
    bool m_applied = false;
    bool m_applying = false;
    bool m_quit = false;
    std::thread m_thread;
};

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_AMDGPU_BOOST_H_
