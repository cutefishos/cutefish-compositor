// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/shell_surface_unittest.cc
//           chromium/src/components/exo/xdg_shell_surface_unittest.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "shell_surface_test_fixture.h"

namespace {

display::DisplayId displayId(const char *value)
{
    return display::DisplayId(value);
}

display::DisplaySnapshot physicalDisplay(const char *name, base::Size size)
{
    display::DisplaySnapshot result;
    result.sessionId = displayId(name);
    result.persistentKey = "edid-" + std::string(name);
    result.portKey = "port-" + std::string(name);
    result.connectorName = name;
    result.devicePath = "/dev/dri/card0";
    result.physicalSizeMm = {600, 340};
    result.modes = {{size, 60000, 148500, size.width() + 100, size.height() + 50, 0, "mode", true}};
    result.currentMode = result.modes.front();
    return result;
}

display::LogicalDisplay logicalDisplay(const char *name, base::Rect bounds, bool primary)
{
    return {displayId(name),
            {displayId(name)},
            "Cutefish-" + std::string(name),
            bounds,
            bounds.adjusted(0, 24, 0, 0),
            {},
            display::DisplayRotation::Normal,
            primary};
}

const base::Rect kPrimary(0, 0, 1000, 800);
const base::Rect kSecondary(1000, 0, 800, 600);
const base::Rect kPrimaryWorkArea(0, 24, 1000, 776);
const base::Rect kSecondaryWorkArea(1000, 24, 800, 576);

} // namespace

class MultiDisplayShellSurfaceTest : public ShellSurfaceTest
{
protected:
    display::DisplayManager displays;

    void SetUp() override
    {
        ShellSurfaceTest::SetUp();
        ASSERT_TRUE(displays.installHardware(
                {"instance",
                 "seat0",
                 1,
                 {physicalDisplay("a", {1000, 800}), physicalDisplay("b", {800, 600})}}));
        ASSERT_TRUE(displays.installApplied(
                {"instance",
                 1,
                 1,
                 {},
                 {logicalDisplay("a", kPrimary, true), logicalDisplay("b", kSecondary, false)},
                 {{displayId("b"), displayId("a"), display::LayoutEdge::Right, 0}}}));
        manager.setDisplayManager(&displays);
    }

    void TearDown() override
    {
        ShellSurfaceTest::TearDown();
        manager.setDisplayManager(nullptr);
    }

    void apply(std::vector<display::LogicalDisplay> logical)
    {
        std::vector<display::DisplayPlacement> placements;
        if (logical.size() > 1) {
            const bool left = logical[1].bounds.x() < logical[0].bounds.x();
            placements.push_back({logical[1].id, logical[0].id,
                                  left ? display::LayoutEdge::Left : display::LayoutEdge::Right, 0});
        }
        ASSERT_TRUE(displays.installApplied({"instance", 1, ++revision, {}, std::move(logical), placements}));
    }

    void unplugSecondary() { apply({logicalDisplay("a", kPrimary, true)}); }
    void replugSecondary()
    {
        apply({logicalDisplay("a", kPrimary, true), logicalDisplay("b", kSecondary, false)});
    }

    uint64_t revision = 1;

    void pointerAt(const base::PointF &location) { seat.onPointerMotion(input::Timestamp(), location); }

    ShellSurface *mapApp(const std::string &applicationId, const base::Size &size,
                         Recorder **recorderOut = nullptr)
    {
        Recorder *recorder = nullptr;
        ShellSurface *shell = makeShell(&recorder);
        shell->setToplevel();
        shell->setApplicationId(applicationId);
        shell->rootSurface()->commit();
        EXPECT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
        attach(shell->rootSurface(), size);
        shell->rootSurface()->commit();
        compositor.updateTextures(renderer);
        if (recorderOut)
            *recorderOut = recorder;
        return shell;
    }
};

