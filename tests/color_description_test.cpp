// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include <cmath>
#include <limits>

#include "core/color_description.h"

using namespace cutefish::core;

TEST(ColorDescription, NamedPresetsAreValid)
{
    EXPECT_TRUE(ColorPrimaries::srgb().isValid());
    EXPECT_TRUE(ColorPrimaries::displayP3().isValid());
    EXPECT_TRUE(ColorPrimaries::bt2020().isValid());
    EXPECT_TRUE(ColorDescription::srgb().isSrgb());
    EXPECT_FALSE(ColorDescription::displayP3().isSrgb());
}

TEST(ColorDescription, RejectsDegeneratePrimaries)
{
    EXPECT_FALSE(ColorPrimaries {}.isValid());
    // Collinear primaries.
    const ColorPrimaries collinear {{0.2f, 0.2f}, {0.4f, 0.4f}, {0.6f, 0.6f}, {0.3127f, 0.3290f}};
    EXPECT_FALSE(collinear.isValid());
    // Coordinates summing past 1.
    const ColorPrimaries outOfRange {{0.7f, 0.4f}, {0.3f, 0.6f}, {0.15f, 0.06f}, {0.3127f, 0.3290f}};
    EXPECT_FALSE(outOfRange.isValid());
}

TEST(ColorDescription, IdenticalDescriptionsAreNoop)
{
    EXPECT_TRUE(ColorConversion::between(ColorDescription::srgb(), ColorDescription::srgb()).isNoop);
    EXPECT_TRUE(
            ColorConversion::between(ColorDescription::displayP3(), ColorDescription::displayP3())
                    .isNoop);

    ColorDescription gamma22 = ColorDescription::srgb();
    gamma22.transferFunction = TransferFunction::Gamma22;
    ColorDescription power22 = ColorDescription::srgb();
    power22.transferFunction = TransferFunction::Power;
    power22.transferPower = 2.2f;
    EXPECT_TRUE(ColorConversion::between(gamma22, power22).isNoop);
}

TEST(ColorDescription, SrgbRedConvertsAccuratelyToDisplayP3)
{
    const auto conv =
            ColorConversion::between(ColorDescription::srgb(), ColorDescription::displayP3());
    EXPECT_FALSE(conv.isNoop);

    // Pure sRGB red (1, 0, 0) in Display P3 is approximately (0.9175, 0.2003, 0.1386).
    const auto rgb = conv.apply(1.0f, 0.0f, 0.0f);
    EXPECT_NEAR(rgb[0], 0.9175f, 0.002f);
    EXPECT_NEAR(rgb[1], 0.2003f, 0.002f);
    EXPECT_NEAR(rgb[2], 0.1386f, 0.002f);

    // Neutral white and black stay invariant.
    const auto white = conv.apply(1.0f, 1.0f, 1.0f);
    EXPECT_NEAR(white[0], 1.0f, 1e-4f);
    EXPECT_NEAR(white[1], 1.0f, 1e-4f);
    EXPECT_NEAR(white[2], 1.0f, 1e-4f);

    const auto black = conv.apply(0.0f, 0.0f, 0.0f);
    EXPECT_FLOAT_EQ(black[0], 0.0f);
    EXPECT_FLOAT_EQ(black[1], 0.0f);
    EXPECT_FLOAT_EQ(black[2], 0.0f);
}

TEST(ColorDescription, LinearToSrgbTransferConversion)
{
    ColorDescription linear = ColorDescription::srgb();
    linear.transferFunction = TransferFunction::Linear;
    const auto conv = ColorConversion::between(linear, ColorDescription::srgb());
    EXPECT_FALSE(conv.isNoop);
    // Linear 0.5 encodes to ~0.7354 in sRGB.
    const auto mid = conv.apply(0.5f, 0.5f, 0.5f);
    EXPECT_NEAR(mid[0], 0.7354f, 0.002f);
    EXPECT_NEAR(mid[1], 0.7354f, 0.002f);
    EXPECT_NEAR(mid[2], 0.7354f, 0.002f);
}

TEST(ColorDescription, BradfordChromaticAdaptationPreservesWhite)
{
    ColorDescription d50 = ColorDescription::srgb();
    d50.namedPrimaries = NamedPrimaries::Custom;
    d50.primaries.white = {0.3457f, 0.3585f};
    const auto conv = ColorConversion::between(d50, ColorDescription::srgb());
    EXPECT_FALSE(conv.isNoop);
    const auto white = conv.apply(1.0f, 1.0f, 1.0f);
    EXPECT_NEAR(white[0], 1.0f, 1e-3f);
    EXPECT_NEAR(white[1], 1.0f, 1e-3f);
    EXPECT_NEAR(white[2], 1.0f, 1e-3f);
}

