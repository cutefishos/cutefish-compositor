// Copyright 2026 KintsugiOS
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <deque>

#include "base/geometry.h"

namespace cutefish::cursor {

// Tells a pointer shaken to find it from one that is going somewhere: a shaken
// one covers far more distance than the area it stays in is wide.
class ShakeDetector
{
public:
    static constexpr double kWindowMs = 800;
    // Logical pixels; smaller movements are precise work, not shaking.
    static constexpr double kMinimumExtent = 100;
    // How often the extent has to be covered within the window.
    static constexpr double kStrokes = 4;

    // `timeMs` never goes back. True while the pointer is being shaken.
    bool move(const base::PointF &position, double timeMs);

    void reset() { m_samples.clear(); }

private:
    struct Sample {
        base::PointF position;
        double timeMs;
    };

    std::deque<Sample> m_samples;
};

} // namespace cutefish::cursor
