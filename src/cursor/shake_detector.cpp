// Copyright 2026 KintsugiOS
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cursor/shake_detector.h"

#include <algorithm>
#include <cmath>

namespace cutefish::cursor {

bool ShakeDetector::move(const base::PointF &position, double timeMs)
{
    // A mouse may report 8000 times a second; one sample every few milliseconds is enough.
    constexpr double kSampleMs = 4;
    if (m_samples.size() >= 2 && timeMs - m_samples[m_samples.size() - 2].timeMs < kSampleMs)
        m_samples.back() = {position, timeMs};
    else
        m_samples.push_back({position, timeMs});
    while (timeMs - m_samples.front().timeMs > kWindowMs)
        m_samples.pop_front();

    double left = position.x(), right = left, top = position.y(), bottom = top;
    double distance = 0;
    for (size_t i = 0; i < m_samples.size(); ++i) {
        const base::PointF &point = m_samples[i].position;
        left = std::min(left, point.x());
        right = std::max(right, point.x());
        top = std::min(top, point.y());
        bottom = std::max(bottom, point.y());
        if (i > 0) {
            const base::PointF &before = m_samples[i - 1].position;
            distance += std::hypot(point.x() - before.x(), point.y() - before.y());
        }
    }
    const double extent = std::hypot(right - left, bottom - top);
    return extent >= kMinimumExtent && distance >= kStrokes * extent;
}

} // namespace cutefish::cursor
