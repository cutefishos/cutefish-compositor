// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include <gtest/gtest.h>

#include "backend/drm/amdgpu_boost.h"
#include "base/event_loop.h"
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
        return true;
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
    }
};

} // namespace

TEST_F(AmdgpuBoostTest, SleepRequestsReleaseAndLaterConfirmsIt)
{
    boost.expectAnimation();
    ASSERT_TRUE(waitForHeld());
    boost.setSleeping(true);
    ASSERT_TRUE(test::runUntil([&] { return boost.sleepReleaseConfirmed(); }));
    EXPECT_FALSE(held);
}

TEST_F(AmdgpuBoostTest, SleepReleasesEvenWithARaiseUnderWay)
{
    boost.expectAnimation();
    ASSERT_TRUE(test::runUntil([] { return calls == 1; }));
    boost.setSleeping(true);
    ASSERT_TRUE(test::runUntil([&] { return boost.sleepReleaseConfirmed(); }));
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

TEST(AmdgpuSleepRelease, ABlockedIoctlCannotBlockTheMainLoopOrConfirmRelease)
{
    std::atomic<bool> raising = false;
    std::promise<void> releaseRaise;
    const auto gate = releaseRaise.get_future().share();
    AmdgpuBoost boost([&](bool peak) {
        if (peak) {
            raising = true;
            // A bounded fake stall also prevents a failed assertion hanging
            // the test's worker teardown.
            return gate.wait_for(2s) == std::future_status::ready;
        }
        return true;
    });
    boost.expectAnimation();
    ASSERT_TRUE(test::runUntil([&] { return raising.load(); }));
    const auto before = std::chrono::steady_clock::now();
    boost.setSleeping(true);
    EXPECT_LT(std::chrono::steady_clock::now() - before, 500ms);
    EXPECT_FALSE(boost.sleepReleaseConfirmed());
    bool mainLoopRan = false;
    core::mainLoop()->post([&] { mainLoopRan = true; });
    const bool responsive = test::runUntil([&] { return mainLoopRan; }, 500ms);
    releaseRaise.set_value();
    EXPECT_TRUE(responsive);
    EXPECT_TRUE(test::runUntil([&] { return boost.sleepReleaseConfirmed(); }));
}

TEST(AmdgpuSleepRelease, FailedNoneIsNotConfirmedAndANewSleepRetriesItOnlyOnce)
{
    std::atomic<int> calls = 0;
    std::atomic<bool> acceptRelease = false;
    AmdgpuBoost boost([&](bool peak) {
        ++calls;
        return peak || acceptRelease.load();
    });
    boost.expectAnimation();
    ASSERT_TRUE(test::runUntil([&] { return calls == 1; }));
    boost.setSessionBlocked(true);
    ASSERT_TRUE(test::runUntil([&] { return calls == 2; }));
    // Let the deliberately rejected NONE attempt settle before sleep.
    test::runFor(20ms);
    EXPECT_FALSE(boost.sleepReleaseConfirmed());
    boost.setSleeping(true);
    ASSERT_TRUE(test::runUntil([&] { return calls == 3; }));
    test::runFor(50ms);
    EXPECT_EQ(calls, 3);
    EXPECT_FALSE(boost.sleepReleaseConfirmed());
    boost.setSleeping(true); // Same sleep is not another retry.
    test::runFor(50ms);
    EXPECT_EQ(calls, 3);
    boost.setSleeping(false);
    acceptRelease = true;
    boost.setSleeping(true);
    ASSERT_TRUE(test::runUntil([&] { return boost.sleepReleaseConfirmed(); }));
    EXPECT_EQ(calls, 4);
}

TEST(AmdgpuSleepRelease, PostedCompletionCannotCallDestroyedBoost)
{
    std::atomic<int> calls = 0;
    int notifications = 0;
    base::Subscription connection;
    {
        AmdgpuBoost boost([&](bool) { ++calls; return true; });
        boost.expectAnimation();
        ASSERT_TRUE(test::runUntil([&] { return calls == 1; }));
        connection = boost.sleepReleaseChanged.connect([&] { ++notifications; });
        boost.setSleeping(true);
        // Do not spin the UI loop: worker completion will post to it.
        const auto deadline = std::chrono::steady_clock::now() + 1s;
        while (!boost.sleepReleaseConfirmed() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        EXPECT_TRUE(boost.sleepReleaseConfirmed());
    }
    test::runFor(20ms);
    EXPECT_EQ(notifications, 0);
}
