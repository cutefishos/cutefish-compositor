// SPDX-License-Identifier: BSD-3-Clause

#include <chrono>
#include <limits>

#include <gtest/gtest.h>

#include "render/frame_rate_cap.h"
#include "render/output_scheduler.h"

namespace {
using Scheduler = cutefish::render::OutputScheduler;
using Reason = Scheduler::Reason;
using State = Scheduler::State;
using namespace std::chrono_literals;

struct Cadence {
    Scheduler::Time now {};
    Scheduler scheduler;
    explicit Cadence(Scheduler::Duration period) : scheduler(period, [this] { return now; }) {}

    void beginAndPresent()
    {
        ASSERT_TRUE(scheduler.deadline());
        now = *scheduler.deadline();
        const auto frame = scheduler.begin();
        ASSERT_NE(frame, 0u);
        ASSERT_TRUE(scheduler.submitted(frame));
        now = scheduler.frameTime() + scheduler.period();
        ASSERT_TRUE(scheduler.complete(frame, now));
    }
};

TEST(FrameRateCap, BoundsAreCheckedBeforePeriodConversion)
{
    using cutefish::render::validFrameRateCap;
    EXPECT_TRUE(validFrameRateCap(0));
    EXPECT_TRUE(validFrameRateCap(1));
    EXPECT_TRUE(validFrameRateCap(59.94));
    EXPECT_TRUE(validFrameRateCap(1000));
    for (const auto hz : {-1., 0.000001, 1000.1, std::numeric_limits<double>::infinity(),
                          std::numeric_limits<double>::quiet_NaN()})
        EXPECT_FALSE(validFrameRateCap(hz));
}

TEST(FrameRateCap, SixtyOn144UsesBothTwoAndThreeRefreshSlotsWithoutDrift)
{
    constexpr auto period = 6944444ns;
    constexpr auto cap = 16666667ns;
    Cadence run(period);
    auto &scheduler = run.scheduler;
    scheduler.setFrameIntervalCap(cap);
    scheduler.resume();
    run.beginAndPresent();
    const auto origin = scheduler.frameTime();
    bool two = false, three = false;
    for (int i = 1; i <= 300; ++i) {
        const auto previous = scheduler.frameTime();
        scheduler.request(Reason::Scene);
        run.beginAndPresent();
        const auto gap = scheduler.frameTime() - previous;
        EXPECT_TRUE(gap == period * 2 || gap == period * 3);
        two |= gap == period * 2;
        three |= gap == period * 3;
        EXPECT_LE(std::chrono::abs((scheduler.frameTime() - origin) - i * cap), period / 2);
    }
    EXPECT_TRUE(two && three);
    EXPECT_FALSE(scheduler.deadline());
}

TEST(FrameRateCap, ThirtyOnSixtyAndLivePolicyChangesReplaceExistingDeadlines)
{
    constexpr auto period = 16666667ns;
    Cadence run(period);
    auto &scheduler = run.scheduler;
    scheduler.setFrameIntervalCap(33333333ns);
    scheduler.resume();
    run.beginAndPresent();
    for (int i = 0; i < 30; ++i) {
        const auto last = scheduler.frameTime();
        scheduler.request(Reason::Decoration);
        run.beginAndPresent();
        EXPECT_EQ(scheduler.frameTime() - last, 2 * period);
    }
    scheduler.request(Reason::Scene);
    const auto slow = scheduler.deadline();
    scheduler.setFrameIntervalCap(period);
    EXPECT_LT(scheduler.deadline(), slow);
    const auto native = scheduler.deadline();
    scheduler.setFrameIntervalCap(1s);
    EXPECT_GT(scheduler.deadline(), slow);
    scheduler.setFrameIntervalCap(0ns);
    EXPECT_EQ(scheduler.deadline(), native);
    run.beginAndPresent();
    scheduler.setFrameIntervalCap(33333333ns);
    EXPECT_FALSE(scheduler.deadline()); // Changing policy does not wake an idle output.
}

TEST(FrameRateCap, ClientInputAndForcedDemandUpgradeAnAlreadyCappedFrame)
{
    for (const auto &[reason, critical] :
         {std::pair {Reason::Surface, false}, {Reason::Scene, true}, {Reason::Resume, false}}) {
        Cadence run(10ms);
        auto &scheduler = run.scheduler;
        scheduler.setFrameIntervalCap(1s);
        scheduler.resume();
        run.beginAndPresent();
        scheduler.request(Reason::Scene);
        ASSERT_TRUE(scheduler.deadline());
        const auto slow = *scheduler.deadline();
        scheduler.request(reason, false, critical);
        ASSERT_TRUE(scheduler.deadline());
        EXPECT_LT(*scheduler.deadline(), slow);
        scheduler.request(Reason::Decoration); // An unrelated coalesced request cannot undo it.
        run.beginAndPresent();
        EXPECT_EQ(scheduler.frameTime(), Scheduler::Time {} + 10ms);
        scheduler.request(Reason::Scene);
        run.beginAndPresent();
        EXPECT_EQ(scheduler.frameTime(), Scheduler::Time {} + 1010ms);
    }
}

TEST(FrameRateCap, NoVblankSkippedFramesLateWakeAndReentrantWork)
{
    Cadence run(10ms);
    auto &scheduler = run.scheduler;
    scheduler.setFrameIntervalCap(50ms);
    scheduler.resume();
    scheduler.skipped(scheduler.begin());
    scheduler.request(Reason::Decoration);
    EXPECT_EQ(*scheduler.deadline(), run.now + 50ms);
    run.now += 2s;
    const auto frame = scheduler.begin();
    ASSERT_NE(frame, 0u);
    scheduler.request(Reason::Scene);
    scheduler.skipped(frame);
    EXPECT_EQ(*scheduler.deadline(), run.now + 50ms); // No catch-up burst.
    scheduler.request(Reason::Surface);
    EXPECT_EQ(*scheduler.deadline(), run.now + 10ms);
    run.now = *scheduler.deadline();
    scheduler.failed(scheduler.begin());
    EXPECT_EQ(scheduler.stats().failures, 1u);
    EXPECT_EQ(*scheduler.deadline(), run.now + 50ms);
}

TEST(FrameRateCap, FailureRetainsCriticalPriorityButDoesNotBypassBackoff)
{
    Cadence run(10ms);
    auto &scheduler = run.scheduler;
    scheduler.setFrameIntervalCap(1s);
    scheduler.resume();
    const auto frame = scheduler.begin();
    ASSERT_NE(frame, 0u);
    scheduler.request(Reason::Scene);
    scheduler.failed(frame);
    EXPECT_EQ(*scheduler.deadline(), run.now + 50ms);
    run.now = *scheduler.deadline();
    scheduler.skipped(scheduler.begin());
    EXPECT_FALSE(scheduler.deadline());
}

TEST(FrameRateCap, PriorityCannotBypassPendingLimitOrLostRefresh)
{
    Cadence run(10ms);
    auto &scheduler = run.scheduler;
    scheduler.setFrameIntervalCap(1s);
    scheduler.resume();
    const auto first = scheduler.begin();
    ASSERT_NE(first, 0u);
    ASSERT_TRUE(scheduler.submitted(first));
    scheduler.request(Reason::Decoration);
    scheduler.request(Reason::Surface);
    EXPECT_EQ(scheduler.state(), State::FlipPending);
    EXPECT_FALSE(scheduler.deadline());
    run.now += 10ms;
    ASSERT_TRUE(scheduler.complete(first, run.now));
    ASSERT_TRUE(scheduler.deadline());
    EXPECT_LT(*scheduler.deadline(), run.now + 10ms);
    scheduler.suspend();
    scheduler.setFrameIntervalCap(2s);
    run.now += 5s;
    scheduler.resume();
    EXPECT_EQ(*scheduler.deadline(), run.now);
}

} // namespace
