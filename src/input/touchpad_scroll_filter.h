// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_INPUT_TOUCHPAD_SCROLL_FILTER_H_
#define CUTEFISH_INPUT_TOUCHPAD_SCROLL_FILTER_H_

#include "base/geometry.h"
#include "input/types.h"

namespace cutefish::input {

// Filters raw libinput two-finger scroll deltas (~10.5 units/mm) to suppress
// natural human finger tremor while preserving responsive scrolling, and to
// tame single-frame lift-off spikes before wl_pointer.axis_stop.
class TouchpadScrollFilter
{
public:
    static constexpr double kHysteresisUnits = 4.5;
    static constexpr double kSecondaryHysteresisUnits = 7.5;
    static constexpr double kIdleRecenterMs = 60.0;
    static constexpr double kPauseRecenterMs = 80.0;

    base::PointF filter(Timestamp timestamp, const base::PointF &rawDelta);
    void reset();

    bool emittedInGesture() const { return m_emittedInGesture; }

private:
    struct AxisState {
        double pos = 0.0;
        double anchor = 0.0;
        double emaSpeed = 0.0;
        int lastRawDir = 0;
        int reversalsInBand = 0;
        bool active = false;
        bool hasEmitted = false;
        Timestamp lastEmitTime {};
    };

    double filterAxis(AxisState &state, double raw, Timestamp timestamp, double dtMs,
                      bool otherActive);
    static void recenter(AxisState &state);

    AxisState m_x;
    AxisState m_y;
    Timestamp m_lastEventTime {};
    bool m_hasEvent = false;
    bool m_emittedInGesture = false;
    int m_sampleCount = 0;
};

} // namespace cutefish::input

#endif // CUTEFISH_INPUT_TOUCHPAD_SCROLL_FILTER_H_
