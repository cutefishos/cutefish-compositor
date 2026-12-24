// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include <atomic>
#include <chrono>
#include <thread>

#include <gtest/gtest.h>

#include "backend/drm/amdgpu_boost.h"
#include "loop_test_util.h"

using cutefish::backend::AmdgpuBoost;
using namespace cutefish;
using namespace std::chrono_literals;

namespace {

class AmdgpuBoostTest : public testing::Test
{
protected:
    // Slow enough for a call that does not wait to be seen.
    AmdgpuBoost boost {[this](bool peak) {
        ++calls;
        std::this_thread::sleep_for(50ms);
        held = peak;
    }};

    bool waitForHeld()
    {
        return test::runUntil([this] { return held.load(); });
    }

    static inline std::atomic<int> calls;
    static inline std::atomic<bool> held;

    void SetUp() override
    {
        calls = 0;
        held = false;
        boost.setPerformanceProfile(true);
    }
};

} // namespace

TEST_F(AmdgpuBoostTest, SleepWaitsForTheRelease)
{
    boost.expectAnimation();
    ASSERT_TRUE(waitForHeld());
    boost.setSleeping(true);
    EXPECT_FALSE(held);
}

TEST_F(AmdgpuBoostTest, SleepWaitsForARaiseUnderWay)
{
    boost.expectAnimation();
    ASSERT_TRUE(test::runUntil([] { return calls == 1; }));
    boost.setSleeping(true);
    EXPECT_FALSE(held);
    EXPECT_EQ(calls, 2);
}

TEST_F(AmdgpuBoostTest, NothingRaisesTheClockWhileSleeping)
{
    boost.setSleeping(true);
    boost.setActive(true);
    boost.expectAnimation();
    boost.compositorFrame();
    boost.compositorFrame();
    test::runFor(100ms);
    EXPECT_EQ(calls, 0);

    boost.setSleeping(false);
    boost.expectAnimation();
    EXPECT_TRUE(waitForHeld());
}

TEST_F(AmdgpuBoostTest, WakingLeavesAnInactiveSeatReleased)
{
    boost.setActive(false);
    boost.setSleeping(true);
    boost.setSleeping(false);
    boost.expectAnimation();
    test::runFor(100ms);
    EXPECT_EQ(calls, 0);
}

TEST_F(AmdgpuBoostTest, LockBeforeSleepReleasesAndBlocksBoostUntilUnlock)
{
    boost.expectAnimation();
    ASSERT_TRUE(waitForHeld());
    boost.setSessionBlocked(true);
    ASSERT_TRUE(test::runUntil([] { return !held.load(); }));
    boost.expectAnimation();
    boost.compositorFrame();
    boost.compositorFrame();
    test::runFor(100ms);
    EXPECT_EQ(calls, 2);
    boost.setSleeping(true);
    boost.setSleeping(false);
    boost.expectAnimation();
    test::runFor(100ms);
    EXPECT_EQ(calls, 2);
    boost.setSessionBlocked(false);
    boost.expectAnimation();
    EXPECT_TRUE(waitForHeld());
}

TEST_F(AmdgpuBoostTest, UnlockCannotOverrideSleepOrInactiveSeat)
{
    boost.setSleeping(true);
    boost.setSessionBlocked(true);
    boost.setSessionBlocked(false);
    boost.expectAnimation();
    test::runFor(100ms);
    EXPECT_EQ(calls, 0);
    boost.setActive(false);
    boost.setSleeping(false);
    boost.setSessionBlocked(true);
    boost.setSessionBlocked(false);
    boost.expectAnimation();
    test::runFor(100ms);
    EXPECT_EQ(calls, 0);
}

TEST(AmdgpuBoostProfileTest, PeakBoostIsDisabledByDefault)
{
    std::atomic<int> calls = 0;
    AmdgpuBoost boost {[&](bool) { ++calls; }};
    boost.expectAnimation();
    boost.compositorFrame();
    boost.compositorFrame();
    test::runFor(100ms);
    EXPECT_EQ(calls, 0);
}

TEST_F(AmdgpuBoostTest, PerformanceProfileRemainsRequiredAcrossSleep)
{
    boost.setPerformanceProfile(false);
    boost.expectAnimation();
    test::runFor(100ms);
    EXPECT_EQ(calls, 0);

    boost.setSleeping(true);
    boost.setPerformanceProfile(true);
    boost.expectAnimation();
    boost.compositorFrame();
    test::runFor(100ms);
    EXPECT_EQ(calls, 0);

    boost.setSleeping(false);
    boost.expectAnimation();
    ASSERT_TRUE(waitForHeld());

    boost.setPerformanceProfile(false);
    ASSERT_TRUE(test::runUntil([] { return !held.load(); }));
    EXPECT_EQ(calls, 2);
}

TEST_F(AmdgpuBoostTest, PerformanceProfileCannotOverrideSessionLock)
{
    boost.setPerformanceProfile(false);
    boost.setSessionBlocked(true);
    boost.expectAnimation();
    boost.setPerformanceProfile(true);
    boost.compositorFrame();
    boost.compositorFrame();
    test::runFor(100ms);
    EXPECT_EQ(calls, 0);

    boost.setPerformanceProfile(false);
    boost.setSessionBlocked(false);
    boost.expectAnimation();
    test::runFor(100ms);
    EXPECT_EQ(calls, 0);

    boost.setPerformanceProfile(true);
    boost.expectAnimation();
    ASSERT_TRUE(waitForHeld());
    boost.setSessionBlocked(true);
    ASSERT_TRUE(test::runUntil([] { return !held.load(); }));
    EXPECT_EQ(calls, 2);
}
