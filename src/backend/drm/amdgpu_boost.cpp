// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/amdgpu_boost.h"

#include <chrono>
#include <cstdint>
#include <utility>

#include <amdgpu_drm.h>
#include <xf86drm.h>

#include "core/logging.h"

namespace cutefish::backend {

namespace {

// Bounds the wait for the driver, so a stuck ioctl does not freeze the session.
constexpr auto kReleaseTimeout = std::chrono::seconds(1);

int contextOp(int fd, uint32_t op, uint32_t context, uint32_t flags, uint32_t *allocated = nullptr)
{
    drm_amdgpu_ctx args = {};
    args.in.op = op;
    args.in.ctx_id = context;
    args.in.flags = flags;
    const int result = drmCommandWriteRead(fd, DRM_AMDGPU_CTX, &args, sizeof(args));
    if (result == 0 && allocated)
        *allocated = args.out.alloc.ctx_id;
    return result;
}

// The powerplay managers of these families force the fan to full speed for
// the peak pstate.
bool peakForcesFan(int fd)
{
    drm_amdgpu_info_device info = {};
    drm_amdgpu_info request = {};
    request.return_pointer = reinterpret_cast<uintptr_t>(&info);
    request.return_size = sizeof(info);
    request.query = AMDGPU_INFO_DEV_INFO;
    return drmCommandWrite(fd, DRM_AMDGPU_INFO, &request, sizeof(request)) != 0
            || info.family <= AMDGPU_FAMILY_AI;
}

} // namespace

std::unique_ptr<AmdgpuBoost> AmdgpuBoost::create(int fd)
{
    if (peakForcesFan(fd))
        return nullptr;

    uint32_t context = 0;
    if (contextOp(fd, AMDGPU_CTX_OP_ALLOC_CTX, 0, 0, &context) != 0)
        return nullptr;
    const std::shared_ptr<void> owner(nullptr, [fd, context](void *) {
        contextOp(fd, AMDGPU_CTX_OP_FREE_CTX, context, 0);
    });
    return std::make_unique<AmdgpuBoost>([fd, context, owner](bool peak) {
        // Fails with EBUSY while another context holds a pstate; frames then
        // run at the clock they get.
        contextOp(fd, AMDGPU_CTX_OP_SET_STABLE_PSTATE, context,
                  peak ? AMDGPU_CTX_STABLE_PSTATE_PEAK : AMDGPU_CTX_STABLE_PSTATE_NONE);
    });
}

AmdgpuBoost::AmdgpuBoost(std::function<void(bool)> setPeak)
    : m_setPeak(std::move(setPeak))
{
    m_release.setSingleShot(true);
    m_release.onTimeout = [this] { onReleaseTimeout(); };
    m_thread = std::thread([this] { run(); });
}

AmdgpuBoost::~AmdgpuBoost()
{
    {
        std::lock_guard lock(m_mutex);
        m_quit = true;
    }
    m_changed.notify_one();
    m_thread.join();
}

void AmdgpuBoost::compositorFrame()
{
    const auto now = GpuBoostPolicy::Clock::now();
    m_policy.compositorFrame(now);
    update(now);
}

void AmdgpuBoost::expectAnimation()
{
    const auto now = GpuBoostPolicy::Clock::now();
    m_policy.expectAnimation(now);
    update(now);
}

void AmdgpuBoost::update(GpuBoostPolicy::Time now)
{
    if (!m_performance || !m_policy.holds(now))
        return;
    want(true);
    if (!m_release.isActive())
        m_release.start(*m_policy.releaseTime() - now);
}

void AmdgpuBoost::setActive(bool active)
{
    m_active = active;
    updateActive();
}

void AmdgpuBoost::setSessionBlocked(bool blocked)
{
    m_sessionBlocked = blocked;
    updateActive();
}

void AmdgpuBoost::setSleeping(bool sleeping)
{
    m_sleeping = sleeping;
    updateActive();
    if (!sleeping)
        return;

    std::unique_lock lock(m_mutex);
    if (!m_settled.wait_for(lock, kReleaseTimeout, [this] { return !m_applying && !m_applied; }))
        CF_WARNING(cfDrm) << "The GPU still holds its peak clock while going to sleep";
}

void AmdgpuBoost::updateActive()
{
    const bool active = m_active && !m_sleeping && !m_sessionBlocked;
    m_policy.setActive(active);
    if (!active) {
        m_release.stop();
        want(false);
    }
}

void AmdgpuBoost::setPerformanceProfile(bool performance)
{
    if (performance == m_performance)
        return;
    m_performance = performance;
    if (performance) {
        update(GpuBoostPolicy::Clock::now());
    } else {
        m_release.stop();
        want(false);
    }
}

void AmdgpuBoost::onReleaseTimeout()
{
    const auto now = GpuBoostPolicy::Clock::now();
    if (m_performance && m_policy.holds(now))
        m_release.start(*m_policy.releaseTime() - now);
    else
        want(false);
}

void AmdgpuBoost::want(bool peak)
{
    if (peak == m_wanted)
        return;
    m_wanted = peak;
    {
        std::lock_guard lock(m_mutex);
        m_peak = peak;
    }
    m_changed.notify_one();
}

void AmdgpuBoost::run()
{
    std::unique_lock lock(m_mutex);
    while (true) {
        m_changed.wait(lock, [this] { return m_quit || m_peak != m_applied; });
        if (m_quit)
            return;
        const bool peak = m_peak;
        m_applying = true;
        lock.unlock();
        m_setPeak(peak);
        lock.lock();
        m_applying = false;
        m_applied = peak;
        m_settled.notify_all();
    }
}

} // namespace cutefish::backend
