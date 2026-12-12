// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "base/file.h"
#include "core/look.h"
#include "render/renderer.h"
#include "shell/shell_data.h"
#include "shell/shell_style.h"

using namespace cutefish;
using shell::ShellComponent;

namespace {

class ShellStyleTest : public ::testing::Test
{
protected:
    void TearDown() override
    {
        shell::setShellStyle({});
        render::setOpaqueBackdrop(std::nullopt);
    }

    ShellStyle read(const std::string &text)
    {
        const std::string path = m_directory.path() + "/look.json";
        EXPECT_TRUE(base::file::writeAtomically(path, text));
        return readLookFile(path).style;
    }

private:
    base::file::TemporaryDirectory m_directory {std::filesystem::temp_directory_path().string()};
};

// Within one step of the wire's fixed point.
void expectSameGlass(const render::GlassParams &expected, const render::GlassParams &actual)
{
    constexpr double kStep = 1.0 / 256 + 1e-6;
    EXPECT_EQ(expected.enabled, actual.enabled);
    EXPECT_EQ(expected.ignoresOpaqueBackdrop, actual.ignoresOpaqueBackdrop);
    EXPECT_NEAR(expected.blurSigma, actual.blurSigma, kStep);
    EXPECT_NEAR(expected.bevel, actual.bevel, kStep);
    EXPECT_NEAR(expected.depth, actual.depth, kStep);
    EXPECT_NEAR(expected.profile, actual.profile, kStep);
    EXPECT_NEAR(expected.displacement, actual.displacement, kStep);
    EXPECT_NEAR(expected.chroma, actual.chroma, kStep);
    EXPECT_NEAR(expected.saturation, actual.saturation, kStep);
    EXPECT_NEAR(expected.rim, actual.rim, kStep);
    EXPECT_EQ(expected.rimStyle, actual.rimStyle);
    EXPECT_NEAR(expected.tintRed, actual.tintRed, kStep);
    EXPECT_NEAR(expected.tintGreen, actual.tintGreen, kStep);
    EXPECT_NEAR(expected.tintBlue, actual.tintBlue, kStep);
    EXPECT_NEAR(expected.tintAlpha, actual.tintAlpha, kStep);
}

} // namespace

TEST_F(ShellStyleTest, NoStyleKeepsTheBuiltInGlassAndRadius)
{
    const render::GlassParams bubble = shell::popupGlass(1, 1, 1, 0.6);
    for (const ShellComponent component : {ShellComponent::DockTooltip, ShellComponent::MenubarPanel,
                                           ShellComponent::ControlCenter, ShellComponent::Osd}) {
        EXPECT_EQ(bubble, shell::componentGlass(component, bubble, false));
        EXPECT_EQ(16, shell::componentRadius(component, 16));
    }
}

TEST_F(ShellStyleTest, ThePopupsClassicValuesChangeNoGlass)
{
    const ShellStyle classic = read(R"({
        "dock_tooltip": {"material": {"blur": 6, "refraction": 20, "chroma": 0.03, "saturation": 1.2, "rim": 0,
                                      "rim_style": "line", "bevel": 14, "depth": 16, "profile": 2.5, "tint_light": [1, 1, 1, 0.6], "tint_dark": [0.17, 0.17, 0.19, 0.6]}},
        "osd": {"material": {"blur": 6, "refraction": 20, "chroma": 0.03, "saturation": 1.2, "rim": 0,
                             "rim_style": "line", "bevel": 14, "depth": 16, "profile": 2.5, "tint_light": [0.9, 0.9, 0.92, 0.72], "tint_dark": [0.1, 0.1, 0.11, 0.75]}}
    })");
    shell::setShellStyle(classic);
    expectSameGlass(shell::popupGlass(1, 1, 1, 0.6),
                    shell::componentGlass(ShellComponent::DockTooltip, shell::popupGlass(1, 1, 1, 0.6), false));
    expectSameGlass(shell::popupGlass(0.17, 0.17, 0.19, 0.6),
                    shell::componentGlass(ShellComponent::DockTooltip, shell::popupGlass(0.17, 0.17, 0.19, 0.6), true));
    expectSameGlass(shell::popupGlass(0.9, 0.9, 0.92, 0.72),
                    shell::componentGlass(ShellComponent::Osd, shell::popupGlass(0.9, 0.9, 0.92, 0.72), false));
    expectSameGlass(shell::popupGlass(0.1, 0.1, 0.11, 0.75),
                    shell::componentGlass(ShellComponent::Osd, shell::popupGlass(0.1, 0.1, 0.11, 0.75), true));
}

