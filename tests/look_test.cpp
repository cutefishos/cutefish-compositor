// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "base/file.h"
#include "core/look.h"

using namespace cutefish;

namespace {

class LookTest : public ::testing::Test
{
protected:
    std::string write(const std::string &text)
    {
        const std::string path = m_directory.path() + "/look.json";
        EXPECT_TRUE(base::file::writeAtomically(path, text));
        return path;
    }

private:
    base::file::TemporaryDirectory m_directory {std::filesystem::temp_directory_path().string()};
};

TEST_F(LookTest, MissingOrBrokenPackKeepsTheBuiltInLook)
{
    EXPECT_EQ(readLookFile("/nonexistent/look.json"), Look {});
    EXPECT_EQ(readLookFile(write("")), Look {});
    EXPECT_EQ(readLookFile(write(R"({"schema": 1)")), Look {});
    EXPECT_EQ(readLook(""), Look {});
    EXPECT_EQ(readLook("../escape"), Look {});
}

TEST_F(LookTest, NoStyleKeepsEveryBuiltInValue)
{
    EXPECT_EQ(readLookFile(write(R"({"schema": 1, "name": "Empty"})")).style, ShellStyle {});
    EXPECT_EQ(readLookFile(write(R"({"material": {}, "dock": {}})")).style, ShellStyle {});
    EXPECT_EQ(readLookFile(write(R"({"dock": {"material": {}}, "osd": {"material": {}}})")).style, ShellStyle {});
    EXPECT_EQ(readLookFile("/nonexistent/look.json").style, ShellStyle {});
}

TEST_F(LookTest, StylesAreReadPerComponent)
{
    const ShellStyle style = readLookFile(write(R"({
        "dock": {"material": {"blur": [0.5, 1, 7], "refraction": 30, "chroma": 0.01,
                              "saturation": [1.4, 1.3, 1], "rim": 0.25, "rim_style": "reflection",
                              "bevel": 12, "depth": 20, "profile": 2,
                              "tint_light": ["#FFFFFF22", [1, 1, 1, 0.2], "#FFFFFF80"], "tint_dark": "#10101040"},
                 "radius": 0.3, "shadow": 0.5},
        "menubar_panel": {"material": {"blur": 4, "refraction": 40, "chroma": 0.03,
                                       "saturation": 1.2, "rim": 0.5, "rim_style": "line", "bevel": 10,
                                       "depth": 0, "profile": 6,
                                       "tint_light": "#F0F0F0B0", "tint_dark": [0.1, 0.1, 0.1, 0.6]},
                          "radius": 14},
        "dock_tooltip": {"radius": 8},
        "controlcenter": {"material": {"saturation": 1.4, "rim_style": "reflection"}, "radius": 20},
        "osd": {"material": {"blur": 3}, "radius": 18, "shadow": 1.2}
    })")).style;
    const DockMaterial &dock = style.dock.material;
    EXPECT_EQ((TintRamp {0.5, 1, 7}), dock.blur);
    EXPECT_EQ((TintRamp {30, 30, 30}), dock.refraction);
    EXPECT_EQ(0.01, dock.chroma);
    EXPECT_EQ((TintRamp {1.4, 1.3, 1}), dock.saturation);
    EXPECT_EQ(0.25, dock.rim);
    EXPECT_EQ(RimStyle::Reflection, dock.rimStyle);
    EXPECT_EQ(12, dock.bevel);
    EXPECT_EQ(20, dock.depth);
    EXPECT_EQ(2, dock.profile);
    ASSERT_TRUE(dock.tintLight);
    EXPECT_EQ((GlassColor {1, 1, 1, 0x22 / 255.0}), (*dock.tintLight)[0]);
    EXPECT_EQ((GlassColor {1, 1, 1, 0.2}), (*dock.tintLight)[1]);
    EXPECT_EQ((GlassColor {1, 1, 1, 0x80 / 255.0}), (*dock.tintLight)[2]);
    ASSERT_TRUE(dock.tintDark);
    EXPECT_EQ((*dock.tintDark)[0], (*dock.tintDark)[2]);
    EXPECT_EQ(0x40 / 255.0, (*dock.tintDark)[1].alpha);
    EXPECT_EQ(0.3, style.dock.radius);
    EXPECT_EQ(0.5, style.dock.shadow);

    const GlassMaterial &panel = style.menubarPanel.material;
    EXPECT_EQ(4, panel.blur);
    EXPECT_EQ(40, panel.refraction);
    EXPECT_EQ(0.03, panel.chroma);
    EXPECT_EQ(1.2, panel.saturation);
    EXPECT_EQ(0.5, panel.rim);
    EXPECT_EQ(RimStyle::Line, panel.rimStyle);
    EXPECT_EQ(10, panel.bevel);
    EXPECT_EQ(0, panel.depth);
    EXPECT_EQ(6, panel.profile);
    EXPECT_EQ((GlassColor {0xF0 / 255.0, 0xF0 / 255.0, 0xF0 / 255.0, 0xB0 / 255.0}), panel.tintLight);
    EXPECT_EQ((GlassColor {0.1, 0.1, 0.1, 0.6}), panel.tintDark);
    EXPECT_EQ(14, style.menubarPanel.radius);

    EXPECT_EQ(8, style.dockTooltip.radius);
    EXPECT_EQ(GlassMaterial {}, style.dockTooltip.material);
    EXPECT_EQ(1.4, style.controlCenter.material.saturation);
    EXPECT_EQ(RimStyle::Reflection, style.controlCenter.material.rimStyle);
    EXPECT_EQ(20, style.controlCenter.radius);
    EXPECT_EQ(3, style.osd.material.blur);
    EXPECT_EQ(18, style.osd.radius);
    EXPECT_EQ(1.2, style.osd.shadow);
}

TEST_F(LookTest, OutOfRangeOrMistypedValuesAreDropped)
{
    const ShellStyle style = readLookFile(write(R"({
        "dock": {"material": {"blur": 9, "refraction": [10, 20], "chroma": "0.01",
                              "saturation": [1, 1, 3], "rim": -0.1, "rim_style": "mirror",
                              "bevel": 1, "depth": 65, "profile": 1,
                              "tint_light": ["#FFFFFF", "#FFFFFF"], "tint_dark": "#1010"},
                 "radius": 0.9, "shadow": 2},
        "menubar_panel": {"material": {"blur": [1, 2, 3], "refraction": 101, "chroma": 0.2,
                                       "saturation": 0.4, "rim": 2, "rim_style": 1, "bevel": "18",
                                       "depth": -1, "profile": [2, 2, 2],
                                       "tint_light": "#FFFFFF20", "tint_dark": [0.1, 0.1, 1.1, 0.6]},
                          "radius": 2, "shadow": 1},
        "controlcenter": {"material": {"tint_light": "#GGFFFFFF", "tint_dark": [0.1, 0.1, 0.1],
                                       "depth": "16", "profile": 6.5},
                          "radius": "16", "shadow": 0.5},
        "dock_tooltip": {"radius": 40, "shadow": 1},
        "osd": {"material": [], "radius": -1, "shadow": 0}
    })")).style;
    EXPECT_EQ(ShellStyle {}, style);
}

TEST_F(LookTest, OneBadValueKeepsTheRest)
{
    const ShellStyle style =
            readLookFile(write(R"({"menubar_panel": {"material": {"blur": 20, "saturation": 1.1}, "radius": 99}})"))
                    .style;
    EXPECT_FALSE(style.menubarPanel.material.blur);
    EXPECT_EQ(1.1, style.menubarPanel.material.saturation);
    EXPECT_FALSE(style.menubarPanel.radius);
}

} // namespace

