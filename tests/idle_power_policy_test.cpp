// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "display/idle_power_policy.h"

namespace cutefish::display {
namespace {

using namespace std::chrono_literals;
using Action = IdlePowerPolicy::Action;
using Result = IdlePowerPolicy::Result;
const IdlePowerPolicy::Time start {};

TEST(IdlePowerPolicy, TimeoutMustBeExplicitAndBounded)
{
    ASSERT_EQ(IdlePowerPolicy::parseTimeout("0"), 0s);
    ASSERT_EQ(IdlePowerPolicy::parseTimeout("86400"), 86400s);
    for (const auto *invalid : {"", "-1", "0.5", "86401", "10ms", "999999999999999"})
        EXPECT_FALSE(IdlePowerPolicy::parseTimeout(invalid));
    IdlePowerPolicy policy(0s, start);
    policy.setConditions(true, false, start);
    EXPECT_FALSE(policy.deadline());
    EXPECT_EQ(policy.next(start + 12h, true, false), Action::None);
}

TEST(IdlePowerPolicy, ZeroTimeoutRetainsOnlyWakeIntentThroughUnavailableLayout)
{
    IdlePowerPolicy policy(0s, start);
    policy.setConditions(false, false, start);
    policy.activity(start + 1s, true);
    EXPECT_TRUE(policy.wakeRequested());
    EXPECT_FALSE(policy.deadline());
    EXPECT_EQ(policy.next(start + 2s, false, false), Action::None);
    policy.setConditions(true, false, start + 3s);
    ASSERT_EQ(policy.next(start + 3s, false, true), Action::Wake);
    policy.started(Action::Wake);
    policy.finished(Result::Succeeded, start + 3s);
    EXPECT_FALSE(policy.wakeRequested());
    EXPECT_FALSE(policy.deadline());
    EXPECT_EQ(policy.next(start + 12h, true, false), Action::None);
}

TEST(IdlePowerPolicy, EarlierTimerAfterMotionCannotTurnOffTheDisplays)
{
    IdlePowerPolicy policy(10s, start);
    policy.setConditions(true, false, start);
    EXPECT_EQ(policy.deadline(), start + 10s);
    policy.activity(start + 9s, false);
    EXPECT_EQ(policy.next(start + 10s, true, false), Action::None);
    EXPECT_EQ(policy.deadline(), start + 19s);
    EXPECT_EQ(policy.next(start + 19s, true, false), Action::Off);
}

TEST(IdlePowerPolicy, InhibitorsAndInactiveOrSleepingSeatResetTheIdleDeadline)
{
    IdlePowerPolicy policy(10s, start);
    policy.setConditions(true, false, start);
    policy.setConditions(true, true, start + 9s);
    EXPECT_FALSE(policy.deadline());
    EXPECT_EQ(policy.next(start + 20s, true, false), Action::None);
    policy.setConditions(true, false, start + 20s);
    EXPECT_EQ(policy.deadline(), start + 30s);
    policy.setConditions(false, false, start + 29s);
    EXPECT_FALSE(policy.deadline());
    EXPECT_EQ(policy.next(start + 40s, true, false), Action::None);
    policy.setConditions(true, false, start + 40s);
    EXPECT_EQ(policy.deadline(), start + 50s);
}

TEST(IdlePowerPolicy, ABusyOffIsObsoleteAfterNewActivity)
{
    IdlePowerPolicy policy(10s, start);
    policy.setConditions(true, false, start);
    ASSERT_EQ(policy.next(start + 10s, true, false), Action::Off);
    policy.started(Action::Off);
    policy.finished(Result::Busy, start + 10s);
    EXPECT_TRUE(policy.waiting());
    EXPECT_FALSE(policy.deadline());
    policy.activity(start + 11s, false);
    policy.environmentChanged(start + 12s, false); // Prior transaction ended.
    EXPECT_EQ(policy.next(start + 12s, true, false), Action::None);
    EXPECT_EQ(policy.deadline(), start + 21s);
}

TEST(IdlePowerPolicy, BusyWakeSurvivesWithoutSecondInputAndDoesNotPollOnMotion)
{
    IdlePowerPolicy policy(10s, start);
    policy.setConditions(true, false, start);
    policy.activity(start + 1s, true);
    ASSERT_EQ(policy.next(start + 1s, false, true), Action::Wake);
    policy.started(Action::Wake);
    policy.finished(Result::Busy, start + 1s);
    ASSERT_TRUE(policy.wakeRequested());
    EXPECT_TRUE(policy.waiting());
    for (int i = 0; i < 100; ++i) {
        policy.activity(start + 2s, true);
        EXPECT_EQ(policy.next(start + 2s, false, true), Action::None);
    }
    EXPECT_FALSE(policy.deadline());
    policy.environmentChanged(start + 3s, false);
    ASSERT_EQ(policy.next(start + 3s, false, true), Action::Wake);
    policy.started(Action::Wake);
    policy.finished(Result::Succeeded, start + 3s);
    EXPECT_FALSE(policy.wakeRequested());
    EXPECT_EQ(policy.deadline(), start + 13s);
}

TEST(IdlePowerPolicy, UnavailableLayoutCannotConsumePendingWakeOnEmptyTargets)
{
    IdlePowerPolicy policy(10s, start);
    policy.setConditions(true, false, start);
    policy.activity(start + 1s, true);
    ASSERT_EQ(policy.next(start + 1s, false, true), Action::Wake);
    policy.started(Action::Wake);
    policy.finished(Result::Busy, start + 1s);
    policy.setConditions(false, false, start + 2s);
    policy.environmentChanged(start + 2s, true);
    // No active logical targets is not ownership loss during recovery.
    EXPECT_EQ(policy.next(start + 3s, false, false), Action::None);
    EXPECT_TRUE(policy.wakeRequested());
    EXPECT_FALSE(policy.deadline());
    policy.activity(start + 4s, true);
    EXPECT_EQ(policy.next(start + 4s, false, false), Action::None);
    policy.environmentChanged(start + 5s, true); // Failed reconciliation.
    EXPECT_EQ(policy.next(start + 6s, false, false), Action::None);
    EXPECT_TRUE(policy.wakeRequested());
    policy.setConditions(true, false, start + 7s);
    EXPECT_EQ(policy.next(start + 7s, false, true), Action::Wake);
}

TEST(IdlePowerPolicy, OwnershipLostWhileWaitingNeverProducesAnAllDisplayWake)
{
    IdlePowerPolicy policy(10s, start);
    policy.setConditions(true, false, start);
    policy.activity(start + 1s, true);
    policy.started(Action::Wake);
    policy.finished(Result::Busy, start + 1s);
    policy.environmentChanged(start + 2s, true);
    // The user explicitly powered this head off, or it was unplugged.
    EXPECT_EQ(policy.next(start + 2s, false, false), Action::None);
    EXPECT_FALSE(policy.wakeRequested());
    EXPECT_EQ(policy.deadline(), start + 12s);
}

TEST(IdlePowerPolicy, InputDuringOffRequestsWakeAfterCommit)
{
    IdlePowerPolicy policy(10s, start);
    policy.setConditions(true, false, start);
    ASSERT_EQ(policy.next(start + 10s, true, false), Action::Off);
    policy.started(Action::Off);
    policy.activity(start + 11s, true);
    EXPECT_EQ(policy.next(start + 11s, false, true), Action::None); // Non-reentrant.
    policy.finished(Result::Succeeded, start + 11s);
    ASSERT_EQ(policy.next(start + 11s, false, true), Action::Wake);
    policy.started(Action::Wake);
    policy.finished(Result::Succeeded, start + 12s);
    EXPECT_EQ(policy.deadline(), start + 22s);
}

TEST(IdlePowerPolicy, FailedOffIsNotPolledAndANewIdlePeriodCanTryAgain)
{
    IdlePowerPolicy policy(10s, start);
    policy.setConditions(true, false, start);
    ASSERT_EQ(policy.next(start + 10s, true, false), Action::Off);
    policy.started(Action::Off);
    policy.finished(Result::Failed, start + 10s);
    EXPECT_EQ(policy.next(start + 11s, true, false), Action::None);
    EXPECT_EQ(policy.next(start + 1h, true, false), Action::None);
    EXPECT_FALSE(policy.deadline());
    policy.activity(start + 1h, false);
    EXPECT_EQ(policy.deadline(), start + 1h + 10s);
    EXPECT_EQ(policy.next(start + 1h + 10s, true, false), Action::Off);
}

TEST(IdlePowerPolicy, InhibitionDoesNotPreventWakingAndSeatLossDefersIt)
{
    IdlePowerPolicy policy(10s, start);
    policy.setConditions(false, true, start);
    policy.activity(start + 1s, true);
    EXPECT_EQ(policy.next(start + 2s, false, true), Action::None);
    policy.setConditions(true, true, start + 3s);
    ASSERT_EQ(policy.next(start + 3s, false, true), Action::Wake);
    policy.started(Action::Wake);
    policy.finished(Result::Failed, start + 3s);
    EXPECT_TRUE(policy.waiting());
    EXPECT_EQ(policy.next(start + 4s, false, true), Action::None);
    policy.activity(start + 5s, true);
    ASSERT_EQ(policy.next(start + 5s, false, true), Action::Wake);
    policy.started(Action::Wake);
    policy.finished(Result::Succeeded, start + 5s);
    EXPECT_FALSE(policy.deadline()); // Still inhibited.
    policy.setConditions(true, false, start + 6s);
    EXPECT_EQ(policy.deadline(), start + 16s);
}

} // namespace
} // namespace cutefish::display
