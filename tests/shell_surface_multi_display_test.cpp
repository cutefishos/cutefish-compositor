// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/shell_surface_unittest.cc
//           chromium/src/components/exo/xdg_shell_surface_unittest.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "shell_surface_test_fixture.h"

#include "scene/overview_node.h"
#include "wm/desks/desk.h"
#include "wm/desks/desks_controller.h"
#include "wm/overview/overview_controller.h"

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

TEST_F(MultiDisplayShellSurfaceTest, SwitchingAnIndependentDeskKeepsTheOtherDisplayAndItsFocus)
{
    pointerAt(base::PointF(100, 100));
    Window *files = mapApp("files", base::Size(200, 100))->window();
    Window *terminal = mapApp("terminal", base::Size(200, 100))->window();
    terminal->requestBounds(base::Rect(1250, 100, 200, 100));
    manager.activation()->activate(terminal);

    auto *desks = manager.desks();
    desks->setIndependent(true);
    ASSERT_NE(nullptr, terminal->node());
    EXPECT_TRUE(terminal->node()->absolutePaintBounds().intersects(terminal->bounds()));
    const auto *secondaryDesk = desks->deskOf(terminal);
    auto *other = desks->newDesk(wm::DesksCreationRemovalSource::Button, {}, kPrimary);
    ASSERT_NE(nullptr, other);
    ASSERT_EQ(1u, desks->desksForOutput(kSecondary).size());

    desks->activateDesk(other, wm::DesksSwitchSource::MiniViewButton);
    EXPECT_TRUE(files->isDeskHidden());
    EXPECT_FALSE(terminal->isDeskHidden());
    EXPECT_EQ(secondaryDesk, desks->deskOf(terminal));
    EXPECT_EQ(terminal, manager.activation()->activeWindow());

    desks->activateDesk(desks->deskOf(files), wm::DesksSwitchSource::MiniViewButton);
    manager.activation()->activate(files);
    desks->activateDesk(other, wm::DesksSwitchSource::MiniViewButton);
    EXPECT_TRUE(files->isDeskHidden());
    EXPECT_FALSE(terminal->isDeskHidden());
    EXPECT_EQ(nullptr, manager.activation()->activeWindow());

    desks->setIndependent(false);
    EXPECT_EQ(desks->deskOf(files), desks->deskOf(terminal));
}


class MultiDisplayOverviewDropTest : public MultiDisplayShellSurfaceTest
{
protected:
    OverviewController *overview = manager.overview();

    void SetUp() override
    {
        MultiDisplayShellSurfaceTest::SetUp();
        auto *node = static_cast<scene::OverviewNode *>(
                surfaceContainer->addChild(std::make_unique<scene::OverviewNode>()));
        auto *bar = static_cast<scene::OverviewDeskBarNode *>(
                surfaceContainer->addChild(std::make_unique<scene::OverviewDeskBarNode>(node)));
        manager.setDeskOverlays({node, bar});
        overview->setNodes(node, bar);
    }

    void TearDown() override
    {
        overview->exitImmediately();
        MultiDisplayShellSurfaceTest::TearDown();
    }

    void dragWindowTo(Window *window, const base::PointF &destination)
    {
        const auto &items = overview->items();
        const auto item = std::find_if(items.begin(), items.end(), [window](const auto &candidate) {
            return candidate.window == window;
        });
        ASSERT_NE(items.end(), item);
        const base::PointF from = item->bounds.center();
        const input::Timestamp time {};
        overview->onPointerMotion(time, from);
        overview->onPointerButton(time, from, BTN_LEFT, true);
        overview->onPointerMotion(time, destination);
        overview->onPointerButton(time, destination, BTN_LEFT, false);
    }
};

TEST_F(MultiDisplayOverviewDropTest, DroppingIntoAnotherDisplayUsesItsActiveWorkspace)
{
    auto *desks = manager.desks();
    desks->setIndependent(true);
    Window *window = mapApp("files", {320, 220})->window();
    window->requestBounds({100, 100, 320, 220});
    Desk *primary = desks->deskOf(window);
    Desk *secondary = desks->newDesk(DesksCreationRemovalSource::Button, {}, kSecondary);
    ASSERT_NE(nullptr, secondary);
    desks->activateDesk(secondary, DesksSwitchSource::MiniViewButton);

    ASSERT_TRUE(overview->enter());
    overview->completeTransition();
    dragWindowTo(window, {1350, 320});

    EXPECT_EQ(secondary, desks->deskOf(window));
    EXPECT_EQ(base::Rect(1100, 100, 320, 220), window->bounds());
    EXPECT_TRUE(primary->isActive());
    EXPECT_TRUE(secondary->isActive());
    EXPECT_EQ(OverviewController::State::Shown, overview->state());
    ASSERT_EQ(1u, overview->items().size());
    EXPECT_TRUE(base::RectF(kSecondary).contains(overview->items().front().bounds));
}

TEST_F(MultiDisplayOverviewDropTest, DroppingOnAnotherDisplaysThumbnailKeepsItsWorkspaceSelection)
{
    auto *desks = manager.desks();
    desks->setIndependent(true);
    Window *window = mapApp("files", {320, 220})->window();
    window->requestBounds({100, 100, 320, 220});
    Desk *primary = desks->deskOf(window);
    const Desk *activeSecondary = desks->desksForOutput(kSecondary).front().get();
    Desk *target = desks->newDesk(DesksCreationRemovalSource::Button, {}, kSecondary);
    ASSERT_NE(nullptr, target);

    ASSERT_TRUE(overview->enter());
    overview->completeTransition();
    ASSERT_EQ(2u, overview->bars().size());
    dragWindowTo(window, overview->bars()[1].desks[1].bounds.center());

    EXPECT_EQ(kSecondary, manager.outputBoundsFor(window));
    EXPECT_EQ(target, desks->deskOf(window));
    EXPECT_TRUE(window->isDeskHidden());
    EXPECT_TRUE(primary->isActive());
    EXPECT_TRUE(activeSecondary->isActive());
    EXPECT_TRUE(overview->items().empty());
}

TEST_F(MultiDisplayOverviewDropTest, DroppingInSharedModeMovesAMaximizedWindowAndItsRestoreBounds)
{
    Window *window = mapApp("files", {320, 220})->window();
    window->requestBounds({100, 100, 320, 220});
    window->maximize();
    Desk *desk = manager.desks()->deskOf(window);

    ASSERT_TRUE(overview->enter());
    overview->completeTransition();
    dragWindowTo(window, {1350, 320});

    EXPECT_EQ(desk, manager.desks()->deskOf(window));
    EXPECT_TRUE(window->state()->isMaximized());
    EXPECT_EQ(kSecondaryWorkArea, window->bounds());
    EXPECT_EQ(base::Rect(1100, 100, 320, 220), window->state()->restoreBounds());
}
