// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cmath>

#include <gtest/gtest.h>

#include "scene/genie.h"

using namespace cutefish;
using scene::GenieFrame;
using scene::GenieSetup;
using scene::genieDuration;
using scene::genieEnvelope;
using scene::genieFrame;
using scene::genieOverDock;
using scene::genieRise;
using scene::genieRiseMs;

namespace {

const base::RectF kScreen(0, 0, 1920, 1080);

// 800 x 600 at (200, 100); its icon on a bottom dock, near edge at 1020:
// distance 920, no bump.
const base::RectF kWindow(200, 100, 800, 600);
const base::RectF kBottomIcon(560, 1020, 48, 48);
constexpr double kLength = 400;
// The funnel has formed at 0.445 of the length; the slide runs from 0.34 of it.
constexpr double kFunnelMs = 0.445 * kLength;
constexpr double kSlideStartMs = 0.34 * kLength;

// 960 tall: its bottom (1060) is 40 past the icon's near edge, so it rises 40
// while the funnel forms, in the same length as any window.
const base::RectF kTall(200, 100, 800, 960);
constexpr double kTallRise = kFunnelMs;
constexpr double kTallLength = kLength;

// How far the funnel has formed, and a risen window risen, when the slide starts.
const double kFormedAtSlideStart = (1 - std::cos(M_PI * 0.34 / 0.445)) / 2;

GenieSetup setup(const base::RectF &window, const base::RectF &icon, bool restore = false)
{
    GenieSetup s;
    s.frame = window;
    s.drawn = window;
    s.icon = icon;
    s.screen = kScreen;
    s.durationMs = kLength;
    s.gridResolution = 50;
    s.restore = restore;
    return s;
}

base::PointF at(const GenieFrame &frame, int column, int row)
{
    return frame.points[size_t(row) * size_t(frame.columns + 1) + size_t(column)];
}

void expectGridCovers(const GenieFrame &frame, const base::RectF &rect)
{
    ASSERT_EQ(frame.points.size(), size_t((frame.columns + 1) * (frame.rows + 1)));
    for (int row = 0; row <= frame.rows; ++row) {
        for (int column = 0; column <= frame.columns; ++column) {
            const base::PointF p = at(frame, column, row);
            EXPECT_NEAR(p.x(), rect.x() + rect.width() * column / frame.columns, 1e-6) << column << "," << row;
            EXPECT_NEAR(p.y(), rect.y() + rect.height() * row / frame.rows, 1e-6) << column << "," << row;
        }
    }
}

void expectSameFrames(const GenieFrame &a, const GenieFrame &b)
{
    ASSERT_EQ(a.points.size(), b.points.size());
    for (size_t i = 0; i < a.points.size(); ++i) {
        EXPECT_NEAR(a.points[i].x(), b.points[i].x(), 1e-6) << i;
        EXPECT_NEAR(a.points[i].y(), b.points[i].y(), 1e-6) << i;
    }
}

TEST(Genie, GridCellsAreAtMostTheResolution)
{
    const GenieFrame frame = genieFrame(setup(kWindow, kBottomIcon), 0);
    EXPECT_EQ(frame.columns, 16);
    EXPECT_EQ(frame.rows, 12);
}

TEST(Genie, EveryFrameStaysInsideTheEnvelope)
{
    const base::RectF dock(400, 1000, 1000, 80);
    for (const base::RectF &window : {kWindow, kTall}) {
        for (const base::RectF &icon : {kBottomIcon, base::RectF(8, 500, 48, 48)}) {
            for (bool restore : {false, true}) {
                GenieSetup s = setup(window, icon, restore);
                s.drawn = window.adjusted(-64, -64, 64, 64);
                s.dock = dock;
                const base::RectF envelope = genieEnvelope(s, genieRise(s));
                const double length = genieDuration(s);
                for (double t = 0; t <= length; t += length / 64) {
                    for (const base::PointF &p : genieFrame(s, t).points)
                        EXPECT_TRUE(envelope.contains(p)) << p.x() << "," << p.y() << " at " << t;
                }
            }
        }
    }
}

TEST(Genie, TheGridIsCapped)
{
    GenieSetup s = setup(base::RectF(0, 0, 3840, 2100), kBottomIcon);
    s.gridResolution = 1;
    const GenieFrame frame = genieFrame(s, 0);
    EXPECT_EQ(frame.columns, 128);
    EXPECT_EQ(frame.rows, 128);
}

TEST(Genie, ARiseTakesNoLongerThanTheUsualTravel)
{
    EXPECT_NEAR(genieRiseMs(setup(kWindow, kBottomIcon)), 0, 1e-9);
    EXPECT_NEAR(genieDuration(setup(kWindow, kBottomIcon)), kLength, 1e-6);
    EXPECT_NEAR(genieRiseMs(setup(kTall, kBottomIcon)), kTallRise, 1e-6);
    EXPECT_NEAR(genieDuration(setup(kTall, kBottomIcon)), kTallLength, 1e-6);
    expectGridCovers(genieFrame(setup(kWindow, kBottomIcon), kLength), kBottomIcon);
    expectGridCovers(genieFrame(setup(kTall, kBottomIcon), kTallLength), kBottomIcon);
}

TEST(Genie, StartsAsTheWindowClippedAtTheIconsFarEdge)
{
    const GenieFrame frame = genieFrame(setup(kWindow, kBottomIcon), 0);
    expectGridCovers(frame, kWindow);
    ASSERT_TRUE(frame.clip);
    EXPECT_NEAR(frame.clip->top(), 100, 1e-6);
    EXPECT_NEAR(frame.clip->bottom(), 1068, 1e-6);
    EXPECT_NEAR(frame.clip->left(), 200, 1e-6);
    EXPECT_NEAR(frame.clip->right(), 1000, 1e-6);
}

TEST(Genie, TheFunnelFormsBeforeTheWindowSlides)
{
    // Half way through the funnel forming: strength 0.5, no slide. The far
    // edge is untouched; the near edge, 600 / 920 along the path, is pulled
    // ease-in-out-sine 0.73003 * 0.5 = 0.36501 of the way to the icon.
    const GenieFrame frame = genieFrame(setup(kWindow, kBottomIcon), kFunnelMs / 2);
    EXPECT_NEAR(at(frame, 0, 0).x(), 200, 1e-6);
    EXPECT_NEAR(at(frame, 0, 0).y(), 100, 1e-6);
    EXPECT_NEAR(at(frame, 0, frame.rows).x(), 331.41, 0.01);
    EXPECT_NEAR(at(frame, frame.columns, frame.rows).x(), 856.91, 0.01);
    EXPECT_NEAR(at(frame, 0, frame.rows).y(), 700, 1e-6);
}

TEST(Genie, TheWindowIsSqueezedOnceItsNearEdgeReachesTheIconsFarEdge)
{
    // Before then it slides whole: a quarter of the slide's time in, it has
    // moved ease-in-out-sine 0.14645 * 920 = 134.73.
    const GenieSetup s = setup(kWindow, kBottomIcon);
    const double slideMs = kLength - kSlideStartMs;
    const GenieFrame whole = genieFrame(s, kSlideStartMs + slideMs / 4);
    EXPECT_NEAR(at(whole, 0, 0).y(), 234.73, 0.01);
    EXPECT_NEAR(at(whole, 0, whole.rows).y(), 834.73, 0.01);
    // Half way through the slide (460) the top is at 560 and the bottom edge,
    // which would be at 1160, stays on the icon's bottom at the icon's width.
    const GenieFrame frame = genieFrame(s, kSlideStartMs + slideMs / 2);
    EXPECT_NEAR(at(frame, 0, 0).y(), 560, 1e-6);
    EXPECT_NEAR(at(frame, 0, frame.rows).y(), 1068, 1e-6);
    EXPECT_NEAR(at(frame, 0, frame.rows).x(), 560, 1e-6);
    EXPECT_NEAR(at(frame, frame.columns, frame.rows).x(), 608, 1e-6);
    // The rows between are spread evenly.
    EXPECT_NEAR(at(frame, 0, frame.rows * 3 / 4).y(), 560 + 508 * 0.75, 1e-6);
}

TEST(Genie, AWindowOverTheDockRisesAsTheFunnelForms)
{
    // Half way through the funnel forming: risen 20 of 40, unclipped, and the
    // near edge, still past the icon's near edge, half way to the icon's width.
    const GenieFrame frame = genieFrame(setup(kTall, kBottomIcon), kTallRise / 2);
    EXPECT_FALSE(frame.clip);
    EXPECT_NEAR(at(frame, 0, 0).y(), 80, 1e-6);
    EXPECT_NEAR(at(frame, 0, 0).x(), 200, 1e-6);
    EXPECT_NEAR(at(frame, frame.columns, frame.rows).y(), 1040, 1e-6);
    EXPECT_NEAR(at(frame, frame.columns, frame.rows).x(), 804, 1e-6);
}

TEST(Genie, RestoringIsTheMinimizePlayedBackwards)
{
    for (const base::RectF &window : {kWindow, kTall}) {
        const GenieSetup minimize = setup(window, kBottomIcon);
        const GenieSetup restore = setup(window, kBottomIcon, true);
        const double length = genieDuration(restore);
        for (double t : {0.0, 80.0, 200.0, 300.0, length})
            expectSameFrames(genieFrame(restore, t), genieFrame(minimize, length - t));
        expectGridCovers(genieFrame(restore, length), window);
    }
    // The tall window is all out before it has moved down into place.
    const GenieFrame out = genieFrame(setup(kTall, kBottomIcon, true), kTallLength - kSlideStartMs);
    EXPECT_NEAR(at(out, 0, 0).y(), 100 - 40 * kFormedAtSlideStart, 1e-6);
    EXPECT_NEAR(at(out, 0, out.rows).y(), 1060 - 40 * kFormedAtSlideStart, 1e-6);
}

TEST(Genie, ARestoredWindowWidensAsItComesOut)
{
    // The top edge widens as it leaves the dock, while the neck stays pinched.
    const GenieSetup restore = setup(kWindow, kBottomIcon, true);
    const auto width = [](const GenieFrame &f, int row) {
        return at(f, f.columns, row).x() - at(f, 0, row).x();
    };
    const GenieFrame early = genieFrame(restore, kLength * 0.1);
    const GenieFrame out = genieFrame(restore, kLength * 0.3);
    EXPECT_GT(width(out, 0), width(early, 0));
    EXPECT_LT(width(out, out.rows), width(out, 0));
}

TEST(Genie, AWindowOverTheDockRisesClearOfAllOfIt)
{
    // The panel reaches 20 above the icon: the window rises 60, not 40.
    GenieSetup s = setup(kTall, kBottomIcon);
    s.dock = base::RectF(400, 1000, 1000, 80);
    EXPECT_NEAR(genieRise(s), 60, 1e-6);
    const double riseMs = genieRiseMs(s);
    EXPECT_NEAR(at(genieFrame(s, kSlideStartMs), 0, 0).y(), 100 - 60 * kFormedAtSlideStart, 1e-6);
    EXPECT_FALSE(genieOverDock(s, riseMs - 1));
    EXPECT_TRUE(genieOverDock(s, riseMs));
    // A dock gone below the screen leaves only the icon's 40.
    s.dock = base::RectF(400, 1100, 1000, 80);
    EXPECT_NEAR(genieRise(s), 40, 1e-6);
    // Clear of both: no rise.
    s.frame = s.drawn = kWindow;
    EXPECT_NEAR(genieRiseMs(s), 0, 1e-9);
}

TEST(Genie, AGivenRiseWins)
{
    GenieSetup s = setup(kTall, kBottomIcon);
    s.dock = base::RectF(400, 1000, 1000, 80);
    s.bump = 0;
    EXPECT_NEAR(genieRiseMs(s), 0, 1e-9);
    EXPECT_TRUE(genieOverDock(s, 0));
    s.bump = 25;
    EXPECT_NEAR(at(genieFrame(s, kSlideStartMs), 0, 0).y(), 100 - 25 * kFormedAtSlideStart, 1e-6);
}

TEST(Genie, AWindowUnderTheDockGoesOverItOnlyToPourInOrOut)
{
    const GenieSetup clear = setup(kWindow, kBottomIcon);
    for (double t : {0.0, 100.0, 300.0, kLength})
        EXPECT_TRUE(genieOverDock(clear, t)) << t;

    const GenieSetup minimize = setup(kTall, kBottomIcon);
    EXPECT_FALSE(genieOverDock(minimize, 0));
    EXPECT_FALSE(genieOverDock(minimize, kTallRise - 1));
    EXPECT_TRUE(genieOverDock(minimize, kTallRise));
    EXPECT_TRUE(genieOverDock(minimize, kTallLength));

    // Restoring: over it until only the move down into place is left.
    const GenieSetup restore = setup(kTall, kBottomIcon, true);
    EXPECT_TRUE(genieOverDock(restore, 0));
    EXPECT_TRUE(genieOverDock(restore, kTallLength - kTallRise - 1));
    EXPECT_FALSE(genieOverDock(restore, kTallLength - kTallRise + 1));
    EXPECT_FALSE(genieOverDock(restore, kTallLength));
}

TEST(Genie, TheDocksEdgeIsTheScreenEdgeNearestTheIcon)
{
    // On a left dock the window's far (right) edge ends on the icon's near
    // (right) edge, spanning the icon's height.
    const base::RectF icon(8, 500, 48, 48);
    const GenieFrame frame = genieFrame(setup(kWindow, icon), kLength);
    for (int row = 0; row <= frame.rows; ++row) {
        EXPECT_NEAR(at(frame, frame.columns, row).x(), 56, 1e-6);
        EXPECT_NEAR(at(frame, frame.columns, row).y(), 500 + 48.0 * row / frame.rows, 1e-6);
    }
    EXPECT_NEAR(frame.clip->left(), 8, 1e-6);
}

TEST(Genie, TheShadowFollowsTheFramesGeometry)
{
    // The drawn extent is 20 larger on every side, in cells of 20, so grid
    // point (1, 1) is the frame's top-left corner.
    GenieSetup s = setup(kWindow, kBottomIcon);
    s.drawn = base::RectF(180, 80, 840, 640);
    s.gridResolution = 20;
    const GenieFrame frame = genieFrame(s, kLength);
    EXPECT_NEAR(at(frame, 1, 1).x(), 560, 1e-6);
    EXPECT_NEAR(at(frame, 1, 1).y(), 1020, 1e-6);
    EXPECT_NEAR(frame.clip->top(), 80, 1e-6);
}

} // namespace

