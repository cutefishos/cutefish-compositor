// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "input/touchpad_scroll_filter.h"

#include <gtest/gtest.h>

#include <chrono>

using cutefish::base::PointF;
using cutefish::input::Timestamp;
using cutefish::input::TouchpadScrollFilter;
using namespace std::chrono_literals;

namespace {

Timestamp at(int ms)
{
    return Timestamp(std::chrono::milliseconds(ms));
}

} // namespace

TEST(TouchpadScrollFilter, SuppressesNaturalFingerVibration)
{
    TouchpadScrollFilter filter;
    const double tremor[] = {1.5, -1.4, 1.8, -1.6, 1.2, -1.5, 1.7, -1.3, 1.1, -1.2};
    for (int i = 0; i < 10; ++i) {
        const PointF out = filter.filter(at(i * 8), {0.4 * ((i % 2) ? 1 : -1), tremor[i]});
        EXPECT_TRUE(out.isOrigin()) << "at step " << i;
    }
    EXPECT_FALSE(filter.emittedInGesture());
}

TEST(TouchpadScrollFilter, SilencesTremorAfterStoppingAndReCenters)
{
    TouchpadScrollFilter filter;
    // Scroll down actively for several frames.
    int t = 0;
    for (int i = 0; i < 6; ++i, t += 8) {
        const PointF out = filter.filter(at(t), {0.0, 6.0});
        if (i > 0)
            EXPECT_GT(out.y(), 0.0);
    }
    EXPECT_TRUE(filter.emittedInGesture());

    // Fingers stop and tremble back and forth around the resting position.
    const double postStopTremor[] = {-0.9, 1.0, -0.8, 0.9, -1.1, 1.0, -0.7, 0.8};
    for (double dy : postStopTremor) {
        const PointF out = filter.filter(at(t), {0.0, dy});
        EXPECT_TRUE(out.isOrigin());
        t += 8;
    }
}

TEST(TouchpadScrollFilter, PreservesDeliberateSlowUnidirectionalScroll)
{
    TouchpadScrollFilter filter;
    double total = 0.0;
    int t = 0;
    for (int i = 0; i < 20; ++i, t += 8)
        total += filter.filter(at(t), {0.0, 0.8}).y();

    // 20 * 0.8 = 16.0 total raw units minus the 4.5-unit hysteresis margin.
    EXPECT_NEAR(total, 16.0 - TouchpadScrollFilter::kHysteresisUnits, 1e-6);
}

TEST(TouchpadScrollFilter, BlocksSidewaysWobbleDuringVerticalScroll)
{
    TouchpadScrollFilter filter;
    double totalX = 0.0;
    double totalY = 0.0;
    int t = 0;
    for (int i = 0; i < 12; ++i, t += 8) {
        const double wobbleX = (i % 2 == 0) ? 1.8 : -1.7;
        const PointF out = filter.filter(at(t), {wobbleX, 5.0});
        totalX += out.x();
        totalY += out.y();
    }
    EXPECT_DOUBLE_EQ(totalX, 0.0);
    EXPECT_GT(totalY, 50.0);
}

TEST(TouchpadScrollFilter, ClampsSingleFrameLiftOffSpikeAfterSteadyScroll)
{
    TouchpadScrollFilter filter;
    int t = 0;
    // Steady gentle scroll at ~2.5 units per 8ms.
    for (int i = 0; i < 6; ++i, t += 8)
        filter.filter(at(t), {0.0, 2.5});

    // Capacitive peel-off burst right before lift.
    const PointF spikeOut = filter.filter(at(t), {0.0, 18.0});
    EXPECT_LT(spikeOut.y(), 10.0);
    EXPECT_GT(spikeOut.y(), 0.0);
}

TEST(TouchpadScrollFilter, PreservesImmediateFastFlickFromRest)
{
    TouchpadScrollFilter filter;
    const PointF first = filter.filter(at(0), {0.0, 16.0});
    const PointF second = filter.filter(at(8), {0.0, 20.0});
    EXPECT_NEAR(first.y(), 16.0 - TouchpadScrollFilter::kHysteresisUnits, 1e-6);
    EXPECT_NEAR(second.y(), 20.0, 1e-6);
}

TEST(TouchpadScrollFilter, ResetClearsGestureState)
{
    TouchpadScrollFilter filter;
    EXPECT_GT(filter.filter(at(0), {0.0, 10.0}).y(), 0.0);
    EXPECT_TRUE(filter.emittedInGesture());

    filter.reset();
    EXPECT_FALSE(filter.emittedInGesture());
    EXPECT_TRUE(filter.filter(at(20), {0.0, 2.0}).isOrigin());
}
