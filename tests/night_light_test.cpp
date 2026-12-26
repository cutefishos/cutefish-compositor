// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include <vector>

#include <filesystem>
#include <limits>
#include <unistd.h>

#include "display/color_pipeline.h"
#include "display/night_light.h"

using namespace cutefish;
using namespace std::chrono_literals;

namespace {

class NightLightTest : public ::testing::Test
{
protected:
    NightLightTest()
        : m_nightLight(
                  [this](const render::ColorTransform &transform) {
                      m_applied.push_back(transform);
                  },
                  [this] {
                      return m_now;
                  })
    {
    }

    void advance(std::chrono::milliseconds by)
    {
        m_now += by;
        m_nightLight.stepForTesting();
    }

    std::chrono::steady_clock::time_point m_now {};
    std::vector<render::ColorTransform> m_applied;
    display::NightLight m_nightLight;
};

} // namespace

// Red unchanged, blue to 1 - t, green to 1 - t / 2.
TEST(NightLightScales, BlueGoesFirstAndGreenHalfAsFast)
{
    EXPECT_TRUE(display::NightLight::transformFor(0).isIdentity());
    const auto half = display::NightLight::transformFor(0.5);
    EXPECT_FLOAT_EQ(half.red(), 1.0f);
    EXPECT_FLOAT_EQ(half.green(), 0.75f);
    EXPECT_FLOAT_EQ(half.blue(), 0.5f);
    const auto full = display::NightLight::transformFor(1);
    EXPECT_FLOAT_EQ(full.green(), 0.5f);
    EXPECT_FLOAT_EQ(full.blue(), 0.0f);
}

TEST_F(NightLightTest, WithoutADurationTheTintAppliesAtOnce)
{
    m_nightLight.animateTo(0.5, 0ms);

    EXPECT_FALSE(m_nightLight.isAnimating());
    EXPECT_DOUBLE_EQ(m_nightLight.strength(), 0.5);
    ASSERT_EQ(m_applied.size(), 1u);
    EXPECT_EQ(m_applied.back(), display::NightLight::transformFor(0.5));
}

TEST_F(NightLightTest, TheStrengthMovesLinearlyOverTheDuration)
{
    m_nightLight.animateTo(0.8, 1000ms);
    EXPECT_TRUE(m_nightLight.isAnimating());
    EXPECT_TRUE(m_applied.empty());

    advance(250ms);
    EXPECT_NEAR(m_nightLight.strength(), 0.2, 1e-9);
    advance(500ms);
    EXPECT_NEAR(m_nightLight.strength(), 0.6, 1e-9);
    EXPECT_TRUE(m_nightLight.isAnimating());

    advance(300ms);
    EXPECT_DOUBLE_EQ(m_nightLight.strength(), 0.8);
    EXPECT_FALSE(m_nightLight.isAnimating());
    EXPECT_EQ(m_applied.back(), display::NightLight::transformFor(0.8));
}

TEST_F(NightLightTest, ANewTargetStartsFromTheCurrentStrength)
{
    m_nightLight.animateTo(1, 1000ms);
    advance(500ms);
    ASSERT_NEAR(m_nightLight.strength(), 0.5, 1e-9);

    m_nightLight.animateTo(0, 1000ms);
    EXPECT_DOUBLE_EQ(m_nightLight.target(), 0);
    advance(500ms);
    EXPECT_NEAR(m_nightLight.strength(), 0.25, 1e-9);
    advance(500ms);
    EXPECT_DOUBLE_EQ(m_nightLight.strength(), 0);
    EXPECT_TRUE(m_applied.back().isIdentity());
}

TEST_F(NightLightTest, TheStrengthIsClampedToTheRange)
{
    m_nightLight.animateTo(3, 0ms);
    EXPECT_DOUBLE_EQ(m_nightLight.strength(), 1);
    m_nightLight.animateTo(-1, 0ms);
    EXPECT_DOUBLE_EQ(m_nightLight.strength(), 0);
}