TEST_F(LookTest, ALookBringsItsOwnModuleArtworkFromItsIconsFolder)
{
    EXPECT_TRUE(readLookFile(write(R"({"controlcenter": {}})")).style.controlCenter.iconsDirectory.empty());
    EXPECT_TRUE(readLookFile(write(R"({"controlcenter": {"icons": "theme"}})"))
                        .style.controlCenter.iconsDirectory.empty());
    EXPECT_TRUE(readLookFile(write(R"({"controlcenter": {"icons": "/usr/share/icons"}})"))
                        .style.controlCenter.iconsDirectory.empty());
    EXPECT_TRUE(readLookFile(write(R"({"osd": {"icons": "pack"}})")).style.controlCenter.iconsDirectory.empty());

    // Beside the pack's look.json, wherever the pack lies.
    const std::string path = write(R"({"controlcenter": {"icons": "pack"}})");
    EXPECT_EQ(path.substr(0, path.rfind('/')) + "/icons", readLookFile(path).style.controlCenter.iconsDirectory);
}

TEST_F(LookTest, APresenceIsReadForTheControlCenterAndTheOsd)
{
    const ShellStyle style = readLookFile(write(R"({
        "controlcenter": {"presence": {"open": {"stiffness": 24, "duration": 400},
                                       "close": {"stiffness": 30, "duration": 300},
                                       "lens": 1.5, "tint": 2, "rim": [2, 1.5], "swell": 0.01, "rise": 1.5}},
        "osd": {"presence": {"open": {"stiffness": 20, "duration": 250},
                             "close": {"stiffness": 40, "duration": 200}, "rim": 3, "swell": -0.04}},
        "menubar_panel": {"presence": {"open": {"stiffness": 24, "duration": 400},
                                       "close": {"stiffness": 30, "duration": 300}}}
    })")).style;
    PresenceStyle center;
    center.open = {24, 400};
    center.close = {30, 300};
    center.lens = 1.5;
    center.tint = 2;
    center.rimOpen = 2;
    center.rimClose = 1.5;
    center.swell = 0.01;
    center.rise = 1.5;
    EXPECT_EQ(center, style.controlCenter.presence);
    // What is left out follows the spring evenly, in place.
    PresenceStyle osd;
    osd.open = {20, 250};
    osd.close = {40, 200};
    osd.rimOpen = 3;
    osd.rimClose = 3;
    osd.swell = -0.04;
    EXPECT_EQ(osd, style.osd.presence);
    EXPECT_FALSE(style.menubarPanel.presence);
    EXPECT_FALSE(style.dockTooltip.presence);
}

