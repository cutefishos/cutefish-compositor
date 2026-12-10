// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "decoration/decoration_theme.h"

using namespace cutefish;

namespace {

class Counter final : public decoration::ThemeObserver
{
public:
    void onThemeChanged() override { ++changes; }

    int changes = 0;
};

float strength(const decoration::Theme &theme, wm::ShadowElevation elevation)
{
    return theme.metrics().shadowFor(elevation)[0].opacity / 0.22f;
}

} // namespace

TEST(DecorationLookTest, TheLookSetsTheDockAndOsdShadows)
{
    decoration::Theme theme;
    Counter counter;
    theme.addObserver(&counter);
    EXPECT_FLOAT_EQ(0.25f, strength(theme, wm::ShadowElevation::Dock));
    EXPECT_FLOAT_EQ(0.7f, strength(theme, wm::ShadowElevation::Osd));

    Look look;
    look.style.dock.shadow = 0.5;
    look.style.osd.shadow = 1.2;
    theme.setLook(look);
    EXPECT_EQ(1, counter.changes);
    EXPECT_EQ(look, theme.look());
    EXPECT_FLOAT_EQ(0.5f, strength(theme, wm::ShadowElevation::Dock));
    EXPECT_FLOAT_EQ(1.2f, strength(theme, wm::ShadowElevation::Osd));
    // Other surfaces keep theirs.
    EXPECT_FLOAT_EQ(0.7f, strength(theme, wm::ShadowElevation::Popup));

    theme.setLook(look);
    EXPECT_EQ(1, counter.changes);
    theme.setLook({});
    EXPECT_EQ(2, counter.changes);
    EXPECT_FLOAT_EQ(0.25f, strength(theme, wm::ShadowElevation::Dock));
    EXPECT_FLOAT_EQ(0.7f, strength(theme, wm::ShadowElevation::Osd));
    theme.removeObserver(&counter);
}
