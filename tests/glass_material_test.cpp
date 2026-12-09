// SPDX-FileCopyrightText: 2026 Jordi Gomez <gnugomez@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include <gtest/gtest.h>

#include "render/glass_material.h"
#include "render/renderer.h"

using namespace cutefish;
using render::GlassShape;
using render::GlassStyle;

namespace {

class GlassMaterialTest : public ::testing::Test
{
protected:
    void TearDown() override { render::setOpaqueBackdrop(std::nullopt); }
};

render::GlassParams regular(const GlassShape &shape, bool darkMode = false, double tint = render::kDefaultGlassTint)
{
    return render::glassMaterial(shape, GlassStyle::Regular, darkMode, tint);
}

const GlassShape kButton {40, 40};
const GlassShape kDock {600, 70};
const GlassShape kCard {360, 96};
const GlassShape kPanel {420, 300};

} // namespace

TEST_F(GlassMaterialTest, LargerGlassIsThickerAndFrostier)
{
    const render::GlassParams button = regular(kButton);
    const render::GlassParams dock = regular(kDock);
    const render::GlassParams panel = regular(kPanel);
    EXPECT_LT(button.displacement, dock.displacement);
    EXPECT_LT(dock.displacement, panel.displacement);
    EXPECT_LT(button.blurSigma, dock.blurSigma);
    EXPECT_LT(dock.blurSigma, panel.blurSigma);
    EXPECT_LE(panel.blurSigma, 8.0f);
}

TEST_F(GlassMaterialTest, TheLipIsABandAlongTheEdgeThatStopsAtTheMiddle)
{
    // A band, wider on thicker glass, so the lens gathers at the rim.
    EXPECT_FLOAT_EQ(regular(kButton).bevel, 12.0f + 8.0f * 16.0f / 136.0f);
    EXPECT_FLOAT_EQ(regular(kPanel).bevel, 20.0f);
    EXPECT_FLOAT_EQ(regular({20, 20}).bevel, 10.0f);
}

TEST_F(GlassMaterialTest, AtNoTintTheGlassIsNearlyTransparent)
{
    // As the dock was before the shared material: a trace of blur and a
    // strong lens at the rim.
    const render::GlassParams dock = regular(kDock, false, 0.0);
    EXPECT_LT(dock.blurSigma, 0.75f);
    EXPECT_GT(dock.displacement, 34.0f);
}

TEST_F(GlassMaterialTest, TheTintGoesFromClearToFilledIn)
{
    const render::GlassParams clear = regular(kCard, false, 0.0);
    const render::GlassParams middle = regular(kCard, false, 0.5);
    const render::GlassParams tinted = regular(kCard, false, 1.0);
    EXPECT_LT(clear.tintAlpha, middle.tintAlpha);
    EXPECT_LT(middle.tintAlpha, tinted.tintAlpha);
    EXPECT_LT(clear.blurSigma, tinted.blurSigma);
    EXPECT_GT(clear.displacement, tinted.displacement);
    EXPECT_EQ(regular(kDock, true), regular(kDock, true, 0.5));
}

TEST_F(GlassMaterialTest, ClearGlassIsOnlyALensInAnyAppearance)
{
    for (const bool darkMode : {false, true}) {
        const render::GlassParams lens = render::glassMaterial(kButton, GlassStyle::Clear, darkMode);
        EXPECT_EQ(0, lens.blurSigma);
        EXPECT_EQ(0, lens.tintAlpha);
        EXPECT_GT(lens.displacement, 0);
        EXPECT_GT(lens.sampleReach, 0);
    }
    render::setOpaqueBackdrop(render::Color {0.5f, 0.5f, 0.5f, 1.0f});
    const render::GlassParams lens = render::glassMaterial(kButton, GlassStyle::Clear, true);
    EXPECT_FALSE(render::usesOpaqueBackdrop(lens));
    EXPECT_EQ(0, lens.tintAlpha);
}

TEST_F(GlassMaterialTest, ReducedTransparencyMakesRegularGlassAFrostedSolid)
{
    render::setOpaqueBackdrop(render::Color {0.2f, 0.2f, 0.2f, 1.0f});
    const render::GlassParams glass = regular(kButton, true);
    EXPECT_TRUE(glass.ignoresOpaqueBackdrop);
    EXPECT_EQ(glass.displacement, 0.0f);
    EXPECT_GT(glass.tintAlpha, 0.5f);
}

TEST_F(GlassMaterialTest, ATintBlendPassesThroughItsThreeValues)
{
    EXPECT_DOUBLE_EQ(render::glassTintBlend(0.0, 0.6, 1.0, 8.0), 0.6);
    EXPECT_DOUBLE_EQ(render::glassTintBlend(0.5, 0.6, 1.0, 8.0), 1.0);
    EXPECT_DOUBLE_EQ(render::glassTintBlend(1.0, 0.6, 1.0, 8.0), 8.0);
    EXPECT_LT(render::glassTintBlend(0.75, 0.6, 1.0, 8.0), 8.0);
    EXPECT_GT(render::glassTintBlend(0.75, 0.6, 1.0, 8.0), 1.0);
}