TEST_F(ShellStyleTest, AValueReachesItsComponentOnly)
{
    const render::GlassParams bubble = shell::popupGlass(1, 1, 1, 0.6);
    shell::setShellStyle(read(R"({"controlcenter": {"material": {"blur": 2, "refraction": 10, "saturation": 1.5,
                                                                  "bevel": 21, "tint_light": "#202020C0"},
                                                     "radius": 20},
                                   "menubar_panel": {"radius": 12}})"));
    const render::GlassParams glass = shell::componentGlass(ShellComponent::ControlCenter, bubble, false);
    EXPECT_FLOAT_EQ(shell::glassFixed(2), glass.blurSigma);
    EXPECT_FLOAT_EQ(shell::glassFixed(10), glass.displacement);
    EXPECT_FLOAT_EQ(shell::glassFixed(1.5), glass.saturation);
    EXPECT_FLOAT_EQ(shell::glassFixed(21), glass.bevel);
    EXPECT_FLOAT_EQ(shell::glassFixed(24), glass.depth);
    EXPECT_NEAR(0x20 / 255.0, glass.tintRed, 1.0 / 256);
    EXPECT_NEAR(0xC0 / 255.0, glass.tintAlpha, 1.0 / 256);
    EXPECT_EQ(bubble.chroma, glass.chroma);
    EXPECT_EQ(bubble.rim, glass.rim);
    // The light tint is not the dark one.
    EXPECT_EQ(bubble.tintAlpha, shell::componentGlass(ShellComponent::ControlCenter, bubble, true).tintAlpha);

    EXPECT_EQ(bubble, shell::componentGlass(ShellComponent::MenubarPanel, bubble, false));
    EXPECT_EQ(bubble, shell::componentGlass(ShellComponent::Osd, bubble, false));
    EXPECT_EQ(20, shell::componentRadius(ShellComponent::ControlCenter, 16));
    EXPECT_EQ(12, shell::componentRadius(ShellComponent::MenubarPanel, 16));
    EXPECT_EQ(18, shell::componentRadius(ShellComponent::Osd, 18));
    shell::setShellStyle(read(R"({"osd": {"radius": 14.5}})"));
    EXPECT_EQ(15, shell::componentRadius(ShellComponent::Osd, 18));
}

TEST_F(ShellStyleTest, TheLipsDepthAndProfileReachItsComponentsGlass)
{
    const render::GlassParams bubble = shell::popupGlass(1, 1, 1, 0.6);
    shell::setShellStyle(read(R"({"controlcenter": {"material": {"depth": 30, "profile": 2}},
                                   "osd": {"material": {"bevel": 21, "depth": 10}},
                                   "menubar_panel": {"material": {"bevel": 21, "profile": 4}}})"));
    const render::GlassParams center = shell::componentGlass(ShellComponent::ControlCenter, bubble, false);
    EXPECT_FLOAT_EQ(shell::glassFixed(30), center.depth);
    EXPECT_FLOAT_EQ(shell::glassFixed(2), center.profile);
    EXPECT_EQ(bubble.bevel, center.bevel);
    // Its own depth wins over the one the bevel gives.
    const render::GlassParams osd = shell::componentGlass(ShellComponent::Osd, bubble, false);
    EXPECT_FLOAT_EQ(shell::glassFixed(21), osd.bevel);
    EXPECT_FLOAT_EQ(shell::glassFixed(10), osd.depth);
    EXPECT_EQ(bubble.profile, osd.profile);
    const render::GlassParams panel = shell::componentGlass(ShellComponent::MenubarPanel, bubble, false);
    EXPECT_FLOAT_EQ(shell::glassFixed(24), panel.depth);
    EXPECT_FLOAT_EQ(shell::glassFixed(4), panel.profile);
}

