// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include <vector>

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
    EXPECT_FLOAT_EQ(half.red, 1.0f);
    EXPECT_FLOAT_EQ(half.green, 0.75f);
    EXPECT_FLOAT_EQ(half.blue, 0.5f);
    const auto full = display::NightLight::transformFor(1);
    EXPECT_FLOAT_EQ(full.green, 0.5f);
    EXPECT_FLOAT_EQ(full.blue, 0.0f);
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
    // Row 0: unchanged by nl.red = 1.0
    EXPECT_NEAR(prod.matrix[0], 1.10f, 1e-6f);
    EXPECT_NEAR(prod.matrix[1], -0.05f, 1e-6f);
    EXPECT_NEAR(prod.matrix[2], 0.15f, 1e-6f);
    // Row 1: scaled by nl.green = 0.75
    EXPECT_NEAR(prod.matrix[3], 0.015f, 1e-6f);
    EXPECT_NEAR(prod.matrix[4], 0.675f, 1e-6f);
    EXPECT_NEAR(prod.matrix[5], 0.03f, 1e-6f);
    // Row 2: scaled by nl.blue = 0.5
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
    EXPECT_FLOAT_EQ(norm.red, norm.matrix[0]);
    EXPECT_FLOAT_EQ(norm.green, norm.matrix[4]);
    EXPECT_FLOAT_EQ(norm.blue, norm.matrix[8]);
}
