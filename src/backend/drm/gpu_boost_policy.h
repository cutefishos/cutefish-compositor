// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_BACKEND_DRM_GPU_BOOST_POLICY_H_
#define CUTEFISH_BACKEND_DRM_GPU_BOOST_POLICY_H_

#include <chrono>
#include <optional>

namespace cutefish::backend {

// Holds the clock from the kStreakFrames-th compositor frame in a row, each
// within kStreakGap of the one before, until kLinger after the last of them,
// never while inactive; client frames do not count. An announced animation is
// held at once by expectAnimation(), so a stray pair of frames costs no peak
// clocks: holding them keeps the GPU out of its idle state for the whole
// linger after nothing is being drawn.
class GpuBoostPolicy
{
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;

    static constexpr Clock::duration kStreakGap = std::chrono::milliseconds(100);
    static constexpr Clock::duration kLinger = std::chrono::milliseconds(500);
    static constexpr unsigned kStreakFrames = 3;

    void compositorFrame(Time now);
    void expectAnimation(Time now);

    void setActive(bool active);

    bool holds(Time now) const;

    // Empty before a hold and while inactive.
    std::optional<Time> releaseTime() const;

private:
    bool m_active = true;
    unsigned m_streak = 0;
    std::optional<Time> m_lastFrame;
    std::optional<Time> m_holdUntil;
};

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_GPU_BOOST_POLICY_H_