// A window opening over the dock comes out risen clear of it, its shadow with it, and settles
// behind the dock as the funnel opens; its shadow must not hang down to the bottom of the thumbnail.
TEST(Genie, AWindowOpeningOverTheDockRisesClearOfItShadowAndAll)
{
    using namespace cutefish;
    scene::GenieSetup setup;
    setup.restore = true;
    setup.frame = base::RectF(485, 263, 2091, 1469);
    setup.drawn = setup.frame.adjusted(-26, -23, 26, 29);
    setup.icon = base::RectF(1700, 1615, 107, 77);
    setup.screen = base::RectF(0, 0, 3072, 1728);
    setup.dock = base::RectF(0, 1632, 3072, 96);
    const double rise = scene::genieRise(setup);
    ASSERT_DOUBLE_EQ(setup.frame.bottom() - setup.icon.top(), rise);

    // All out, when the slide of the minimize would start.
    const double allOut = scene::genieDuration(setup) * (1 - 0.34);
    const scene::GenieFrame frame = scene::genieFrame(setup, allOut);
    double bottom = -1e9;
    for (const base::PointF &point : frame.points)
        bottom = std::max(bottom, point.y());
    EXPECT_NEAR(setup.drawn.bottom() - rise * kFormedAtSlideStart, bottom, 0.5);
}