TEST_F(ShellStyleTest, TheRimStyleReachesItsComponentsGlass)
{
    const render::GlassParams bubble = shell::popupGlass(1, 1, 1, 0.6);
    ASSERT_EQ(render::GlassRim::Line, bubble.rimStyle);
    shell::setShellStyle(read(R"({"controlcenter": {"material": {"rim": 1, "rim_style": "reflection"}},
                                   "osd": {"material": {"rim": 1, "rim_style": "line"}},
                                   "menubar_panel": {"material": {"rim": 1, "rim_style": "mirror"}}})"));
    EXPECT_EQ(render::GlassRim::Reflection,
              shell::componentGlass(ShellComponent::ControlCenter, bubble, false).rimStyle);
    EXPECT_EQ(render::GlassRim::Line, shell::componentGlass(ShellComponent::Osd, bubble, false).rimStyle);
    EXPECT_EQ(render::GlassRim::Line, shell::componentGlass(ShellComponent::MenubarPanel, bubble, false).rimStyle);
    EXPECT_EQ(render::GlassRim::Line, shell::componentGlass(ShellComponent::DockTooltip, bubble, false).rimStyle);
    // A built-in reflection stays where the look names no style.
    render::GlassParams reflecting = bubble;
    reflecting.rimStyle = render::GlassRim::Reflection;
    EXPECT_EQ(render::GlassRim::Reflection,
              shell::componentGlass(ShellComponent::MenubarPanel, reflecting, false).rimStyle);
    EXPECT_EQ(render::GlassRim::Line, shell::componentGlass(ShellComponent::Osd, reflecting, false).rimStyle);
}

TEST_F(ShellStyleTest, ReduceTransparencyWinsOverThePack)
{
    render::setOpaqueBackdrop(render::Color {0.96f, 0.96f, 0.98f, 1});
    const render::GlassParams bubble = shell::popupGlass(1, 1, 1, 0.6);
    shell::setShellStyle(read(R"({"dock_tooltip": {"material": {"blur": 1, "tint_light": "#FF000080"}, "radius": 6}})"));
    EXPECT_EQ(bubble, shell::componentGlass(ShellComponent::DockTooltip, bubble, false));
    // Corners are not transparency.
    EXPECT_EQ(6, shell::componentRadius(ShellComponent::DockTooltip, 10));
}

TEST_F(ShellStyleTest, AModulesGlassIsTheControlCentersUntilTheLookGivesItsOwn)
{
    const render::GlassParams bubble = shell::popupGlass(1, 1, 1, 0.6);
    EXPECT_EQ(bubble, shell::moduleGlass(bubble, false));

    shell::setShellStyle(read(R"({"controlcenter": {"material": {"saturation": 1.5, "refraction": 30}}})"));
    EXPECT_EQ(shell::componentGlass(ShellComponent::ControlCenter, bubble, false), shell::moduleGlass(bubble, false));

    shell::setShellStyle(read(R"({"controlcenter": {"material": {"saturation": 1.5, "refraction": 30},
                                                    "module": {"refraction": 12, "rim": 0.4,
                                                               "tint_dark": "#10101080"}}})"));
    const render::GlassParams module = shell::moduleGlass(bubble, true);
    EXPECT_FLOAT_EQ(shell::glassFixed(12), module.displacement);
    EXPECT_FLOAT_EQ(shell::glassFixed(0.4), module.rim);
    EXPECT_FLOAT_EQ(shell::glassFixed(1.5), module.saturation);
    EXPECT_NEAR(0x10 / 255.0, module.tintRed, 1.0 / 256);
    // The Control Center's own glass keeps its own.
    EXPECT_FLOAT_EQ(shell::glassFixed(30),
                    shell::componentGlass(ShellComponent::ControlCenter, bubble, true).displacement);
    // In the light the module's tint is the Control Center's still.
    EXPECT_EQ(bubble.tintAlpha, shell::moduleGlass(bubble, false).tintAlpha);

    render::setOpaqueBackdrop(render::Color {0.96f, 0.96f, 0.98f, 1});
    EXPECT_EQ(bubble, shell::moduleGlass(bubble, true));
}
