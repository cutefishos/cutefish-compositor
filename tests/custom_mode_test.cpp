// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include <cstdlib>

#include "backend/drm/drm_custom_mode.h"
#include "backend/drm/drm_selection.h"
#include "display/custom_mode.h"

using namespace cutefish;

TEST(CustomModeSpec, ParsesSizesWithAndWithoutRates)
{
    EXPECT_EQ(display::parseCustomModeSpec("1920x1200"),
              (display::CustomModeSpec {1920, 1200, 60000}));
    EXPECT_EQ(display::parseCustomModeSpec("1920x1200@60"),
              (display::CustomModeSpec {1920, 1200, 60000}));
    EXPECT_EQ(display::parseCustomModeSpec("2560x1440@144"),
              (display::CustomModeSpec {2560, 1440, 144000}));
    EXPECT_EQ(display::parseCustomModeSpec("1920x1080@59.94"),
              (display::CustomModeSpec {1920, 1080, 59940}));
    EXPECT_EQ(display::parseCustomModeSpec(" 1366X768@59.9 "),
              (display::CustomModeSpec {1366, 768, 59900}));
}

TEST(CustomModeSpec, RejectsMalformedSpecs)
{
    for (const char *text : {"", "1920", "1920x", "x1080", "1920x1080@", "1920x1080@0",
                             "1920x1080@60junk", "1920x1080@60.1234", "1920x1080@.60",
                             "-1920x1080", "1920xx1080", "8x8", "20000x1080", "1920x1080@2000"})
        EXPECT_FALSE(display::parseCustomModeSpec(text).has_value()) << text;
}

TEST(CustomModeSpec, ListsSkipBadEntriesAndKeepGoodOnes)
{
    EXPECT_EQ(display::parseCustomModeSpecs("1920x1200@60, nonsense; 2560x1440 1024x768@75"),
              (std::vector<display::CustomModeSpec> {{1920, 1200, 60000},
                                                     {2560, 1440, 60000},
                                                     {1024, 768, 75000}}));
    EXPECT_TRUE(display::parseCustomModeSpecs("").empty());
}

TEST(CustomModeSpec, EnvironmentVariableSuppliesTheList)
{
    const char *previous = std::getenv("CUTEFISH_CUSTOM_MODES");
    const std::string saved = previous ? previous : "";
    setenv("CUTEFISH_CUSTOM_MODES", "1920x1200@60,bogus", 1);
    EXPECT_EQ(display::customModeSpecsFromEnvironment(),
              (std::vector<display::CustomModeSpec> {{1920, 1200, 60000}}));
    if (previous)
        setenv("CUTEFISH_CUSTOM_MODES", saved.c_str(), 1);
    else
        unsetenv("CUTEFISH_CUSTOM_MODES");
}

TEST(CustomModeGeneration, MatchesCvtReducedBlankingFor1080p60)
{
    // The mode `cvt -r 1920 1080 60` prints, down to the 138.50 MHz clock.
    const auto mode = display::makeCustomDisplayMode(1920, 1080, 60000);
    ASSERT_TRUE(mode.has_value());
    EXPECT_EQ(mode->pixelSize, base::Size(1920, 1080));
    EXPECT_EQ(mode->horizontalTotal, 2080);
    EXPECT_EQ(mode->verticalTotal, 1111);
    EXPECT_EQ(mode->pixelClockKHz, 138500);
    EXPECT_EQ(mode->flags,
              display::kModeFlagPositiveHsync | display::kModeFlagNegativeVsync);
    EXPECT_EQ(mode->name, "1920x1080@60");
    EXPECT_FALSE(mode->preferred);
    // The clock step costs the last fraction of a hertz, as for EDID modes.
    EXPECT_NEAR(mode->refreshMilliHz, 60000, 200);
    EXPECT_TRUE(display::isWellFormedCustomMode(*mode));
}

TEST(CustomModeGeneration, KeepsOddSizesAndNamesFractionalRates)
{
    const auto laptop = display::makeCustomDisplayMode(1366, 768, 60000);
    ASSERT_TRUE(laptop.has_value());
    EXPECT_EQ(laptop->pixelSize, base::Size(1366, 768));
    EXPECT_EQ(laptop->horizontalTotal, 1526);

    const auto video = display::makeCustomDisplayMode(1920, 1080, 59940);
    ASSERT_TRUE(video.has_value());
    EXPECT_EQ(video->name, "1920x1080@59.94");
}

TEST(CustomModeGeneration, HighRefreshStaysWithinItsRequest)
{
    const auto mode = display::makeCustomDisplayMode(2560, 1440, 144000);
    ASSERT_TRUE(mode.has_value());
    EXPECT_EQ(mode->horizontalTotal, 2720);
    EXPECT_EQ(mode->verticalTotal, 1543);
    EXPECT_EQ(mode->pixelClockKHz % 250, 0);
    EXPECT_NEAR(mode->refreshMilliHz, 144000, 1440);
    EXPECT_TRUE(display::isWellFormedCustomMode(*mode));
}