TEST(ColorDescription, ExtLinearPreservesNegativeWideGamutValuesAcrossMatrix)
{
    // Pure Display P3 red (1, 0, 0) in linear sRGB primaries has negative G/B components.
    ColorDescription p3Linear = ColorDescription::displayP3();
    p3Linear.transferFunction = TransferFunction::Linear;
    ColorDescription srgbLinear = ColorDescription::srgb();
    srgbLinear.transferFunction = TransferFunction::Linear;

    const auto p3ToSrgb = ColorConversion::between(p3Linear, srgbLinear);
    // Compute exact unclamped linear sRGB triplet for Display P3 red via the matrix.
    const auto p3RedInSrgb = p3ToSrgb.matrix.multiply(1.0f, 0.0f, 0.0f);
    ASSERT_GT(p3RedInSrgb[0], 1.0f);
    ASSERT_LT(p3RedInSrgb[1], 0.0f);
    ASSERT_LT(p3RedInSrgb[2], 0.0f);

    // Converting that ext_linear sRGB triplet back to Display P3 must preserve negative
    // channels through the matrix and recover pure P3 red (1, 0, 0), not clipped sRGB red.
    const auto srgbToP3 = ColorConversion::between(srgbLinear, p3Linear);
    const auto recovered = srgbToP3.apply(p3RedInSrgb[0], p3RedInSrgb[1], p3RedInSrgb[2]);
    EXPECT_NEAR(recovered[0], 1.0f, 1e-3f);
    EXPECT_NEAR(recovered[1], 0.0f, 1e-3f);
    EXPECT_NEAR(recovered[2], 0.0f, 1e-3f);
}

TEST(ColorDescription, ZeroOrNanPrimariesRejectAndFallBackToFiniteNoop)
{
    const float kNan = std::numeric_limits<float>::quiet_NaN();

    ColorDescription zeroWhite = ColorDescription::srgb();
    zeroWhite.primaries.white = {0.3127f, 0.0f};
    EXPECT_FALSE(zeroWhite.primaries.isValid());
    const auto convZeroWhite = ColorConversion::between(zeroWhite, ColorDescription::displayP3());
    EXPECT_TRUE(convZeroWhite.isNoop);
    for (float v : convZeroWhite.matrix.m)
        EXPECT_TRUE(std::isfinite(v));

    ColorDescription nanRed = ColorDescription::srgb();
    nanRed.primaries.red = {kNan, 0.33f};
    EXPECT_FALSE(nanRed.primaries.isValid());
    const auto convNan = ColorConversion::between(nanRed, ColorDescription::displayP3());
    EXPECT_TRUE(convNan.isNoop);
    for (float v : convNan.matrix.m)
        EXPECT_TRUE(std::isfinite(v));
}

TEST(ColorDescription, NanInputAndInvalidPowerProduceFiniteOutput)
{
    const float kNan = std::numeric_limits<float>::quiet_NaN();
    const float kInf = std::numeric_limits<float>::infinity();

    ColorDescription badPower = ColorDescription::displayP3();
    badPower.transferFunction = TransferFunction::Power;
    badPower.transferPower = 0.0f;

    const auto conv = ColorConversion::between(badPower, ColorDescription::srgb());
    ASSERT_FALSE(conv.isNoop);
    const auto outNan = conv.apply(kNan, kInf, -kInf);
    for (float v : outNan) {
        EXPECT_TRUE(std::isfinite(v));
        EXPECT_GE(v, 0.0f);
        EXPECT_LE(v, 1.0f);
    }

    const auto convInv = ColorConversion::between(ColorDescription::srgb(), badPower);
    ASSERT_FALSE(convInv.isNoop);
    const auto outZeroPow = convInv.apply(0.5f, 0.5f, 0.5f);
    for (float v : outZeroPow) {
        EXPECT_TRUE(std::isfinite(v));
        EXPECT_GE(v, 0.0f);
        EXPECT_LE(v, 1.0f);
    }
}

TEST(ColorDescription, PowerTransferMirrorsNegativeValuesThroughOrigin)
{
    ColorDescription p3Linear = ColorDescription::displayP3();
    p3Linear.transferFunction = TransferFunction::Linear;
    ColorDescription srgbLinear = ColorDescription::srgb();
    srgbLinear.transferFunction = TransferFunction::Linear;
    const auto p3ToSrgb = ColorConversion::between(p3Linear, srgbLinear);
    const auto p3RedInSrgb = p3ToSrgb.matrix.multiply(1.0f, 0.0f, 0.0f);
    ASSERT_LT(p3RedInSrgb[1], 0.0f);
    ASSERT_LT(p3RedInSrgb[2], 0.0f);

    // Encode linear sRGB channels with odd-mirrored Power(2.0): sign(c) * sqrt(|c|).
    const auto encode = [](float c) { return std::copysign(std::sqrt(std::abs(c)), c); };
    ColorDescription srgbPower = ColorDescription::srgb();
    srgbPower.transferFunction = TransferFunction::Power;
    srgbPower.transferPower = 2.0f;
    const auto conv = ColorConversion::between(srgbPower, p3Linear);
    ASSERT_FALSE(conv.isNoop);
    const auto recovered =
            conv.apply(encode(p3RedInSrgb[0]), encode(p3RedInSrgb[1]), encode(p3RedInSrgb[2]));
    EXPECT_NEAR(recovered[0], 1.0f, 1e-3f);
    EXPECT_NEAR(recovered[1], 0.0f, 1e-3f);
    EXPECT_NEAR(recovered[2], 0.0f, 1e-3f);
}
