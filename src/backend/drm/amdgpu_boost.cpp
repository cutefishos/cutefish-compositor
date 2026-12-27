// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/amdgpu_boost.h"

#include <chrono>
#include <cstdint>
#include <utility>

#include <amdgpu_drm.h>
#include <xf86drm.h>

#include "base/event_loop.h"
#include "core/logging.h"

namespace cutefish::backend {

namespace {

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
        return contextOp(fd, AMDGPU_CTX_OP_SET_STABLE_PSTATE, context,
                         peak ? AMDGPU_CTX_STABLE_PSTATE_PEAK : AMDGPU_CTX_STABLE_PSTATE_NONE) == 0;
    });
}

AmdgpuBoost::AmdgpuBoost(std::function<bool(bool)> setPeak)
    : m_setPeak(std::move(setPeak))
{
    m_release.setSingleShot(true);
    m_release.onTimeout = [this] { onReleaseTimeout(); };
    m_thread = std::thread([this, alive = std::weak_ptr<bool>(m_alive)] { run(alive); });
}

AmdgpuBoost::~AmdgpuBoost()
{
    m_alive.reset();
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
    if (!m_policy.holds(now))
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
    const bool newSleep = sleeping && !m_sleeping;
    m_sleeping = sleeping;
    bool retry = false;
    {
        std::lock_guard lock(m_mutex);
        m_sleepAwaiting = sleeping;
        // A prior lock/seat release could have attempted NONE unsuccessfully
        // while the desired value already stayed false. Try it once for this
        // new sleep request, not in a worker retry loop. An in-flight/pending
        // command is enough; do not duplicate it.
        if (newSleep && !m_peak && !m_attemptedPeak && !m_applying
            && m_acceptedPeak != false && !m_retryRelease) {
            m_retryRelease = true;
            retry = true;
        }
        if (!sleeping)
            m_retryRelease = false;
    }
    updateActive();
    if (retry)
        m_changed.notify_one();
}

bool AmdgpuBoost::sleepReleaseConfirmed() const
{
    std::lock_guard lock(m_mutex);
    return !m_peak && !m_applying && !m_retryRelease && m_acceptedPeak == false;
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

void AmdgpuBoost::onReleaseTimeout()
{
    const auto now = GpuBoostPolicy::Clock::now();
    if (m_policy.holds(now))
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
        if (peak)
            m_retryRelease = false;
    }
    m_changed.notify_one();
}

void AmdgpuBoost::run(std::weak_ptr<bool> alive)
{
    std::unique_lock lock(m_mutex);
    while (true) {
        m_changed.wait(lock, [this] { return m_quit || m_peak != m_attemptedPeak || m_retryRelease; });
        if (m_quit)
            return;
        const bool peak = m_peak;
        m_retryRelease = false;
        m_applying = true;
        lock.unlock();
        const bool accepted = m_setPeak(peak);
        lock.lock();
        m_applying = false;
        m_attemptedPeak = peak;
        m_acceptedPeak = accepted ? std::optional(peak) : std::nullopt;
        const bool notify = m_sleepAwaiting;
        lock.unlock();
        if (notify) {
            m_loop->post([this, alive] {
                // The main-loop consumer re-reads current readiness; a
                // completion from a previous sleep cannot release a new one.
                if (!alive.expired())
                    sleepReleaseChanged();
            });
        }
        lock.lock();
    }
}

} // namespace cutefish::backend