TEST_F(NightLightTest, AnimatingToTheCurrentStrengthDoesNotTick)
{
    m_nightLight.animateTo(0.5, 0ms);
    m_nightLight.animateTo(0.5, 1000ms);
    EXPECT_FALSE(m_nightLight.isAnimating());
}

TEST(ColorTransformMatrix, MultiplicationAndPositiveRowSumNormalization)
{
    const auto nl = render::ColorTransform::fromDiagonal(1.0f, 0.75f, 0.5f);
    const auto tt = render::ColorTransform::fromMatrix({
        1.10f, -0.05f, 0.15f,
        0.02f,  0.90f, 0.04f,
        0.00f, -0.02f, 0.80f,
    });
    const auto prod = nl * tt;
    // Row 0: unchanged by nl.red() = 1.0
    EXPECT_NEAR(prod.matrix[0], 1.10f, 1e-6f);
    EXPECT_NEAR(prod.matrix[1], -0.05f, 1e-6f);
    EXPECT_NEAR(prod.matrix[2], 0.15f, 1e-6f);
    // Row 1: scaled by nl.green() = 0.75
    EXPECT_NEAR(prod.matrix[3], 0.015f, 1e-6f);
    EXPECT_NEAR(prod.matrix[4], 0.675f, 1e-6f);
    EXPECT_NEAR(prod.matrix[5], 0.03f, 1e-6f);
    // Row 2: scaled by nl.blue() = 0.5
    EXPECT_NEAR(prod.matrix[6], 0.0f, 1e-6f);
    EXPECT_NEAR(prod.matrix[7], -0.01f, 1e-6f);
    EXPECT_NEAR(prod.matrix[8], 0.40f, 1e-6f);

    // Positive-entry row sum of row 0 is 1.10 + 0.15 = 1.25 (> 1.0), ignoring -0.05.
    const auto norm = prod.normalizedForCtm();
    EXPECT_NEAR(norm.matrix[0], 1.10f / 1.25f, 1e-6f);
    EXPECT_NEAR(norm.matrix[1], -0.05f / 1.25f, 1e-6f);
    EXPECT_NEAR(norm.matrix[2], 0.15f / 1.25f, 1e-6f);
    EXPECT_NEAR(norm.matrix[4], 0.675f / 1.25f, 1e-6f);
    EXPECT_NEAR(norm.matrix[8], 0.40f / 1.25f, 1e-6f);
    // Diagonal fields stay synced with matrix[0, 4, 8].
    EXPECT_FLOAT_EQ(norm.red(), norm.matrix[0]);
    EXPECT_FLOAT_EQ(norm.green(), norm.matrix[4]);
    EXPECT_FLOAT_EQ(norm.blue(), norm.matrix[8]);
}

TEST(ColorPipelineTest, NightLightAndTrueToneComposeWithoutOverwritingEachOther)
{
    std::vector<render::ColorTransform> applied;
    display::ColorPipeline pipeline([&](const render::ColorTransform &t) {
        applied.push_back(t);
    });

    const std::array<float, 9> warmBradford = {
        1.0f, -0.02f, 0.01f,
        0.01f, 0.90f, 0.0f,
        0.0f, -0.01f, 0.78f,
    };

    pipeline.setTrueToneMatrix(warmBradford, true);
    ASSERT_EQ(applied.size(), 1u);
    EXPECT_TRUE(pipeline.trueToneEnabled());

    // Applying Night Light composes with True Tone instead of overwriting it.
    const auto nl = display::NightLight::transformFor(0.4); // {1.0, 0.8, 0.6}
    pipeline.setNightLightTransform(nl);
    ASSERT_EQ(applied.size(), 2u);
    const auto expected = (nl * render::ColorTransform::fromMatrix(warmBradford)).normalizedForCtm();
    for (size_t i = 0; i < 9; ++i)
        EXPECT_NEAR(applied.back().matrix[i], expected.matrix[i], 1e-5f) << i;

    // Disabling True Tone keeps Night Light intact.
    pipeline.setTrueToneMatrix({1, 0, 0, 0, 1, 0, 0, 0, 1}, false);
    EXPECT_FALSE(pipeline.trueToneEnabled());
    ASSERT_EQ(applied.size(), 3u);
    EXPECT_EQ(applied.back(), nl);
}

