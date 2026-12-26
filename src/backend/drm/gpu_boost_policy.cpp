// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/gpu_boost_policy.h"

#include <algorithm>

namespace cutefish::backend {

void GpuBoostPolicy::compositorFrame(Time now)
{
    if (!m_active)
        return;
    if (m_lastFrame && now - *m_lastFrame <= kStreakGap)
        m_streak = std::min(kStreakFrames, m_streak + 1);
    else
        m_streak = 1;
    m_lastFrame = now;
    if (m_streak == kStreakFrames)
        m_holdUntil = now + kLinger;
}

void GpuBoostPolicy::expectAnimation(Time now)
{
    if (m_active)
        m_holdUntil = now + kLinger;
}

void GpuBoostPolicy::setActive(bool active)
{
    m_active = active;
    if (!active) {
        m_lastFrame.reset();
        m_holdUntil.reset();
        m_streak = 0;
    }
}

bool GpuBoostPolicy::holds(Time now) const
{
    return m_holdUntil && now < *m_holdUntil;
}

std::optional<GpuBoostPolicy::Time> GpuBoostPolicy::releaseTime() const
{
    return m_holdUntil;
}

} // namespace cutefish::backend
