// SPDX-License-Identifier: BSD-3-Clause

#include <chrono>

#include <gtest/gtest.h>

#include "compositor/scene_sample_time.h"
#include "render/output_scheduler.h"

namespace {
using Scheduler = cutefish::render::OutputScheduler;
using Reason = Scheduler::Reason;
using State = Scheduler::State;
using Timing = Scheduler::TimingMode;
using namespace std::chrono_literals;

struct AdaptiveSchedulerTest : testing::Test {
    Scheduler::Time now {};
    Scheduler scheduler {10ms, [this] { return now; }};

    uint64_t beginDue()
    {
        if (!scheduler.deadline()) {
            ADD_FAILURE() << "no pending deadline";
            return 0;
        }
        now = *scheduler.deadline();
        const auto frame = scheduler.begin();
        EXPECT_NE(frame, 0u);
        return frame;
    }

    void enterAdaptive()
    {
        scheduler.setMaxPendingFrames(2);
        scheduler.resume();
        const auto frame = beginDue();
        ASSERT_NE(frame, 0u);
        ASSERT_TRUE(scheduler.canChangeTimingHint(frame, true));
        ASSERT_TRUE(scheduler.acceptTimingHint(frame, true));
        EXPECT_EQ(scheduler.frameTiming(frame), Timing::Adaptive);
        ASSERT_TRUE(scheduler.submitted(frame));
        now += 10ms;
        ASSERT_TRUE(scheduler.complete(frame, now));
        EXPECT_EQ(scheduler.timingMode(), Timing::Adaptive);
        EXPECT_FALSE(scheduler.deadline());
    }
};

TEST_F(AdaptiveSchedulerTest, OnlyCurrentRenderedTokenWithoutOlderSubmissionsMayChangeHint)
{
    scheduler.setMaxPendingFrames(2);
    scheduler.resume();
    EXPECT_FALSE(scheduler.canChangeTimingHint(1, true));
    const auto first = beginDue();
    EXPECT_FALSE(scheduler.acceptTimingHint(first + 1, true));
    EXPECT_FALSE(scheduler.acceptTimingHint(first, false));
    ASSERT_TRUE(scheduler.submitted(first));
    scheduler.request(Reason::Surface);
    const auto second = beginDue();
    ASSERT_NE(second, 0u);
    EXPECT_FALSE(scheduler.canChangeTimingHint(second, true));
    EXPECT_FALSE(scheduler.acceptTimingHint(second, true));
    EXPECT_EQ(scheduler.timingMode(), Timing::Fixed);
    ASSERT_TRUE(scheduler.submitted(second));
    now += 10ms;
    ASSERT_TRUE(scheduler.complete(first, now));
    now += 10ms;
    ASSERT_TRUE(scheduler.complete(second, now));
    scheduler.request(Reason::Surface);
    const auto next = beginDue();
    ASSERT_TRUE(scheduler.canChangeTimingHint(next, true));
    ASSERT_TRUE(scheduler.acceptTimingHint(next, true));
    EXPECT_FALSE(scheduler.acceptTimingHint(next, false));
}

TEST_F(AdaptiveSchedulerTest, IrregularActualCompletionsAreNotMissedFixedSlots)
{
    enterAdaptive();
    auto lastBegan = Scheduler::Time {};
    for (const auto delay : {10ms, 27ms, 14ms, 150ms, 31ms, 12ms}) {
        scheduler.request(Reason::Surface);
        ASSERT_TRUE(scheduler.deadline());
        const auto frame = beginDue();
        EXPECT_EQ(scheduler.frameTime(), now);
        EXPECT_EQ(scheduler.sampleTime(), now);
        EXPECT_GE(now - lastBegan, 10ms);
        lastBegan = now;
        ASSERT_EQ(scheduler.frameTiming(frame), Timing::Adaptive);
        ASSERT_TRUE(scheduler.submitted(frame));
        scheduler.request(Reason::Surface);
        EXPECT_EQ(scheduler.pendingFrames(), 1u);
        EXPECT_FALSE(scheduler.deadline());
        EXPECT_EQ(scheduler.begin(), 0u);
        now += delay;
        ASSERT_TRUE(scheduler.complete(frame, now));
        EXPECT_EQ(scheduler.stats().missed, 0u);
        EXPECT_EQ(scheduler.stats().lateDemand, 0u);
        EXPECT_EQ(scheduler.deadline(), now);
    }
    const auto frame = beginDue();
    scheduler.skipped(frame);
    EXPECT_FALSE(scheduler.deadline());
    now += 10s;
    EXPECT_EQ(scheduler.begin(), 0u);
}

TEST_F(AdaptiveSchedulerTest, CallbackOnlyAttemptsUseStrictSoftwareCadenceAndNeverAnchorVblank)
{
    enterAdaptive();
    for (int i = 0; i < 100; ++i) {
        scheduler.request(Reason::Surface);
        const auto frame = beginDue();
        const auto start = now;
        scheduler.skipped(frame);
        EXPECT_EQ(scheduler.pendingFrames(), 0u);
        EXPECT_FALSE(scheduler.deadline());
        scheduler.request(Reason::Surface);
        ASSERT_EQ(scheduler.deadline(), start + 10ms);
        now = *scheduler.deadline() - 1us;
        EXPECT_EQ(scheduler.begin(), 0u); // No early fixed-grid slack.
    }
    const auto frame = beginDue();
    ASSERT_TRUE(scheduler.submitted(frame));
    now += 75ms;
    ASSERT_TRUE(scheduler.complete(frame, now));
    EXPECT_EQ(scheduler.stats().missed, 0u);
    EXPECT_EQ(scheduler.stats().timingRecoveries, 0u);
}

TEST_F(AdaptiveSchedulerTest, EmptyPeerWakeDoesNotChargeAnAdaptiveImageInterval)
{
    enterAdaptive();
    scheduler.request(Reason::Surface);
    const auto firstImage = beginDue();
    ASSERT_TRUE(scheduler.submitted(firstImage));
    now += 7ms;
    ASSERT_TRUE(scheduler.complete(firstImage, now));

    // A client on the other display broadcasts work while our display has
    // nothing new. It cannot bypass the last actual image's cadence.
    scheduler.request(Reason::Surface);
    ASSERT_EQ(scheduler.deadline(), now + 3ms);
    const auto peerWake = beginDue();
    scheduler.skipped(peerWake, Scheduler::SkipKind::NoWork);
    EXPECT_FALSE(scheduler.deadline());
    EXPECT_EQ(scheduler.pendingFrames(), 0u);

    // Our own client commits 1ms later. An empty selection was not a
    // presentation or callback, so start immediately instead of 9ms later.
    now += 1ms;
    scheduler.request(Reason::Surface);
    ASSERT_EQ(scheduler.deadline(), now);
    const auto localImage = beginDue();
    ASSERT_TRUE(scheduler.submitted(localImage));
    now += 10ms;
    ASSERT_TRUE(scheduler.complete(localImage, now));

    // Callback work still consumes an interval, as does an empty selection
    // that itself requested work: neither may create a zero-delay spin.
    scheduler.request(Reason::Surface);
    scheduler.skipped(beginDue());
    scheduler.request(Reason::Surface);
    ASSERT_EQ(scheduler.deadline(), now + 10ms);
    const auto reentrantWake = beginDue();
    scheduler.request(Reason::Scene);
    scheduler.skipped(reentrantWake, Scheduler::SkipKind::NoWork);
    ASSERT_EQ(scheduler.deadline(), now + 10ms);
    scheduler.skipped(beginDue(), Scheduler::SkipKind::NoWork);
    EXPECT_FALSE(scheduler.deadline());
    EXPECT_EQ(scheduler.stats().missed, 0u);
    EXPECT_EQ(scheduler.stats().timingRecoveries, 0u);
}

TEST_F(AdaptiveSchedulerTest, DecorationCapRearmsAndCriticalWorkBypassesOnlyDecoration)
{
    enterAdaptive();
    scheduler.setFrameIntervalCap(30ms);
    scheduler.request(Reason::Scene);
    ASSERT_EQ(scheduler.deadline(), Scheduler::Time {} + 30ms);
    scheduler.setFrameIntervalCap(20ms);
    ASSERT_EQ(scheduler.deadline(), Scheduler::Time {} + 20ms);
    scheduler.setFrameIntervalCap(0ns);
    ASSERT_EQ(scheduler.deadline(), Scheduler::Time {} + 10ms);
    scheduler.setFrameIntervalCap(1s);
    ASSERT_EQ(scheduler.deadline(), Scheduler::Time {} + 1s);
    scheduler.request(Reason::Scene, false, true);
    ASSERT_EQ(scheduler.deadline(), Scheduler::Time {} + 10ms);
    const auto frame = beginDue();
    scheduler.request(Reason::Decoration);
    ASSERT_TRUE(scheduler.submitted(frame));
    scheduler.request(Reason::Surface);
    now += 5ms;
    EXPECT_FALSE(scheduler.deadline());
    EXPECT_EQ(scheduler.begin(), 0u);
    ASSERT_TRUE(scheduler.complete(frame, now));
    ASSERT_EQ(scheduler.deadline(), Scheduler::Time {} + 20ms);
}

TEST_F(AdaptiveSchedulerTest, FailedRenderWithoutAcceptedHintRetainsDemandAndBackoff)
{
    enterAdaptive();
    scheduler.setFrameIntervalCap(1s);
    scheduler.request(Reason::Surface);
    const auto frame = beginDue();
    ASSERT_TRUE(scheduler.canChangeTimingHint(frame, false));
    // Real ioctl was rejected; there is no acceptance.
    scheduler.failed(frame);
    EXPECT_EQ(scheduler.timingMode(), Timing::Adaptive);
    EXPECT_EQ(scheduler.stats().timingRecoveries, 0u);
    EXPECT_EQ(scheduler.deadline(), now + 50ms);
    const auto retry = beginDue();
    EXPECT_GT(retry, frame);
    scheduler.skipped(retry);
    EXPECT_FALSE(scheduler.deadline());
}

TEST_F(AdaptiveSchedulerTest, AcceptedExitReanchorsOnlyOnActualFixedFlip)
{
    enterAdaptive();
    scheduler.request(Reason::Surface);
    const auto transition = beginDue();
    ASSERT_TRUE(scheduler.canChangeTimingHint(transition, false));
    ASSERT_TRUE(scheduler.acceptTimingHint(transition, false));
    EXPECT_EQ(scheduler.frameTiming(transition), Timing::FixedReanchor);
    scheduler.request(Reason::Surface); // Reentrant demand survives rebase.
    ASSERT_TRUE(scheduler.submitted(transition));
    EXPECT_FALSE(scheduler.deadline());
    now += 26ms;
    ASSERT_TRUE(scheduler.complete(transition, now));
    EXPECT_EQ(scheduler.timingMode(), Timing::Fixed);
    EXPECT_EQ(scheduler.stats().missed, 0u);
    EXPECT_FALSE(scheduler.frameTiming(transition));
    const auto fixedFrame = beginDue();
    EXPECT_EQ(scheduler.frameTiming(fixedFrame), Timing::Fixed);
    ASSERT_TRUE(scheduler.submitted(fixedFrame));
    scheduler.request(Reason::Surface);
    EXPECT_TRUE(scheduler.deadline()); // Restored configured depth of two.
}

TEST_F(AdaptiveSchedulerTest, InvalidOrLostTimingRequiresRecoveryAndRetainsDemand)
{
    for (int kind = 0; kind < 4; ++kind) {
        Scheduler::Time clock {};
        Scheduler value {10ms, [&] { return clock; }};
        value.resume();
        const auto first = value.begin();
        ASSERT_TRUE(value.acceptTimingHint(first, true));
        ASSERT_TRUE(value.submitted(first));
        clock += 10ms;
        ASSERT_TRUE(value.complete(first, clock));
        value.request(Reason::Surface);
        clock = *value.deadline();
        const auto frame = value.begin();
        ASSERT_TRUE(value.submitted(frame));
        value.request(Reason::Scene);
        EXPECT_FALSE(value.complete(frame + 1, clock)); // Stale/wrong token.
        EXPECT_EQ(value.timingMode(), Timing::Adaptive);
        EXPECT_EQ(value.pendingFrames(), 1u);
        clock += 12ms;
        std::optional<Scheduler::Time> timestamp;
        if (kind == 1)
            timestamp = clock + 1ns;
        if (kind == 2)
            timestamp = Scheduler::Time {} + 9ms;
        if (kind == 3)
            timestamp = Scheduler::Time {} + 10ms; // Duplicate previous actual stamp.
        EXPECT_FALSE(value.complete(frame, timestamp));
        EXPECT_EQ(value.timingMode(), Timing::RecoveryRequired);
        EXPECT_EQ(value.stats().timingRecoveries, 1u);
        EXPECT_EQ(value.pendingFrames(), 0u);
        EXPECT_FALSE(value.deadline());
        value.request(Reason::Surface);
        EXPECT_FALSE(value.deadline());
        EXPECT_EQ(value.begin(), 0u);
        ASSERT_TRUE(value.establishFixedTiming());
        ASSERT_EQ(value.deadline(), clock);
        const auto anchor = value.begin();
        ASSERT_NE(anchor, 0u);
        EXPECT_EQ(value.frameTiming(anchor), Timing::FixedReanchor);
        ASSERT_TRUE(value.submitted(anchor));
        clock += 10ms;
        ASSERT_TRUE(value.complete(anchor, clock));
        EXPECT_EQ(value.timingMode(), Timing::Fixed);
        EXPECT_FALSE(value.deadline());
    }
}

TEST_F(AdaptiveSchedulerTest, AFailedReanchorDoesNotInventAFixedGridAndForcesRetryDemand)
{
    enterAdaptive();
    scheduler.request(Reason::Surface);
    const auto transition = beginDue();
    ASSERT_TRUE(scheduler.acceptTimingHint(transition, false));
    ASSERT_TRUE(scheduler.submitted(transition));
    now += 1s;
    EXPECT_FALSE(scheduler.complete(transition)); // Flip timeout.
    EXPECT_EQ(scheduler.timingMode(), Timing::RecoveryRequired);
    EXPECT_FALSE(scheduler.deadline());
    ASSERT_TRUE(scheduler.establishFixedTiming());
    EXPECT_EQ(scheduler.deadline(), now); // No client follow-up needed.
}

TEST_F(AdaptiveSchedulerTest, PeriodChangePreservesOlderTokenButCannotUseItAsAnAnchor)
{
    enterAdaptive();
    scheduler.request(Reason::Surface);
    const auto frame = beginDue();
    ASSERT_TRUE(scheduler.submitted(frame));
    scheduler.setPeriod(20ms);
    EXPECT_EQ(scheduler.timingMode(), Timing::RecoveryRequired);
    EXPECT_EQ(scheduler.pendingFrames(), 1u);
    EXPECT_FALSE(scheduler.establishFixedTiming());
    now += 30ms;
    EXPECT_FALSE(scheduler.complete(frame, now));
    ASSERT_TRUE(scheduler.establishFixedTiming());
    EXPECT_EQ(scheduler.deadline(), now);
}

TEST_F(AdaptiveSchedulerTest, SuspendInvalidatesAdaptiveHintAndRejectsOldTokens)
{
    enterAdaptive();
    scheduler.request(Reason::Surface);
    const auto frame = beginDue();
    ASSERT_TRUE(scheduler.submitted(frame));
    scheduler.suspend();
    EXPECT_EQ(scheduler.timingMode(), Timing::RecoveryRequired);
    EXPECT_FALSE(scheduler.complete(frame, now));
    now += 2s;
    scheduler.resume();
    EXPECT_EQ(scheduler.state(), State::Suspended);
    ASSERT_TRUE(scheduler.establishFixedTiming());
    scheduler.resume();
    ASSERT_EQ(scheduler.deadline(), now);
    const auto reanchor = beginDue();
    EXPECT_GT(reanchor, frame);
    ASSERT_TRUE(scheduler.submitted(reanchor));
    now += 10ms;
    ASSERT_TRUE(scheduler.complete(reanchor, now));
    EXPECT_EQ(scheduler.timingMode(), Timing::Fixed);
}

TEST_F(AdaptiveSchedulerTest, AcceptedTransitionCannotBeSilentlySkippedOrFailed)
{
    for (bool skip : {true, false}) {
        Scheduler::Time clock {};
        Scheduler value {10ms, [&] { return clock; }};
        value.resume();
        const auto frame = value.begin();
        ASSERT_TRUE(value.acceptTimingHint(frame, true));
        if (skip)
            value.skipped(frame);
        else
            value.failed(frame);
        EXPECT_EQ(value.timingMode(), Timing::RecoveryRequired);
        EXPECT_FALSE(value.deadline());
        ASSERT_TRUE(value.establishFixedTiming());
        ASSERT_EQ(value.deadline(), clock);
    }
}

// Both outputs live in the same monotonic clock domain but own independent
// frame identifiers, periods, demand, timing proofs and scheduling state.
struct MixedRefreshSchedulers : testing::Test {
    static constexpr auto fastPeriod = 4166667ns; // 240 Hz
    static constexpr auto slowPeriod = 16666667ns; // 60 Hz
    Scheduler::Time now {1s};
    Scheduler fast {fastPeriod, [this] { return now; }};
    Scheduler slow {slowPeriod, [this] { return now; }};