TEST_F(MultiDisplayShellSurfaceTest, TheActiveApplicationWindowDecidesTheOutput)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *files = mapApp("files", base::Size(300, 200));
    files->window()->setBounds(base::Rect(1100, 100, 300, 200));
    files->window()->maximize();
    ASSERT_TRUE(files->window()->isActive());
    ASSERT_EQ(kSecondaryWorkArea, files->window()->bounds());

    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();
    shell->setApplicationId("files");
    shell->maximize();
    shell->rootSurface()->commit();
    ASSERT_EQ(1u, recorder->configures.size());
    EXPECT_EQ(WindowStateType::Maximized, recorder->configures.back().stateType);
    EXPECT_EQ(kSecondaryWorkArea.size(), recorder->configures.back().size);
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), kSecondaryWorkArea.size());
    shell->rootSurface()->commit();
    EXPECT_EQ(kSecondaryWorkArea, shell->window()->bounds());

    ShellSurface *terminal = mapApp("terminal", base::Size(200, 100));
    EXPECT_TRUE(kSecondaryWorkArea.contains(terminal->window()->bounds()));
    EXPECT_EQ(centerPixel(kSecondaryWorkArea), centerPixel(terminal->window()->bounds()));
}

TEST_F(MultiDisplayShellSurfaceTest, WithoutAnActiveWindowThePointerThenThePrimaryDecides)
{
    pointerAt(base::PointF(1400, 300));
    ShellSurface *first = mapApp("files", base::Size(200, 100));
    EXPECT_EQ(base::Rect(1300, 262, 200, 100), first->window()->bounds());

    manager.activation()->activate(nullptr);
    pointerAt(base::PointF(-500, -500));
    ShellSurface *second = mapApp("terminal", base::Size(200, 100));
    EXPECT_EQ(base::Rect(400, 362, 200, 100), second->window()->bounds());
}

TEST_F(MultiDisplayShellSurfaceTest, TheCascadeStaysOnTheChosenOutput)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *onPrimary = mapApp("files", base::Size(200, 100));
    ShellSurface *onSecondary = mapApp("files", base::Size(200, 100));
    onSecondary->window()->setBounds(base::Rect(1100, 100, 200, 100));
    ASSERT_TRUE(onSecondary->window()->isActive());

    ShellSurface *next = mapApp("files", base::Size(200, 100));
    EXPECT_EQ(base::Rect(1132, 132, 200, 100), next->window()->bounds());
    EXPECT_NE(onPrimary->window()->bounds().topLeft() + base::Point(32, 32),
              next->window()->bounds().topLeft());
}

TEST_F(MultiDisplayShellSurfaceTest, ADialogFollowsItsParentsOutput)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *parent = mapApp("files", base::Size(400, 300));
    parent->window()->setBounds(base::Rect(1200, 100, 400, 300));
    manager.activation()->activate(nullptr);
    ShellSurface *other = mapApp("terminal", base::Size(200, 100));
    ASSERT_TRUE(other->window()->isActive());
    ASSERT_TRUE(kPrimary.contains(other->window()->bounds()));

    Recorder *recorder = nullptr;
    ShellSurface *dialog = makeShell(&recorder);
    dialog->setToplevel();
    dialog->setApplicationId("files");
    ASSERT_TRUE(dialog->setTransientParent(parent));
    dialog->rootSurface()->commit();
    ASSERT_TRUE(dialog->acknowledgeConfigure(recorder->serials.back()));
    attach(dialog->rootSurface(), base::Size(100, 80));
    dialog->rootSurface()->commit();
    EXPECT_EQ(base::Rect(1350, 210, 100, 80), dialog->window()->bounds());
}

TEST_F(MultiDisplayShellSurfaceTest, LeavingFullscreenOnAnotherOutputRestoresTheOldBounds)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *shell = mapApp("video", base::Size(400, 300));
    const base::Rect normal = shell->window()->bounds();
    ASSERT_TRUE(kPrimary.contains(normal));

    shell->setFullscreenOutput("Cutefish-b");
    shell->setFullscreen(true);
    EXPECT_EQ(kSecondary, shell->window()->bounds());
    shell->setFullscreen(false);
    EXPECT_EQ(normal, shell->window()->bounds());
}

TEST_F(MultiDisplayShellSurfaceTest, FullscreenWithoutAnOutputStaysOnTheWindowsOutput)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *shell = mapApp("video", base::Size(400, 300));
    ASSERT_TRUE(kPrimary.contains(shell->window()->bounds()));

    shell->setFullscreenOutput("Cutefish-b");
    shell->setFullscreen(true);
    EXPECT_EQ(kSecondary, shell->window()->bounds());
    shell->setFullscreen(false);
    ASSERT_TRUE(kPrimary.contains(shell->window()->bounds()));

    // xdg_toplevel.set_fullscreen with a null output names none.
    shell->setFullscreen(true);
    EXPECT_EQ(kPrimary, shell->window()->bounds());
}