TEST(ColorPipelineTest, DoubleWarmSafetyClampPreventsChannelCollapse)
{
    // Strong Night Light (0.85 -> {1.0, 0.575, 0.15}) + very warm True Tone ({1.0, 0.50, 0.30})
    // Naive product would crush green to 0.2875 and blue to 0.045.
    const auto nl = display::NightLight::transformFor(0.85);
    const auto veryWarm = render::ColorTransform::fromDiagonal(1.0f, 0.50f, 0.30f);
    const auto composed = display::ColorPipeline::compose(nl, veryWarm);

    EXPECT_GE(composed.green(), 0.35f - 1e-5f);
    EXPECT_GE(composed.blue(), 0.15f - 1e-5f);
}

TEST(ColorPipelineTest, TrueToneEnabledPersistsToConfigFile)
{
    const auto tempPath = (std::filesystem::temp_directory_path()
                           / ("cutefish-truetone-test-" + std::to_string(getpid()) + ".conf"))
                                  .string();
    std::filesystem::remove(tempPath);

    {
        display::ColorPipeline pipeline([](const render::ColorTransform &) {}, tempPath);
        EXPECT_FALSE(pipeline.trueToneEnabled());
        pipeline.setTrueToneMatrix({1, 0, 0, 0, 0.95f, 0, 0, 0, 0.85f}, true);
        EXPECT_TRUE(pipeline.trueToneEnabled());
    }
    {
        display::ColorPipeline reloaded([](const render::ColorTransform &) {}, tempPath);
        EXPECT_TRUE(reloaded.trueToneEnabled());
        reloaded.setTrueToneMatrix({1, 0, 0, 0, 1, 0, 0, 0, 1}, false);
        EXPECT_FALSE(reloaded.trueToneEnabled());
    }
    {
        display::ColorPipeline reloadedAgain([](const render::ColorTransform &) {}, tempPath);
        EXPECT_FALSE(reloadedAgain.trueToneEnabled());
    }
    std::filesystem::remove(tempPath);
}

TEST(ColorTransformTest, NormalizedForCtmRejectsNonFiniteEntries)
{
    auto withNan = render::ColorTransform::fromMatrix({
        1.0f, std::numeric_limits<float>::quiet_NaN(), 0.0f,
        0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 1.0f,
    });
    EXPECT_TRUE(withNan.normalizedForCtm().isIdentity());

    auto withInf = render::ColorTransform::fromMatrix({
        1.0f, 0.0f, 0.0f,
        0.0f, std::numeric_limits<float>::infinity(), 0.0f,
        0.0f, 0.0f, 1.0f,
    });
    EXPECT_TRUE(withInf.normalizedForCtm().isIdentity());
}

TEST(ColorPipelineTest, DoubleWarmClampCapsPositiveRowSumWithoutDimmingRed)
{
    // Non-diagonal Bradford-like True Tone with a negative off-diagonal entry in row 2
    // so positiveRowSum > rowSum. Clamping blue must not push positiveRowSum > 1.0
    // and trigger global normalization that dims red.
    const auto nl = display::NightLight::transformFor(0.85);
    const auto warmNegOffDiag = render::ColorTransform::fromMatrix({
        1.0f, 0.0f, 0.0f,
        0.0f, 0.50f, 0.0f,
        -0.50f, 0.0f, 0.80f,
    });
    const auto composed = display::ColorPipeline::compose(nl, warmNegOffDiag);
    EXPECT_FLOAT_EQ(composed.red(), 1.0f);
    EXPECT_LE(composed.positiveRowSum(0), 1.0f + 1e-5f);
    EXPECT_LE(composed.positiveRowSum(1), 1.0f + 1e-5f);
    EXPECT_LE(composed.positiveRowSum(2), 1.0f + 1e-5f);
}
