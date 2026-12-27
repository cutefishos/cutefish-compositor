// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "backend/drm/gpu_boost_policy.h"

using cutefish::backend::GpuBoostPolicy;
using namespace std::chrono_literals;

TEST(GpuBoostPolicyTest, NothingIsHeldBeforeAFrame)
{
    GpuBoostPolicy policy;
    EXPECT_FALSE(policy.holds(GpuBoostPolicy::Time {}));
    EXPECT_FALSE(policy.releaseTime());
}

TEST(GpuBoostPolicyTest, OneOffRedrawsHoldNothing)
{
    GpuBoostPolicy policy;
    auto now = GpuBoostPolicy::Time {};
    for (int i = 0; i < 10; ++i) {
        policy.compositorFrame(now);
        EXPECT_FALSE(policy.holds(now));
        now += 500ms;
    }
    policy.compositorFrame(now + 60s);
    EXPECT_FALSE(policy.holds(now + 60s));
    EXPECT_FALSE(policy.releaseTime());
}

TEST(GpuBoostPolicyTest, APairOfFramesHoldsNothing)
{
    GpuBoostPolicy policy;
    const GpuBoostPolicy::Time start {};
    policy.compositorFrame(start);
    EXPECT_FALSE(policy.holds(start));
    const auto second = start + GpuBoostPolicy::kStreakGap;
    policy.compositorFrame(second);
    EXPECT_FALSE(policy.holds(second));
    EXPECT_FALSE(policy.releaseTime());
}

TEST(GpuBoostPolicyTest, AThirdFrameSoonAfterStartsTheHold)
{
    GpuBoostPolicy policy;
    const GpuBoostPolicy::Time start {};
    policy.compositorFrame(start);
    policy.compositorFrame(start + 20ms);
    EXPECT_FALSE(policy.holds(start + 20ms));
    const auto third = start + 40ms;
    policy.compositorFrame(third);
    EXPECT_TRUE(policy.holds(third));
    EXPECT_EQ(policy.releaseTime(), third + GpuBoostPolicy::kLinger);
}

TEST(GpuBoostPolicyTest, FramesHoldUntilTheyStopForTheLinger)
{
    GpuBoostPolicy policy;
    auto now = GpuBoostPolicy::Time {};
    policy.compositorFrame(now);
    for (int i = 0; i < 40; ++i) {
        now += 50ms;
        policy.compositorFrame(now);
        // The first frames of a streak do not hold the clock yet.
        EXPECT_EQ(policy.holds(now), i + 1 >= int(GpuBoostPolicy::kStreakFrames) - 1);
    }
    EXPECT_EQ(policy.releaseTime(), now + GpuBoostPolicy::kLinger);
    EXPECT_TRUE(policy.holds(now + GpuBoostPolicy::kLinger - 1ms));
    EXPECT_FALSE(policy.holds(now + GpuBoostPolicy::kLinger));
}

TEST(GpuBoostPolicyTest, OneOffRedrawsDoNotExtendTheHold)
{
    GpuBoostPolicy policy;
    const GpuBoostPolicy::Time start {};
    policy.compositorFrame(start);
    policy.compositorFrame(start + 20ms);
    policy.compositorFrame(start + 40ms);
    ASSERT_TRUE(policy.holds(start + 40ms));
    const auto release = start + 40ms + GpuBoostPolicy::kLinger;
    // A blinking caret, whose interval is shorter than the linger.
    policy.compositorFrame(start + 495ms);
    EXPECT_TRUE(policy.holds(start + 495ms));
    EXPECT_EQ(policy.releaseTime(), release);
    policy.compositorFrame(start + 970ms);
    EXPECT_FALSE(policy.holds(start + 970ms));
}

TEST(GpuBoostPolicyTest, AnAnimationDuringTheLingerExtendsTheHold)
{
    GpuBoostPolicy policy;
    const GpuBoostPolicy::Time start {};
    policy.compositorFrame(start);
    policy.compositorFrame(start + 20ms);
    policy.compositorFrame(start + 300ms);
    policy.compositorFrame(start + 316ms);
    policy.compositorFrame(start + 332ms);
    EXPECT_EQ(policy.releaseTime(), start + 332ms + GpuBoostPolicy::kLinger);
}

TEST(GpuBoostPolicyTest, AnInactiveSessionReleasesAndIgnoresFrames)
{
    GpuBoostPolicy policy;
    const GpuBoostPolicy::Time start {};
    policy.compositorFrame(start);
    policy.compositorFrame(start + 10ms);
    policy.compositorFrame(start + 20ms);
    ASSERT_TRUE(policy.holds(start + 20ms));
    policy.setActive(false);
    EXPECT_FALSE(policy.holds(start + 20ms));
    EXPECT_FALSE(policy.releaseTime());
    policy.compositorFrame(start + 30ms);
    policy.compositorFrame(start + 40ms);
    policy.compositorFrame(start + 50ms);
    EXPECT_FALSE(policy.holds(start + 50ms));
    policy.setActive(true);
    policy.compositorFrame(start + 60ms);
    EXPECT_FALSE(policy.holds(start + 60ms));
    policy.compositorFrame(start + 70ms);
    EXPECT_FALSE(policy.holds(start + 70ms));
    policy.compositorFrame(start + 80ms);
    EXPECT_TRUE(policy.holds(start + 80ms));
}

TEST(GpuBoostPolicyTest, AnExpectedAnimationHoldsBeforeItsFirstFrame)
{
    GpuBoostPolicy policy;
    const GpuBoostPolicy::Time start {};
    policy.expectAnimation(start);
    EXPECT_TRUE(policy.holds(start));
    EXPECT_EQ(policy.releaseTime(), start + GpuBoostPolicy::kLinger);
    policy.compositorFrame(start + 300ms);
    policy.compositorFrame(start + 316ms);
    policy.compositorFrame(start + 332ms);
    EXPECT_TRUE(policy.holds(start + GpuBoostPolicy::kLinger));
    policy.setActive(false);
    policy.expectAnimation(start + 400ms);
    EXPECT_FALSE(policy.holds(start + 400ms));
}