TEST_F(MultiDisplayShellSurfaceTest, AMoveRequestPlacesAWindowOnAnotherDisplay)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *shell = mapApp("files", base::Size(200, 100));
    shell->window()->requestBounds(base::Rect(1400, 300, 200, 100));
    EXPECT_EQ(base::Rect(1400, 300, 200, 100), shell->window()->bounds());
}

TEST_F(MultiDisplayShellSurfaceTest, AWindowCanBeDraggedOntoAnotherDisplay)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *shell = mapApp("files", base::Size(200, 100));
    Window *window = shell->window();
    window->requestBounds(base::Rect(100, 100, 200, 100));
    ASSERT_TRUE(manager.eventHandler()->beginMove(window, base::PointF(200, 110)));
    manager.eventHandler()->onPointerMotion(base::PointF(900, 210));
    manager.eventHandler()->onPointerMotion(base::PointF(1500, 310));
    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Success);
    EXPECT_EQ(base::Rect(1400, 300, 200, 100), window->bounds());
}

TEST_F(MultiDisplayShellSurfaceTest, ARemovedDisplaysWindowsMoveToThePrimaryInProportion)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *normal = mapApp("files", base::Size(400, 300));
    normal->window()->setBounds(base::Rect(1400, 300, 400, 300));
    ShellSurface *maximized = mapApp("terminal", base::Size(400, 300));
    maximized->window()->setBounds(base::Rect(1700, 150, 400, 300));
    maximized->window()->maximize();
    ASSERT_EQ(kSecondaryWorkArea, maximized->window()->bounds());

    ASSERT_TRUE(displays.installApplied(
            {"instance", 1, 2, {}, {logicalDisplay("a", kPrimary, true)}, {}}));
    EXPECT_EQ(base::Rect(500, 400, 400, 300), normal->window()->bounds());
    EXPECT_EQ(kPrimaryWorkArea, maximized->window()->bounds());

    maximized->window()->restore();
    EXPECT_EQ(base::Rect(600, 200, 400, 300), maximized->window()->bounds());
}

TEST_F(MultiDisplayShellSurfaceTest, AWindowReturnsWhenItsRemovedDisplayComesBack)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *onSecondary = mapApp("files", base::Size(400, 300));
    onSecondary->window()->setBounds(base::Rect(1400, 300, 400, 300));
    ShellSurface *onPrimary = mapApp("terminal", base::Size(200, 100));
    onPrimary->window()->setBounds(base::Rect(100, 100, 200, 100));

    ASSERT_TRUE(displays.installApplied(
            {"instance", 1, 2, {}, {logicalDisplay("a", kPrimary, true)}, {}}));
    EXPECT_EQ(base::Rect(500, 400, 400, 300), onSecondary->window()->bounds());

    ASSERT_TRUE(displays.installApplied(
            {"instance",
             1,
             3,
             {},
             {logicalDisplay("a", kPrimary, true), logicalDisplay("b", kSecondary, false)},
             {{displayId("b"), displayId("a"), display::LayoutEdge::Right, 0}}}));
    EXPECT_EQ(base::Rect(1400, 300, 400, 300), onSecondary->window()->bounds());
    EXPECT_EQ(base::Rect(100, 100, 200, 100), onPrimary->window()->bounds());
}

TEST_F(MultiDisplayShellSurfaceTest, AWindowTheUserMovedStaysPutWhenTheDisplayComesBack)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *window = mapApp("files", base::Size(400, 300));
    window->window()->setBounds(base::Rect(1400, 300, 400, 300));

    ASSERT_TRUE(displays.installApplied(
            {"instance", 1, 2, {}, {logicalDisplay("a", kPrimary, true)}, {}}));
    window->window()->setBounds(base::Rect(50, 60, 400, 300));

    ASSERT_TRUE(displays.installApplied(
            {"instance",
             1,
             3,
             {},
             {logicalDisplay("a", kPrimary, true), logicalDisplay("b", kSecondary, false)},
             {{displayId("b"), displayId("a"), display::LayoutEdge::Right, 0}}}));
    EXPECT_EQ(base::Rect(50, 60, 400, 300), window->window()->bounds());
}

