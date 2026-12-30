// SPDX-License-Identifier: BSD-3-Clause
#include <chrono>
#include <gtest/gtest.h>

#include "render/output_scheduler.h"

namespace {
using Scheduler = cutefish::render::OutputScheduler;
using namespace std::chrono_literals;

struct DrawCompletionStatsTest : testing::Test {
    Scheduler::Time now {};
    Scheduler scheduler {100ms, [this] { return now; }};

    void SetUp() override { scheduler.resume(); }

    void draw(Scheduler::Duration elapsed)
    {
        scheduler.request(Scheduler::Reason::Surface);
        ASSERT_TRUE(scheduler.deadline());
        now = *scheduler.deadline();
        const auto frame = scheduler.begin();
        ASSERT_NE(frame, 0u);
        ASSERT_TRUE(scheduler.submitted(frame));
        now += elapsed;
        scheduler.drawn(frame, now);
        ASSERT_TRUE(scheduler.complete(frame));
        ASSERT_FALSE(scheduler.deadline());
    }
};

TEST_F(DrawCompletionStatsTest, NearestRankAndNoSamples)
{
    EXPECT_EQ(scheduler.drawCompletionStats().samples, 0u);
    draw(7ms);
    auto stats = scheduler.drawCompletionStats();
    EXPECT_EQ(stats.samples, 1u);
    EXPECT_EQ(stats.p50, 7ms);
    EXPECT_EQ(stats.p95, 7ms);
    draw(2ms);
    stats = scheduler.drawCompletionStats();
    EXPECT_EQ(stats.samples, 2u);
    EXPECT_EQ(stats.p50, 2ms);
    EXPECT_EQ(stats.p95, 7ms);
    const auto oldStats = scheduler.stats();
    const auto oldBudget = scheduler.drawBudget();
    const auto oldState = scheduler.state();
    EXPECT_EQ(scheduler.drawCompletionStats().p95, 7ms);
    EXPECT_EQ(scheduler.stats().requests, oldStats.requests);
    EXPECT_EQ(scheduler.stats().skips, oldStats.skips);
    EXPECT_EQ(scheduler.drawBudget(), oldBudget);
    EXPECT_EQ(scheduler.state(), oldState);
    EXPECT_FALSE(scheduler.deadline());
}

TEST_F(DrawCompletionStatsTest, OnlyTheLastSixtyMeasuredDurations)
{
    for (int i = 60; i >= 1; --i)
        draw(std::chrono::milliseconds(i));
    auto stats = scheduler.drawCompletionStats();
    EXPECT_EQ(stats.samples, Scheduler::kDrawTimeWindow);
    EXPECT_EQ(stats.p50, 30ms);
    EXPECT_EQ(stats.p95, 57ms);
    draw(0ms);
    stats = scheduler.drawCompletionStats();
    EXPECT_EQ(stats.samples, Scheduler::kDrawTimeWindow);
    EXPECT_EQ(stats.p50, 29ms);
    EXPECT_EQ(stats.p95, 56ms);
}

TEST_F(DrawCompletionStatsTest, UnmeasuredCompletionsSkipsAndResetAreNotSamples)
{
    ASSERT_TRUE(scheduler.deadline());
    now = *scheduler.deadline();
    auto frame = scheduler.begin();
    ASSERT_NE(frame, 0u);
    ASSERT_TRUE(scheduler.submitted(frame));
    scheduler.drawn(frame + 100, now);
    scheduler.drawn(frame, now - 1ns);
    ASSERT_TRUE(scheduler.complete(frame));
    EXPECT_EQ(scheduler.drawCompletionStats().samples, 0u);

    scheduler.request(Scheduler::Reason::Scene);
    ASSERT_TRUE(scheduler.deadline());
    now = *scheduler.deadline();
    frame = scheduler.begin();
    ASSERT_NE(frame, 0u);
    scheduler.skipped(frame);
    EXPECT_EQ(scheduler.drawCompletionStats().samples, 0u);

    draw(1ms);
    EXPECT_EQ(scheduler.drawCompletionStats().samples, 1u);
    scheduler.setPeriod(90ms);
    EXPECT_EQ(scheduler.drawCompletionStats().samples, 0u);
    draw(2ms);
    EXPECT_EQ(scheduler.drawCompletionStats().samples, 1u);
    scheduler.suspend();
    EXPECT_EQ(scheduler.drawCompletionStats().samples, 0u);
    EXPECT_FALSE(scheduler.deadline());
}
TEST_F(DrawCompletionStatsTest, NativePlaneOnlyReceiptAnchorsTimingWithoutTuningGpuBudget)
{
    draw(1ms);
    const auto budget = scheduler.drawBudget();
    const auto samples = scheduler.drawCompletionStats().samples;
    scheduler.request(Scheduler::Reason::Scene);
    ASSERT_TRUE(scheduler.deadline());
    now = *scheduler.deadline();
    const auto frame = scheduler.begin();
    ASSERT_NE(frame, 0u);
    ASSERT_TRUE(scheduler.submitted(frame, false));
    scheduler.drawn(frame, now + 70ms); // Plane-only cannot become a GPU sample.
    now += 300ms; // A late, real KMS slot still updates the native clock.
    ASSERT_TRUE(scheduler.complete(frame, now));
    EXPECT_EQ(scheduler.pendingFrames(), 0u);
    EXPECT_EQ(scheduler.drawCompletionStats().samples, samples);
    EXPECT_EQ(scheduler.drawBudget(), budget);
    EXPECT_FALSE(scheduler.deadline()); // Completion never manufactures demand.
}

TEST_F(DrawCompletionStatsTest, UnmeasuredRealCompletionRetiresWithoutInventingTiming)
{
    const auto frame = scheduler.begin();
    ASSERT_NE(frame, 0u);
    ASSERT_TRUE(scheduler.submitted(frame));
    scheduler.request(Scheduler::Reason::Scene);
    now += 1s;
    ASSERT_TRUE(scheduler.completeUnmeasured(frame));
    EXPECT_EQ(scheduler.pendingFrames(), 0u);
    EXPECT_EQ(scheduler.stats().missed, 0u);
    EXPECT_EQ(scheduler.stats().lateDemand, 0u);
    EXPECT_FALSE(scheduler.completeUnmeasured(frame));
    EXPECT_EQ(scheduler.stats().staleCompletions, 1u);
    ASSERT_TRUE(scheduler.deadline());
    EXPECT_EQ(*scheduler.deadline(), now);
}
} // namespace
