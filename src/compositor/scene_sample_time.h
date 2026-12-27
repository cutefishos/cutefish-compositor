// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <algorithm>
#include <cmath>

namespace cutefish::compositor {

// Several native outputs can sample the same mutable animation scene at
// different rates. A fixed scheduler can supply an earlier nominal draw
// point than the variable scheduler just sampled. Never rewind the shared
// animation state in that case. This is not a clock or a pacing policy:
// each output retains its own deadlines, refresh interval and presentation
// timestamps, and sampling never requests another frame.
class SceneSampleTime
{
public:
    double sample(double frameTime)
    {
        // Renderer uses a negative time for a draw without a frame clock.
        // Do not let such draws (or a nonfinite value) poison the next sample.
        if (frameTime < 0 || !std::isfinite(frameTime))
            return frameTime;
        m_last = std::max(m_last, frameTime);
        return m_last;
    }

private:
    double m_last = -1;
};

} // namespace cutefish::compositor