TEST_F(MultiDisplayShellSurfaceTest, AWindowReturnsToAPrimaryDisplayThatComesBack)
{
    // The primary is always at the origin, so the laptop's display moves with each change.
    const base::Rect external(0, 0, 800, 600);
    const base::Rect laptopBeside(800, 0, 1000, 800);
    apply({logicalDisplay("b", external, true), logicalDisplay("a", laptopBeside, false)});
    pointerAt(base::PointF(100, 100));
    ShellSurface *onExternal = mapApp("files", base::Size(400, 300));
    onExternal->window()->setBounds(base::Rect(300, 200, 400, 300));
    ShellSurface *onLaptop = mapApp("terminal", base::Size(200, 100));
    onLaptop->window()->setBounds(base::Rect(900, 100, 200, 100));

    unplugSecondary();
    EXPECT_TRUE(kPrimary.contains(onExternal->window()->bounds()));
    EXPECT_EQ(base::Rect(100, 100, 200, 100), onLaptop->window()->bounds());

    apply({logicalDisplay("b", external, true), logicalDisplay("a", laptopBeside, false)});
    EXPECT_EQ(base::Rect(300, 200, 400, 300), onExternal->window()->bounds());
    EXPECT_EQ(base::Rect(900, 100, 200, 100), onLaptop->window()->bounds());
}

TEST_F(MultiDisplayShellSurfaceTest, AWindowReturnsToADisplayThatComesBackElsewhere)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *shell = mapApp("files", base::Size(400, 300));
    shell->window()->setBounds(base::Rect(1300, 200, 400, 300));

    unplugSecondary();
    apply({logicalDisplay("a", kPrimary, true), logicalDisplay("b", base::Rect(-800, 0, 800, 600), false)});
    EXPECT_EQ(base::Rect(-500, 200, 400, 300), shell->window()->bounds());
}

TEST_F(MultiDisplayShellSurfaceTest, AWindowFitsADisplayThatComesBackSmaller)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *shell = mapApp("files", base::Size(400, 300));
    shell->window()->setBounds(base::Rect(1390, 290, 400, 300));

    unplugSecondary();
    const base::Rect smaller(1000, 0, 640, 480);
    apply({logicalDisplay("a", kPrimary, true), logicalDisplay("b", smaller, false)});
    EXPECT_EQ(base::Rect(1240, 180, 400, 300), shell->window()->bounds());
}

TEST_F(MultiDisplayShellSurfaceTest, MaximizedSnappedAndFullscreenWindowsReturnInTheirState)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *maximized = mapApp("files", base::Size(400, 300));
    maximized->window()->setBounds(base::Rect(1300, 200, 400, 300));
    maximized->window()->maximize();
    ShellSurface *snapped = mapApp("terminal", base::Size(200, 100));
    snapped->window()->setBounds(base::Rect(1100, 100, 200, 100));
    snapped->window()->snapSecondary();
    const base::Rect snappedBounds = snapped->window()->bounds();
    ASSERT_TRUE(kSecondary.contains(snappedBounds));
    ShellSurface *fullscreen = mapApp("video", base::Size(200, 100));
    fullscreen->window()->setBounds(base::Rect(1200, 100, 200, 100));
    fullscreen->setFullscreen(true);
    ASSERT_EQ(kSecondary, fullscreen->window()->bounds());

    unplugSecondary();
    EXPECT_EQ(kPrimaryWorkArea, maximized->window()->bounds());
    EXPECT_EQ(kPrimary, fullscreen->window()->bounds());

    replugSecondary();
    EXPECT_EQ(WindowStateType::Maximized, maximized->window()->stateType());
    EXPECT_EQ(kSecondaryWorkArea, maximized->window()->bounds());
    EXPECT_EQ(WindowStateType::SecondarySnapped, snapped->window()->stateType());
    EXPECT_EQ(snappedBounds, snapped->window()->bounds());
    EXPECT_EQ(WindowStateType::Fullscreen, fullscreen->window()->stateType());
    EXPECT_EQ(kSecondary, fullscreen->window()->bounds());

    maximized->window()->restore();
    EXPECT_EQ(base::Rect(1300, 200, 400, 300), maximized->window()->bounds());
}

