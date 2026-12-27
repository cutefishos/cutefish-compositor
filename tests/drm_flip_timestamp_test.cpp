// SPDX-License-Identifier: BSD-3-Clause

#include <gtest/gtest.h>

#include "backend/drm/drm_flip_timestamp.h"

namespace {
using namespace std::chrono_literals;
using cutefish::backend::FlipTimestampStatus;
using cutefish::backend::NativeFlipTime;
using cutefish::backend::classifyNativeFlipTimestamp;
using cutefish::backend::nativeFlipFuturePhaseBound;
using cutefish::backend::nativeFlipSequenceAdvances;

drmModeModeInfo progressive240Hz()
{
    drmModeModeInfo mode {};
    mode.clock = 594000;
    mode.hdisplay = 1920;
    mode.htotal = 2200;
    mode.vdisplay = 1080;
    mode.vtotal = 1125;
    return mode;
}

TEST(DrmFlipTimestamp, BoundedFuturePhasePreservesActualRawStamp)
{
    const auto mode = progressive240Hz();
    ASSERT_EQ(nativeFlipFuturePhaseBound(mode, false), 166667ns);
    ASSERT_EQ(nativeFlipFuturePhaseBound(mode, true), 4166667ns);
    const auto submitted = NativeFlipTime(9s + 999ms);
    const auto receipt = NativeFlipTime(10s + 100us);
    const auto actual = NativeFlipTime(10s + 259us);
    const auto classified = classifyNativeFlipTimestamp(true, 10, 259, submitted, receipt,
                                                        std::nullopt, mode, false);
    EXPECT_EQ(classified.status, FlipTimestampStatus::Future);
    EXPECT_EQ(classified.stamp, actual);

    // Exact upper envelope uses the original receive time even when the
    // raw microsecond stamp and monotonic receipt have different precision.
    const auto boundary = actual - *nativeFlipFuturePhaseBound(mode, false);
    EXPECT_EQ(classifyNativeFlipTimestamp(true, 10, 259, submitted, boundary,
                                         std::nullopt, mode, false).status,
              FlipTimestampStatus::Future);
    EXPECT_EQ(classifyNativeFlipTimestamp(true, 10, 259, submitted, boundary - 1ns,
                                         std::nullopt, mode, false).status,
              FlipTimestampStatus::Invalid);
    EXPECT_EQ(classifyNativeFlipTimestamp(true, 10, 259, submitted, actual,
                                         std::nullopt, mode, false).status,
              FlipTimestampStatus::Reached);
}

TEST(DrmFlipTimestamp, UnknownVariableBlankingUsesNominalPeriodOnlyAsTrustPolicy)
{
    const auto mode = progressive240Hz();
    const auto submitted = NativeFlipTime(9s + 999ms);
    const auto receipt = NativeFlipTime(10s);
    const auto phase = NativeFlipTime(10s + 1ms);
    EXPECT_EQ(classifyNativeFlipTimestamp(true, phase, submitted, receipt,
                                         std::nullopt, mode, false).status,
              FlipTimestampStatus::Invalid);
    const auto classified = classifyNativeFlipTimestamp(true, phase, submitted, receipt,
                                                        std::nullopt, mode, true);
    EXPECT_EQ(classified.status, FlipTimestampStatus::Future);
    EXPECT_EQ(classified.stamp, phase);
    EXPECT_EQ(classifyNativeFlipTimestamp(true, phase, submitted, receipt,
                                         std::nullopt, mode, true, phase - 1ns).status,
              FlipTimestampStatus::Invalid);
    for (const auto future : {receipt + 50ms, receipt + 5s}) {
        const auto invalid = classifyNativeFlipTimestamp(true, future, submitted, receipt,
                                                         std::nullopt, mode, true);
        EXPECT_EQ(invalid.status, FlipTimestampStatus::Invalid);
        EXPECT_FALSE(invalid.stamp);
    }
}

TEST(DrmFlipTimestamp, ValidatesClockPrecisionSubmitFloorAndAdvancingStamp)
{
    const auto mode = progressive240Hz();
    const auto submitted = NativeFlipTime(10s + 999ns);
    const auto receipt = NativeFlipTime(10s + 500us);
    // UAPI truncates to whole microseconds. A flip at the floor of the actual
    // submit start remains valid; a full microsecond before it does not.
    const auto floor = classifyNativeFlipTimestamp(true, 10, 0, submitted, receipt,
                                                   std::nullopt, mode, false);
    EXPECT_EQ(floor.status, FlipTimestampStatus::Reached);
    EXPECT_EQ(floor.stamp, NativeFlipTime(10s));
    for (const auto invalid : {
             classifyNativeFlipTimestamp(false, 10, 0, submitted, receipt, std::nullopt, mode, false),
             classifyNativeFlipTimestamp(true, 9, 999999, submitted, receipt, std::nullopt, mode, false),
             classifyNativeFlipTimestamp(true, 9, 1000000, submitted, receipt, std::nullopt, mode, false),
             classifyNativeFlipTimestamp(true, 10, 0, std::nullopt, receipt, std::nullopt, mode, false),
             classifyNativeFlipTimestamp(true, 10, 0, submitted, std::nullopt, std::nullopt, mode, false),
             classifyNativeFlipTimestamp(true, 10, 0, submitted, submitted - 1ns, std::nullopt, mode, false),
             classifyNativeFlipTimestamp(true, 10, 0, submitted, receipt, NativeFlipTime(10s), mode, false),
             classifyNativeFlipTimestamp(true, NativeFlipTime(10s + 1ns), submitted, receipt,
                                          std::nullopt, mode, false),
             classifyNativeFlipTimestamp(true, UINT32_MAX, 999999, submitted, receipt,
                                          std::nullopt, mode, true),
         }) {
        EXPECT_EQ(invalid.status, FlipTimestampStatus::Invalid);
        EXPECT_FALSE(invalid.stamp);
    }
}

TEST(DrmFlipTimestamp, NoFutureTrustWithoutSupportedModeTiming)
{
    auto mode = progressive240Hz();
    const auto submitted = NativeFlipTime(9s + 999ms);
    const auto receipt = NativeFlipTime(10s);
    for (const auto flags : {DRM_MODE_FLAG_INTERLACE, DRM_MODE_FLAG_DBLSCAN}) {
        mode.flags = flags;
        EXPECT_FALSE(nativeFlipFuturePhaseBound(mode, false));
        EXPECT_FALSE(nativeFlipFuturePhaseBound(mode, true));
        EXPECT_EQ(classifyNativeFlipTimestamp(true, 10, 1, submitted, receipt,
                                             std::nullopt, mode, false).status,
                  FlipTimestampStatus::Invalid);
        // Already reached timestamps do not acquire new geometry requirements.
        EXPECT_EQ(classifyNativeFlipTimestamp(true, 10, 0, submitted, receipt,
                                             std::nullopt, mode, false).status,
                  FlipTimestampStatus::Reached);
    }
    mode.flags = 0;
    mode.vscan = 2;
    EXPECT_FALSE(nativeFlipFuturePhaseBound(mode, true));
    mode.vscan = 0;
    mode.clock = 0;
    EXPECT_FALSE(nativeFlipFuturePhaseBound(mode, false));
    mode.clock = 594000;
    mode.vtotal = mode.vdisplay;
    EXPECT_FALSE(nativeFlipFuturePhaseBound(mode, true));
}

TEST(DrmFlipTimestamp, SequenceRequiresAdvancingCounterAndPermitsRealWrap)
{
    EXPECT_FALSE(nativeFlipSequenceAdvances(0, std::nullopt));
    EXPECT_TRUE(nativeFlipSequenceAdvances(1, std::nullopt));
    EXPECT_TRUE(nativeFlipSequenceAdvances(0, UINT32_MAX));
    EXPECT_TRUE(nativeFlipSequenceAdvances(1, 0));
    EXPECT_FALSE(nativeFlipSequenceAdvances(0, 0));
    EXPECT_FALSE(nativeFlipSequenceAdvances(5, 5));
    EXPECT_FALSE(nativeFlipSequenceAdvances(4, 5));
    EXPECT_FALSE(nativeFlipSequenceAdvances(0x80000001u, 1));
}
} // namespace
