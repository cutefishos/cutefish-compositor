// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "input/touchpad_scroll_filter.h"

#include <algorithm>
#include <cmath>

namespace cutefish::input {

namespace {

constexpr double kNominalDtMs = 8.0;
constexpr double kMinDtMs = 4.0;
constexpr double kMaxDtMs = 50.0;
constexpr double kSpeedEmaAlpha = 0.35;
constexpr int kSpikeMinSampleCount = 4;
constexpr double kSpikeMaxGapMs = 40.0;
constexpr double kSpikeMinDelta = 6.0;
constexpr double kSpikeFactor = 2.5;
constexpr double kSpikeFloor = 1.5;

} // namespace

void TouchpadScrollFilter::recenter(AxisState &state)
{
    state.anchor = state.pos;
    state.active = false;
    state.reversalsInBand = 0;
    state.lastRawDir = 0;
    state.emaSpeed = 0.0;
}

double TouchpadScrollFilter::filterAxis(AxisState &state, double raw, Timestamp timestamp,
                                        double dtMs, bool otherActive)
{
    if (!std::isfinite(raw) || raw == 0.0)
        return 0.0;

    double absRaw = std::abs(raw);
    if (m_sampleCount >= kSpikeMinSampleCount && state.active && dtMs <= kSpikeMaxGapMs) {
        const double expected = std::max(state.emaSpeed * dtMs, kSpikeFloor);
        const double maxAllowed = kSpikeFactor * expected;
        if (absRaw > kSpikeMinDelta && absRaw > maxAllowed) {
            raw = std::copysign(maxAllowed, raw);
            absRaw = maxAllowed;
        }
    }

    const double instSpeed = absRaw / dtMs;
    if (state.emaSpeed == 0.0)
        state.emaSpeed = instSpeed;
    else
        state.emaSpeed = kSpeedEmaAlpha * instSpeed + (1.0 - kSpeedEmaAlpha) * state.emaSpeed;

    const int rawDir = raw > 0.0 ? 1 : -1;
    const bool reversedSmall =
            state.lastRawDir != 0 && rawDir != state.lastRawDir && absRaw <= kHysteresisUnits;
    const double margin =
            (!state.active && otherActive) ? kSecondaryHysteresisUnits : kHysteresisUnits;

    state.pos += raw;
    const double diff = state.pos - state.anchor;

    if (std::abs(diff) <= margin) {
        if (reversedSmall)
            ++state.reversalsInBand;
        state.lastRawDir = rawDir;
        if (state.reversalsInBand >= 2) {
            recenter(state);
            return 0.0;
        }
        if (state.hasEmitted && state.reversalsInBand >= 1) {
            const double sinceEmitMs =
                    std::chrono::duration<double, std::milli>(timestamp - state.lastEmitTime).count();
            if (sinceEmitMs >= kIdleRecenterMs) {
                recenter(state);
                return 0.0;
            }
        }
        return 0.0;
    }

    // A tiny tremor reversal right at the edge of the hysteresis band should
    // settle instead of nudging the page by a fraction of a pixel.
    if (reversedSmall && state.reversalsInBand + 1 >= 2) {
        recenter(state);
        return 0.0;
    }

    const double newAnchor = state.pos - std::copysign(margin, diff);
    const double emitted = newAnchor - state.anchor;
    state.anchor = newAnchor;
    state.active = true;
    state.reversalsInBand = 0;
    state.lastRawDir = rawDir;
    state.lastEmitTime = timestamp;
    state.hasEmitted = true;
    return emitted;
}

base::PointF TouchpadScrollFilter::filter(Timestamp timestamp, const base::PointF &rawDelta)
{
    if (!std::isfinite(rawDelta.x()) || !std::isfinite(rawDelta.y()))
        return {};

    double dtMs = kNominalDtMs;
    if (m_hasEvent) {
        const double rawDtMs =
                std::chrono::duration<double, std::milli>(timestamp - m_lastEventTime).count();
        if (rawDtMs >= kPauseRecenterMs) {
            recenter(m_x);
            recenter(m_y);
            m_sampleCount = 0;
        }
        dtMs = std::clamp(rawDtMs, kMinDtMs, kMaxDtMs);
    }
    m_lastEventTime = timestamp;
    m_hasEvent = true;
    ++m_sampleCount;

    double outX = 0.0;
    double outY = 0.0;
    if (std::abs(rawDelta.y()) >= std::abs(rawDelta.x())) {
        outY = filterAxis(m_y, rawDelta.y(), timestamp, dtMs, m_x.active);
        outX = filterAxis(m_x, rawDelta.x(), timestamp, dtMs, m_y.active);
    } else {
        outX = filterAxis(m_x, rawDelta.x(), timestamp, dtMs, m_y.active);
        outY = filterAxis(m_y, rawDelta.y(), timestamp, dtMs, m_x.active);
    }

    if (outX != 0.0 || outY != 0.0)
        m_emittedInGesture = true;
    return base::PointF(outX, outY);
}

void TouchpadScrollFilter::reset()
{
    m_x = {};
    m_y = {};
    m_lastEventTime = {};
    m_hasEvent = false;
    m_emittedInGesture = false;
    m_sampleCount = 0;
}

} // namespace cutefish::input