TEST_F(LookTest, APresenceNeedsBothSpringsAndDropsItsBadValues)
{
    EXPECT_FALSE(readLookFile(write(R"({"osd": {"presence": {}}})")).style.osd.presence);
    EXPECT_FALSE(readLookFile(write(R"({"osd": {"presence": true}})")).style.osd.presence);
    EXPECT_FALSE(readLookFile(write(R"({"osd": {"presence": {"open": {"stiffness": 24, "duration": 400}}}})"))
                         .style.osd.presence);
    EXPECT_FALSE(readLookFile(write(R"({"osd": {"presence": {"open": {"stiffness": 24, "duration": 400},
                                                             "close": {"stiffness": 30}}}})"))
                         .style.osd.presence);
    EXPECT_FALSE(readLookFile(write(R"({"osd": {"presence": {"open": {"stiffness": 0.5, "duration": 400},
                                                             "close": {"stiffness": 30, "duration": 300}}}})"))
                         .style.osd.presence);
    EXPECT_FALSE(readLookFile(write(R"({"osd": {"presence": {"open": {"stiffness": 24, "duration": 400},
                                                             "close": {"stiffness": 30, "duration": 3000}}}})"))
                         .style.osd.presence);

    const ShellStyle style = readLookFile(write(R"({
        "controlcenter": {"presence": {"open": {"stiffness": 24, "duration": 400},
                                       "close": {"stiffness": 30, "duration": 300},
                                       "lens": 5, "tint": "2", "rim": [2, 1.5, 1], "swell": 0.5, "rise": -40}}
    })")).style;
    PresenceStyle kept;
    kept.open = {24, 400};
    kept.close = {30, 300};
    EXPECT_EQ(kept, style.controlCenter.presence);
}

TEST_F(LookTest, TheOsdShowsAtTheTopUnlessTheLookHangsItFromTheBar)
{
    EXPECT_EQ(OsdPosition::Top, readLookFile(write(R"({"osd": {}})")).style.osd.position);
    EXPECT_EQ(OsdPosition::Top, readLookFile(write(R"({"osd": {"position": "top"}})")).style.osd.position);
    EXPECT_EQ(OsdPosition::Top, readLookFile(write(R"({"osd": {"position": "center"}})")).style.osd.position);
    EXPECT_EQ(OsdPosition::Top, readLookFile(write(R"({"osd": {"position": 1}})")).style.osd.position);
    EXPECT_EQ(OsdPosition::Top,
              readLookFile(write(R"({"controlcenter": {"position": "bar_item"}})")).style.osd.position);
    const ShellStyle style = readLookFile(write(R"({"osd": {"position": "bar_item", "radius": 20}})")).style;
    EXPECT_EQ(OsdPosition::BarItem, style.osd.position);
    EXPECT_EQ(20, style.osd.radius);
}