TEST_F(MultiDisplayShellSurfaceTest, AWindowMinimizedMeanwhileReturnsToItsDisplay)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *shell = mapApp("files", base::Size(400, 300));
    shell->window()->setBounds(base::Rect(1300, 200, 400, 300));

    unplugSecondary();
    shell->window()->minimize();
    replugSecondary();
    EXPECT_TRUE(shell->window()->state()->isMinimized());
    shell->window()->restore();
    EXPECT_EQ(base::Rect(1300, 200, 400, 300), shell->window()->bounds());
}

TEST_F(MultiDisplayShellSurfaceTest, AWindowTheUserMaximizedMeanwhileStaysPut)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *shell = mapApp("files", base::Size(400, 300));
    shell->window()->setBounds(base::Rect(1300, 200, 400, 300));

    unplugSecondary();
    shell->window()->maximize();
    replugSecondary();
    EXPECT_EQ(kPrimaryWorkArea, shell->window()->bounds());
}

TEST_F(MultiDisplayShellSurfaceTest, AWorkAreaChangeMeanwhileDoesNotKeepAWindowFromReturning)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *maximized = mapApp("files", base::Size(400, 300));
    maximized->window()->setBounds(base::Rect(1300, 200, 400, 300));
    maximized->window()->maximize();

    unplugSecondary();
    // As a dock on the left does when it follows the primary display.
    int dock = 0;
    manager.setExclusiveZone(&dock, ScreenEdge::Left, 60, "Cutefish-a");
    ASSERT_EQ(60, maximized->window()->bounds().x());

    replugSecondary();
    EXPECT_EQ(kSecondaryWorkArea, maximized->window()->bounds());
    manager.clearExclusiveZone(&dock);
}

TEST_F(MultiDisplayShellSurfaceTest, AWindowClosedMeanwhileIsForgotten)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *closed = mapApp("files", base::Size(400, 300));
    closed->window()->setBounds(base::Rect(1300, 200, 400, 300));
    ShellSurface *kept = mapApp("terminal", base::Size(200, 100));
    kept->window()->setBounds(base::Rect(1100, 100, 200, 100));

    unplugSecondary();
    manager.destroyWindow(closed->window());
    replugSecondary();
    EXPECT_EQ(base::Rect(1100, 100, 200, 100), kept->window()->bounds());
}

TEST_F(MultiDisplayShellSurfaceTest, AWindowReturnsEachTimeItsDisplayComesBack)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *shell = mapApp("files", base::Size(400, 300));
    shell->window()->setBounds(base::Rect(1300, 200, 400, 300));
    for (int i = 0; i < 2; ++i) {
        unplugSecondary();
        EXPECT_TRUE(kPrimary.contains(shell->window()->bounds()));
        replugSecondary();
        EXPECT_EQ(base::Rect(1300, 200, 400, 300), shell->window()->bounds());
    }
}

TEST_F(MultiDisplayShellSurfaceTest, WindowsStayOnTheirDisplayWhenThePrimaryChanges)
{
    pointerAt(base::PointF(100, 100));
    ShellSurface *onPrimary = mapApp("files", base::Size(400, 300));
    onPrimary->window()->setBounds(base::Rect(100, 100, 400, 300));
    ShellSurface *onSecondary = mapApp("terminal", base::Size(200, 100));
    onSecondary->window()->setBounds(base::Rect(1100, 200, 200, 100));

    ASSERT_TRUE(displays.installApplied(
            {"instance",
             1,
             2,
             {},
             {logicalDisplay("a", base::Rect(-1000, 0, 1000, 800), false),
              logicalDisplay("b", base::Rect(0, 0, 800, 600), true)},
             {{displayId("a"), displayId("b"), display::LayoutEdge::Left, 0}}}));
    EXPECT_EQ(base::Rect(-900, 100, 400, 300), onPrimary->window()->bounds());
    EXPECT_EQ(base::Rect(100, 200, 200, 100), onSecondary->window()->bounds());
}
