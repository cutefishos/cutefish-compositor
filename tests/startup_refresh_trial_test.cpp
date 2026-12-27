// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "display/startup_refresh_trial.h"

using namespace cutefish;
using namespace cutefish::display;

namespace {
DisplayConfiguration request(int hz)
{
    DisplayConfiguration result;
    result.base = {"instance", 123, 456};
    result.primary = DisplayId("internal");
    result.displays = {{result.primary, true,
                         {base::Size(1800, 900), hz * 1000, hz * 2000,
                          2000, 1000, 0, std::to_string(hz), hz == 144},
                         *compositor::OutputScale::fromNumerator(180),
                         DisplayRotation::Normal}};
    result.allowModeFallback = hz == 144;
    return result;
}

ConfigurationResult failure(DisplayErrorCode code)
{
    return {false, false, {code, "injected native failure", {}}, std::nullopt};
}
} // namespace

TEST(StartupRefreshTrial, TestsExactLowerAndAuthorizesOnlyOneIdenticalCommit)
{
    bool authority = true;
    const auto high = request(144), low = request(60);
    StartupRefreshTrial trial(high, low, [&] { return authority; });
    int tests = 0;
    const auto result = trial.test(high, [&](const auto &tested) {
        ++tests;
        EXPECT_FALSE(tested.allowModeFallback);
        EXPECT_EQ(tested.base.appliedRevision, high.base.appliedRevision);
        EXPECT_EQ(tested.displays.front().mode, low.displays.front().mode);
        EXPECT_EQ(tested.displays.front().scale, high.displays.front().scale);
        return StartupRefreshTrial::NativeTest {{true, false, {}, std::nullopt}, false};
    });
    ASSERT_EQ(result.decision, StartupRefreshTrial::Decision::Selected);
    ASSERT_TRUE(result.result.selected);
    EXPECT_FALSE(result.result.degraded);
    EXPECT_EQ(tests, 1);
    EXPECT_EQ(high.displays.front().mode.refreshMilliHz, 144000);
    EXPECT_TRUE(trial.authorizesCommit(*result.result.selected));
    EXPECT_TRUE(trial.nativeAuthority()());
    authority = false; // Loss during the consumed native transaction.
    EXPECT_FALSE(trial.nativeAuthority()());
    // A failed commit is not another low trial and does not authorize the
    // original mode as a substitute real commit.
    EXPECT_FALSE(trial.authorizesCommit(*result.result.selected));
    EXPECT_FALSE(trial.authorizesCommit(high));
    EXPECT_FALSE(trial.matchesOriginal(high));
}

TEST(StartupRefreshTrial, OnlyDefinitiveNativeRejectedTestCanReturnToOriginal)
{
    const auto high = request(144), low = request(60);
    for (const bool definitive : {false, true}) {
        StartupRefreshTrial trial(high, low, [] { return true; });
        int tests = 0;
        const auto outcome = trial.test(high, [&](const auto &) {
            ++tests;
            // False models publicly identical TransferUnavailable, not an ioctl reject.
            return StartupRefreshTrial::NativeTest {failure(DisplayErrorCode::TestFailed), definitive};
        });
        EXPECT_EQ(outcome.decision, definitive ? StartupRefreshTrial::Decision::TryOriginal
                                               : StartupRefreshTrial::Decision::Stop);
        EXPECT_EQ(tests, 1);
        EXPECT_FALSE(trial.authorizesCommit(low));
        EXPECT_FALSE(trial.matchesOriginal(high));
    }
    for (const auto code : {DisplayErrorCode::ResourceExhausted, DisplayErrorCode::UnsupportedMode,
                           DisplayErrorCode::StaleConfiguration, DisplayErrorCode::CommitFailed,
                           DisplayErrorCode::RevertFailed, DisplayErrorCode::Unavailable}) {
        StartupRefreshTrial trial(high, low, [] { return true; });
        const auto result = trial.test(high, [&](const auto &) {
            return StartupRefreshTrial::NativeTest {failure(code), true};
        });
        EXPECT_EQ(result.decision, StartupRefreshTrial::Decision::Stop);
        EXPECT_EQ(result.result.error.code, code);
    }
}

TEST(StartupRefreshTrial, LostAuthorityBeforeOrDuringTestStopsEvenDefinitiveReject)
{
    const auto high = request(144), low = request(60);
    for (const bool initiallyValid : {false, true}) {
        bool authority = initiallyValid;
        int tests = 0;
        StartupRefreshTrial trial(high, low, [&] { return authority; });
        const auto result = trial.test(high, [&](const auto &) {
            ++tests;
            authority = false;
            return StartupRefreshTrial::NativeTest {failure(DisplayErrorCode::TestFailed), true};
        });
        EXPECT_EQ(tests, initiallyValid ? 1 : 0);
        EXPECT_EQ(result.decision, StartupRefreshTrial::Decision::Stop);
        EXPECT_EQ(result.result.error.code, DisplayErrorCode::StaleConfiguration);
        EXPECT_FALSE(trial.authorizesCommit(low));
    }
}

TEST(StartupRefreshTrial, ChangedPreferenceOrNativeRouteAfterTestDisallowsCommit)
{
    const auto high = request(144), low = request(60);
    bool authority = true;
    StartupRefreshTrial trial(high, low, [&] { return authority; });
    ASSERT_EQ(trial.test(high, [](const auto &) {
        return StartupRefreshTrial::NativeTest {{true, false, {}, std::nullopt}, false};
    }).decision, StartupRefreshTrial::Decision::Selected);
    authority = false;
    EXPECT_FALSE(trial.authorizesCommit(low));
    authority = true;
    EXPECT_FALSE(trial.authorizesCommit(low));
}

TEST(StartupRefreshTrial, SamePublicTimingWithChangedIdentityOrPolicyIsNotTheRequest)
{
    const auto high = request(144), low = request(60);
    StartupRefreshTrial trial(high, low, [] { return true; });
    auto altered = high;
    ++altered.base.topologyGeneration;
    EXPECT_FALSE(trial.matchesOriginal(altered));
    altered = high;
    altered.allowModeFallback = false; // Ordinary explicit user request.
    EXPECT_FALSE(trial.matchesOriginal(altered));
    ASSERT_EQ(trial.test(high, [](const auto &) {
        return StartupRefreshTrial::NativeTest {{true, false, {}, std::nullopt}, false};
    }).decision, StartupRefreshTrial::Decision::Selected);
    altered = low;
    ++altered.base.appliedRevision;
    EXPECT_FALSE(trial.authorizesCommit(altered));
    EXPECT_FALSE(trial.authorizesCommit(low));
}