TEST(CustomModeGeneration, DefaultsToSixtyHertzAndRejectsTheAbsurd)
{
    const auto mode = display::makeCustomDisplayMode(1680, 1050);
    ASSERT_TRUE(mode.has_value());
    EXPECT_NEAR(mode->refreshMilliHz, 60000, 600);
    EXPECT_FALSE(display::makeCustomDisplayMode(0, 1080).has_value());
    EXPECT_FALSE(display::makeCustomDisplayMode(1920, 1080, 9000).has_value());
    EXPECT_FALSE(display::makeCustomDisplayMode(16384, 16384, 60000).has_value());
}

TEST(CustomModeWellFormed, RejectsInconsistentAndInterlacedModes)
{
    auto mode = *display::makeCustomDisplayMode(1920, 1080, 60000);
    auto inconsistent = mode;
    inconsistent.refreshMilliHz = 30000;
    EXPECT_FALSE(display::isWellFormedCustomMode(inconsistent));

    auto interlaced = mode;
    interlaced.flags |= display::kModeFlagInterlace;
    EXPECT_FALSE(display::isWellFormedCustomMode(interlaced));

    auto noBlanking = mode;
    noBlanking.horizontalTotal = noBlanking.pixelSize.width();
    noBlanking.verticalTotal = noBlanking.pixelSize.height();
    EXPECT_FALSE(display::isWellFormedCustomMode(noBlanking));

    auto oversized = mode;
    oversized.pixelSize = {20000, 1080};
    oversized.horizontalTotal = 20160;
    oversized.pixelClockKHz = 20160 * mode.verticalTotal * 60 / 1000;
    EXPECT_FALSE(display::isWellFormedCustomMode(oversized));
}

TEST(DrmCustomMode, SyncPulsesFollowReducedBlanking)
{
    const auto mode = backend::makeCustomDrmMode(1920, 1080, 60000);
    ASSERT_TRUE(mode.has_value());
    EXPECT_EQ(mode->hdisplay, 1920);
    EXPECT_EQ(mode->hsync_start, 1968);
    EXPECT_EQ(mode->hsync_end, 2000);
    EXPECT_EQ(mode->htotal, 2080);
    EXPECT_EQ(mode->vdisplay, 1080);
    EXPECT_EQ(mode->vsync_start, 1083);
    EXPECT_EQ(mode->vsync_end, 1088);
    EXPECT_EQ(mode->vtotal, 1111);
    EXPECT_EQ(mode->clock, 138500);
    EXPECT_EQ(mode->vrefresh, 60);
    EXPECT_EQ(mode->flags, DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC);
    EXPECT_EQ(std::string(mode->name), "1920x1080");
#ifdef DRM_MODE_TYPE_USERDEF
    EXPECT_TRUE(mode->type & DRM_MODE_TYPE_USERDEF);
#endif
    EXPECT_NEAR(backend::refreshRate(*mode), 60.0, 0.5);
}

TEST(DrmCustomMode, VsyncWidthComesFromTheAspectRatio)
{
    const auto width = [](int w, int h) {
        const auto mode = backend::makeCustomDrmMode(w, h, 60000);
        return mode ? int(mode->vsync_end) - mode->vsync_start : -1;
    };
    EXPECT_EQ(width(1024, 768), 4);
    EXPECT_EQ(width(1920, 1080), 5);
    EXPECT_EQ(width(1680, 1050), 6);
    EXPECT_EQ(width(1280, 1024), 7);
    EXPECT_EQ(width(2560, 1080), 10);
}

TEST(DrmCustomMode, GeneratedModesAppendOnce)
{
    std::vector<drmModeModeInfo> modes;
    backend::appendCustomModes(modes, {{1920, 1200, 60000}, {1920, 1200, 60000}, {4, 4, 60000}});
    ASSERT_EQ(modes.size(), 1u);
    EXPECT_EQ(modes.front().hdisplay, 1920);
    EXPECT_EQ(modes.front().vdisplay, 1200);

    // Rebuilding from the DisplayMode round-trips the same timing.
    const auto generated = display::makeCustomDisplayMode(1920, 1200, 60000);
    ASSERT_TRUE(generated.has_value());
    const auto rebuilt = backend::drmModeFromDisplayMode(*generated);
    ASSERT_TRUE(rebuilt.has_value());
    EXPECT_EQ(rebuilt->clock, modes.front().clock);
    EXPECT_EQ(rebuilt->htotal, modes.front().htotal);
    EXPECT_EQ(rebuilt->vtotal, modes.front().vtotal);
}