    void startBoth()
    {
        fast.resume();
        slow.resume();
        const auto fastFrame = fast.begin();
        const auto slowFrame = slow.begin();
        ASSERT_NE(fastFrame, 0u);
        ASSERT_NE(slowFrame, 0u);
        ASSERT_EQ(fastFrame, slowFrame); // IDs are local, not a global frame counter.
        ASSERT_TRUE(fast.acceptTimingHint(fastFrame, true));
        ASSERT_TRUE(fast.submitted(fastFrame));
        ASSERT_TRUE(slow.submitted(slowFrame));
        now += fastPeriod;
        ASSERT_TRUE(fast.complete(fastFrame, now));
        now += slowPeriod - fastPeriod;
        ASSERT_TRUE(slow.complete(slowFrame, now));
        ASSERT_EQ(fast.timingMode(), Timing::Adaptive);
        ASSERT_EQ(slow.timingMode(), Timing::Fixed);
        ASSERT_FALSE(fast.deadline());
        ASSERT_FALSE(slow.deadline());
    }
};

TEST_F(MixedRefreshSchedulers, InterleavedFixedAndAdaptiveSamplesCannotRewindSharedScene)
{
    ASSERT_NO_FATAL_FAILURE(startBoth());
    slow.request(Reason::Scene);
    ASSERT_TRUE(slow.deadline());
    // Dispatch the slow output slightly after its scheduled draw point, on
    // the same iteration after a fast adaptive output starts immediately.
    now = *slow.deadline() + 1ms;
    fast.request(Reason::Surface);
    ASSERT_EQ(fast.deadline(), now);
    const auto variable = fast.begin();
    ASSERT_NE(variable, 0u);
    ASSERT_TRUE(fast.submitted(variable));
    const auto variableSample = fast.sampleTime();
    const auto fixed = slow.begin();
    ASSERT_NE(fixed, 0u);
    const auto fixedSample = slow.sampleTime();
    ASSERT_LT(fixedSample, variableSample); // Actual pre-fix backwards scene step.
    ASSERT_TRUE(slow.submitted(fixed));

    const auto ms = [](Scheduler::Time sample) {
        return std::chrono::duration<double, std::milli>(sample.time_since_epoch()).count();
    };
    cutefish::compositor::SceneSampleTime sceneTime;
    EXPECT_EQ(sceneTime.sample(ms(variableSample)), ms(variableSample));
    EXPECT_EQ(sceneTime.sample(ms(fixedSample)), ms(variableSample));
    EXPECT_EQ(sceneTime.sample(-1), -1); // unclocked draw is not an animation sample
    EXPECT_EQ(sceneTime.sample(ms(fixedSample)), ms(variableSample));
    EXPECT_EQ(fast.sampleTime(), variableSample); // no scheduler metadata was changed
    EXPECT_EQ(slow.sampleTime(), fixedSample);

    const auto fixedPresentation = slow.frameTime() + slow.period();
    now = fixedPresentation;
    ASSERT_TRUE(fast.complete(variable, variableSample + fastPeriod));
    ASSERT_TRUE(slow.complete(fixed, fixedPresentation));
    EXPECT_FALSE(fast.deadline());
    EXPECT_FALSE(slow.deadline());
    EXPECT_EQ(fast.timingMode(), Timing::Adaptive);
    EXPECT_EQ(slow.timingMode(), Timing::Fixed);
    EXPECT_EQ(sceneTime.sample(ms(now)), ms(now)); // future shared animation proceeds
}

} // namespace
