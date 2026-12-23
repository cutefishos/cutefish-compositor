// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <chrono>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <random>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "base/geometry.h"
#include "compositor/compositor.h"
#include "compositor/surface.h"
#include "fake_renderer.h"
#include "input/input_manager.h"
#include "input/seat.h"
#include "loop_test_util.h"
#include "scene/desk_switch_node.h"
#include "scene/node.h"
#include "scene/scene.h"
#include "scene/wallpaper_node.h"
#include "scene/slide_out_node.h"
#include "scene/window_animation.h"
#include "shm_test_util.h"
#include "wm/activation.h"
#include "wm/desks/desk.h"
#include "wm/desks/desk_animation.h"
#include "wm/desks/desk_preferences.h"
#include "wm/desks/desks_controller.h"
#include "wm/dock_layout_manager.h"
#include "wm/gestures/wm_gesture_handler.h"
#include "wm/mru_window_tracker.h"
#include "wm/toplevel_event_handler.h"
#include "wm/window.h"
#include "wm/window_manager.h"
#include "wm/window_state.h"

using namespace cutefish;
using namespace cutefish::wm;

namespace {

const base::Rect kOutput(0, 0, 1000, 800);

class FrameTexture : public render::Texture
{
public:
    explicit FrameTexture(base::Size size)
        : m_size(size)
    {
    }

    base::Size size() const override { return m_size; }

private:
    base::Size m_size;
};

class FrameRenderer : public testsupport::FakeRenderer
{
public:
    bool renderToTexture(std::unique_ptr<render::Texture> &texture, const base::Rect &bounds,
                         const std::function<void()> &paint) override
    {
        paint();
        texture = std::make_unique<FrameTexture>(bounds.size());
        return true;
    }
};

class DesksTest : public testing::Test
{
protected:
    scene::Scene scene;
    scene::Node *surfaceContainer =
            scene.root()->addChild(std::make_unique<scene::Node>("surfaces"));
    compositor::Compositor compositor {surfaceContainer};
    FrameRenderer renderer;
    input::Seat seat {&compositor};
    input::InputManager input {&seat};
    WindowManager manager {&compositor, &seat};
    DesksController *desks = manager.desks();

    std::vector<std::unique_ptr<compositor::Surface>> surfaces;
    std::shared_ptr<compositor::ShmPool> pool = testsupport::makePool(1 << 20);

    void SetUp() override
    {
        scene.setSize(kOutput.size());
        manager.setOutputBounds(kOutput);
        input.setBounds(kOutput.size());
        input.setEventSink(&manager);
    }

    void TearDown() override { seat.shutdown(); }

    compositor::Surface *makeSurface(const base::Size &size)
    {
        surfaces.push_back(compositor.createSurface());
        compositor::Surface *surface = surfaces.back().get();
        auto buffer = pool->createBuffer(size, 0, size.width() * 4, render::PixelFormat::Bgrx8888,
                                         nullptr);
        surface->attach(buffer, {});
        surface->damage(base::Rect(base::Point(), size));
        surface->commit();
        compositor.updateTextures(renderer);
        return surface;
    }

    Window *makeWindow(const std::string &applicationId = "app", Window *parent = nullptr)
    {
        Window *window = manager.createWindow(makeSurface({300, 200}),
                                              {.requestedSize = {300, 200},
                                               .applicationId = applicationId,
                                               .transientParent = parent});
        manager.activation()->activate(window);
        return window;
    }

    Desk *desk(int index) const { return desks->deskAt(index); }

    void addDesks(int count)
    {
        for (int i = 0; i < count; ++i)
            ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    }

    Window *active() { return manager.activation()->activeWindow(); }

    void flush()
    {
        test::processPendingEvents();
    }
};

class DeskAnimationTest : public DesksTest
{
protected:
    int64_t now = 1000;
    scene::DeskSwitchNode *node = static_cast<scene::DeskSwitchNode *>(
            surfaceContainer->addChild(std::make_unique<scene::DeskSwitchNode>([this] {
                return now;
            })));
    scene::SlideOutNode *slideOut = static_cast<scene::SlideOutNode *>(
            surfaceContainer->addChild(std::make_unique<scene::SlideOutNode>([this] {
                return now;
            })));
    int screenshots = 0;
    bool screenshotsFail = false;
    std::vector<std::string> outputs {"out"};

    void SetUp() override
    {
        DesksTest::SetUp();
        manager.setDeskOverlays({node, slideOut});
        desks->setSwitchNode(node);
        desks->setWindowMoveNode(slideOut);
        desks->setScreenshotter([this](const std::function<void(render::Renderer &)> &paint) {
            scene::DeskSwitchNode::Frames frames;
            if (screenshotsFail)
                return frames;
            ++screenshots;
            paint(renderer);
            for (const std::string &output : outputs)
                frames[output] = std::make_unique<FrameTexture>(kOutput.size());
            return frames;
        });
    }

    void paint(const std::string &output = "out")
    {
        renderer.calls.clear();
        renderer.setOutputContext({output, kOutput, kOutput.size(), 1, 0, 0, {}});
        node->render(renderer);
        slideOut->render(renderer);
        flush();
    }

    void finish()
    {
        paint();
        now += 1000;
        paint();
    }

    // An input event's time on the clock the switch node runs on.
    static input::Timestamp at(int64_t ms)
    {
        return input::Timestamp(std::chrono::milliseconds(ms));
    }
};

} // namespace

TEST_F(DesksTest, ThereIsAlwaysOneActiveDeskAndAsManyMoreAsAnyoneMakes)
{
    ASSERT_EQ(1u, desks->desks().size());
    EXPECT_TRUE(desk(0)->isActive());
    EXPECT_FALSE(desks->canRemoveDesks());
    addDesks(20);
    EXPECT_EQ(21u, desks->desks().size());
    EXPECT_TRUE(desks->canCreateDesks());
    EXPECT_TRUE(desk(0)->isActive());
    EXPECT_FALSE(desk(1)->isActive());
    EXPECT_NE(desk(0)->id(), desk(1)->id());
    EXPECT_EQ(desk(3), desks->deskById(desk(3)->id()));
    EXPECT_EQ(desk(20), desks->deskById(desk(20)->id()));
}

TEST_F(DesksTest, LeavingTheDesktopWindowFocusesTheTargetDesksWindow)
{
    Window *desktop = makeWindow("desktop");
    desktop->setRole(WindowRole::Desktop);
    addDesks(1);
    desks->activateDesk(desk(1), DesksSwitchSource::DeskRestored);
    Window *second = makeWindow();
    desks->activateDesk(desk(0), DesksSwitchSource::DeskRestored);
    manager.activation()->activate(desktop);
    ASSERT_EQ(desktop, active());
    ASSERT_EQ(nullptr, desks->deskOf(desktop));

    // Focus held by a non-desk window (the desktop on an empty desk) must
    // not stop the target desk's window from taking focus on arrival.
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    EXPECT_EQ(second, active());
    EXPECT_EQ(second->rootSurface(), seat.focusedSurface());
}

TEST_F(DesksTest, ADeskReorderedTakesItsWindowsAndActivationAlong)
{
    struct Observer : DesksObserver {
        std::vector<std::pair<int, int>> reordered;
        void onDeskReordered(int from, int to) override { reordered.push_back({from, to}); }
    } observer;
    desks->addObserver(&observer);
    Window *window = makeWindow();
    addDesks(2);
    Desk *first = desk(0);
    Desk *second = desk(1);
    Desk *third = desk(2);

    desks->reorderDesk(0, 2);
    EXPECT_EQ(second, desk(0));
    EXPECT_EQ(third, desk(1));
    EXPECT_EQ(first, desk(2));
    EXPECT_EQ(first, desks->activeDesk());
    EXPECT_EQ(2, desks->activeDeskIndex());
    EXPECT_EQ(first, desks->deskOf(window));
    EXPECT_TRUE(window->isVisible());
    EXPECT_EQ((std::vector<std::pair<int, int>> {{0, 2}}), observer.reordered);

    desks->reorderDesk(1, 1);
    desks->reorderDesk(0, 3);
    desks->reorderDesk(-1, 0);
    EXPECT_EQ(1u, observer.reordered.size());
    desks->removeObserver(&observer);
}

TEST_F(DesksTest, NewWindowsGoToTheActiveDeskAndLeaveTheScreenWithIt)
{
    addDesks(1);
    Window *window = makeWindow();
    EXPECT_EQ(desk(0), desks->deskOf(window));
    EXPECT_TRUE(desks->belongsToActiveDesk(window));

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    EXPECT_TRUE(desk(1)->isActive());
    EXPECT_TRUE(window->isDeskHidden());
    EXPECT_FALSE(window->isVisible());
    EXPECT_TRUE(window->targetVisibility());
    EXPECT_FALSE(window->node()->isVisible());
    EXPECT_TRUE(window->rootSurface()->isHidden());
    EXPECT_FALSE(window->state()->isMinimized());
    EXPECT_FALSE(window->isHidden());
    EXPECT_EQ(nullptr, active());

    Window *second = makeWindow();
    EXPECT_EQ(desk(1), desks->deskOf(second));
    desks->activateDesk(desk(0), DesksSwitchSource::DeskSwitchShortcut);
    EXPECT_TRUE(window->isVisible());
    EXPECT_FALSE(second->isVisible());
    EXPECT_EQ(window, active());
}

TEST_F(DesksTest, ActivatingAWindowOnAnotherDeskSwitchesToIt)
{
    addDesks(1);
    Window *first = makeWindow();
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    Window *second = makeWindow();
    ASSERT_EQ(second, active());

    manager.activation()->activate(first);
    EXPECT_EQ(first, active());
    EXPECT_TRUE(desk(0)->isActive());
    EXPECT_TRUE(first->isVisible());
    EXPECT_FALSE(second->isVisible());
    EXPECT_FALSE(second->isActive());
}

TEST_F(DesksTest, AMinimizedWindowRestoredFromAnotherDeskIsDrawnLive)
{
    addDesks(1);
    Window *first = makeWindow();
    auto *animation = dynamic_cast<scene::WindowAnimation *>(first->node());
    ASSERT_NE(nullptr, animation);
    first->minimize();
    ASSERT_EQ(scene::WindowAnimation::Type::Minimize, animation->type());
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    makeWindow();

    first->restore();
    manager.activation()->activate(first);
    EXPECT_TRUE(first->isVisible());
    EXPECT_NE(scene::WindowAnimation::Type::Minimize, animation->type());
    EXPECT_FALSE(animation->isRunning());
    EXPECT_FALSE(animation->isHolding());
}

TEST_F(DesksTest, TheApplicationSwitcherListsWindowsOfEveryDesk)
{
    addDesks(1);
    Window *first = makeWindow("first");
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    Window *second = makeWindow("second");
    const auto cycle = manager.mruWindowTracker()->buildWindowListForCycling();
    EXPECT_EQ((std::vector<Window *> {second, first}), cycle);
    EXPECT_TRUE(canIncludeWindowInMruList(first));
}

TEST_F(DesksTest, CyclingKeepsTheParentOfAModalDialog)
{
    Window *parent = makeWindow("parent");
    Window *dialog = makeWindow("dialog");
    ASSERT_TRUE(dialog->setTransientParent(parent));
    dialog->setModal(true);

    EXPECT_EQ((std::vector<Window *> {parent}), manager.mruWindowTracker()->buildWindowListForCycling());
    EXPECT_EQ(dialog, manager.activation()->activatableFor(parent));
}

TEST_F(DesksTest, AWindowWithAModalDialogStillAppearsInTheSwitcher)
{
    Window *parent = makeWindow("parent");
    Window *dialog = manager.createWindow(makeSurface({100, 100}),
                                          {.requestedSize = {100, 100}, .transientParent = parent, .modal = true});
    manager.activation()->activate(dialog);
    EXPECT_EQ(dialog, active());
    EXPECT_EQ((std::vector<Window *> {parent}), manager.mruWindowTracker()->buildWindowListForCycling());
}

TEST_F(DesksTest, NextActivationStaysOnTheActiveDesk)
{
    addDesks(1);
    Window *first = makeWindow();
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    Window *second = makeWindow();
    manager.destroyWindow(second);
    EXPECT_EQ(nullptr, active());
    EXPECT_TRUE(desk(1)->isActive());
    EXPECT_FALSE(first->isVisible());
}

TEST_F(DesksTest, DialogsGoWhereTheirParentsAre)
{
    addDesks(1);
    Window *parent = makeWindow();
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    Window *dialog = manager.createWindow(makeSurface({100, 100}),
                                          {.requestedSize = {100, 100}, .transientParent = parent});
    EXPECT_EQ(desk(0), desks->deskOf(dialog));
    EXPECT_FALSE(dialog->isVisible());
    EXPECT_TRUE(desk(1)->isActive());

    desks->activateDesk(desk(0), DesksSwitchSource::DeskSwitchShortcut);
    EXPECT_TRUE(dialog->isVisible());
    desks->sendToDeskAtIndex(parent, 1);
    EXPECT_EQ(desk(1), desks->deskOf(dialog));
    EXPECT_FALSE(dialog->isVisible());
    EXPECT_FALSE(parent->isVisible());

    manager.destroyWindow(parent);
    EXPECT_EQ(desk(1), desks->deskOf(dialog));
    EXPECT_FALSE(dialog->isVisible());
}

TEST_F(DesksTest, AWindowSentToAnotherDeskLeavesTheUserWhereTheyAre)
{
    addDesks(2);
    Window *stays = makeWindow();
    Window *sent = makeWindow();
    ASSERT_EQ(sent, active());
    desks->sendToDeskAtIndex(sent, 2);
    EXPECT_TRUE(desk(0)->isActive());
    EXPECT_EQ(desk(2), desks->deskOf(sent));
    EXPECT_FALSE(sent->isVisible());
    EXPECT_EQ(stays, active());

    stays->minimize();
    desks->sendToDeskAtIndex(stays, 2);
    EXPECT_FALSE(stays->state()->isMinimized());
    desks->activateDesk(desk(2), DesksSwitchSource::IndexedDeskSwitchShortcut);
    EXPECT_TRUE(stays->isVisible());
    EXPECT_EQ(stays, manager.windows().back());
}

TEST_F(DesksTest, RemovingADeskHandsItsWindowsToTheDeskOnItsLeft)
{
    addDesks(2);
    Window *left = makeWindow("left");
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    Window *removed = makeWindow("removed");
    desks->activateDesk(desk(0), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_EQ(left, active());

    Desk *middle = desk(1);
    desks->removeDesk(middle, DesksCreationRemovalSource::Keyboard);
    ASSERT_EQ(2u, desks->desks().size());
    EXPECT_EQ(desk(0), desks->deskOf(removed));
    EXPECT_TRUE(removed->isVisible());
    const auto &stacking = manager.windows();
    EXPECT_LT(std::find(stacking.begin(), stacking.end(), removed),
              std::find(stacking.begin(), stacking.end(), left));
    EXPECT_EQ(removed, manager.mruWindowTracker()->buildMruWindowList().back());
    EXPECT_EQ(left, active());
}

TEST_F(DesksTest, RemovingTheActiveDeskGoesLeftOrRightFromTheFirst)
{
    addDesks(2);
    Window *first = makeWindow();
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    Window *second = makeWindow();
    desks->removeDesk(desks->activeDesk(), DesksCreationRemovalSource::Keyboard);
    EXPECT_EQ(desk(0), desks->activeDesk());
    EXPECT_TRUE(first->isVisible());
    EXPECT_TRUE(second->isVisible());

    desks->removeDesk(desks->activeDesk(), DesksCreationRemovalSource::Keyboard);
    ASSERT_EQ(1u, desks->desks().size());
    EXPECT_TRUE(desk(0)->isActive());
    EXPECT_EQ(desk(0), desks->deskOf(first));
    EXPECT_EQ(desk(0), desks->deskOf(second));
    EXPECT_TRUE(first->isVisible());
}

TEST_F(DesksTest, WindowsOnEveryDeskStayOnScreen)
{
    addDesks(1);
    Window *pinned = makeWindow();
    desks->setVisibleOnAllDesks(pinned, true);
    EXPECT_EQ(nullptr, desks->deskOf(pinned));
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    EXPECT_TRUE(pinned->isVisible());

    desks->setVisibleOnAllDesks(pinned, false);
    EXPECT_EQ(desk(1), desks->deskOf(pinned));

    Window *floating = makeWindow();
    floating->setAlwaysOnTop(true);
    EXPECT_EQ(nullptr, desks->deskOf(floating));
    desks->activateDesk(desk(0), DesksSwitchSource::DeskSwitchShortcut);
    EXPECT_TRUE(floating->isVisible());
    EXPECT_FALSE(pinned->isVisible());
    floating->setAlwaysOnTop(false);
    EXPECT_EQ(desk(0), desks->deskOf(floating));
}

TEST_F(DesksTest, ShellWindowsAreOnNoDesk)
{
    addDesks(1);
    Window *dock = makeWindow();
    dock->setRole(WindowRole::Dock);
    EXPECT_EQ(nullptr, desks->deskOf(dock));
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    EXPECT_TRUE(dock->isVisible());
}

TEST_F(DesksTest, MinimizedAndHiddenWindowsKeepTheirStateAcrossDesks)
{
    addDesks(1);
    Window *minimized = makeWindow();
    Window *hidden = makeWindow("other");
    minimized->minimize();
    hidden->setHidden(true);
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    desks->activateDesk(desk(0), DesksSwitchSource::DeskSwitchShortcut);
    EXPECT_TRUE(minimized->state()->isMinimized());
    EXPECT_FALSE(minimized->isVisible());
    EXPECT_TRUE(hidden->isHidden());
    EXPECT_FALSE(hidden->isVisible());
    EXPECT_EQ(nullptr, active());
}

TEST_F(DesksTest, DeskNamesAreTheUsersOrEmpty)
{
    struct Names : DesksObserver {
        int changes = 0;
        void onDeskNameChanged(const Desk *) override { ++changes; }
    } observer;
    desks->addObserver(&observer);
    EXPECT_TRUE(desk(0)->name().empty());
    desks->setDeskName(desk(0), " Work ");
    EXPECT_EQ("Work", desk(0)->name());
    EXPECT_TRUE(desk(0)->isNameSetByUser());
    desks->setDeskName(desk(0), std::string());
    EXPECT_FALSE(desk(0)->isNameSetByUser());
    EXPECT_EQ(2, observer.changes);
    Desk *named = desks->newDesk(DesksCreationRemovalSource::Api, "Play");
    EXPECT_EQ("Play", named->name());
    desks->removeObserver(&observer);
}

TEST_F(DesksTest, PreferencesKeepTheDesksAcrossSessions)
{
    char directory[] = "/tmp/desks_test-XXXXXX";
    ASSERT_NE(nullptr, mkdtemp(directory));
    const std::string file = std::string(directory) + "/compositor.conf";
    {
        DeskPreferences preferences(desks, file);
        addDesks(2);
        desks->setDeskName(desk(2), "Music");
        desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    }

    {
        WindowManager restored(&compositor, &seat);
        DeskPreferences preferences(restored.desks(), file);
        EXPECT_EQ(3u, restored.desks()->desks().size());
        EXPECT_EQ(1, restored.desks()->activeDeskIndex());
        EXPECT_TRUE(restored.desks()->deskAt(0)->name().empty());
        if (restored.desks()->desks().size() == 3)
            EXPECT_EQ("Music", restored.desks()->deskAt(2)->name());
    }
    std::filesystem::remove_all(directory);
}

TEST_F(DeskAnimationTest, ASwitchActivatesTheEndingDeskBehindTheLiveStrip)
{
    addDesks(1);
    Window *first = makeWindow();
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());
    EXPECT_TRUE(node->isLive());
    EXPECT_EQ(0, screenshots);
    EXPECT_TRUE(node->isActive());
    EXPECT_TRUE(desk(1)->isActive());
    EXPECT_FALSE(first->isVisible());
    EXPECT_TRUE(desks->areDesksBeingModified());

    paint();
    EXPECT_TRUE(node->isAnimating());
    now += 1000;
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_FALSE(node->isActive());
    EXPECT_FALSE(desks->areDesksBeingModified());
}

TEST_F(DeskAnimationTest, TheNodeDrawsRightAboveTheDesksWindows)
{
    Window *window = makeWindow();
    Window *dock = makeWindow("dock");
    dock->setRole(WindowRole::Dock);
    Window *floating = makeWindow("floating");
    floating->setAlwaysOnTop(true);
    const auto &order = surfaceContainer->children();
    const auto at = [&order](scene::Node *node) {
        return std::find(order.begin(), order.end(), node) - order.begin();
    };
    EXPECT_LT(at(window->node()), at(node));
    EXPECT_LT(at(node), at(slideOut));
    EXPECT_LT(at(slideOut), at(floating->node()));
    EXPECT_LT(at(slideOut), at(dock->node()));
}

TEST_F(DeskAnimationTest, WithoutScreenshotsTheDeskStillSwitchesLive)
{
    addDesks(1);
    screenshotsFail = true;
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    flush();
    ASSERT_NE(nullptr, desks->animation());
    EXPECT_TRUE(node->isLive());
    EXPECT_TRUE(desk(1)->isActive());
    finish();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_TRUE(desk(1)->isActive());
    EXPECT_FALSE(node->isActive());
}

TEST_F(DeskAnimationTest, ALiveSwitchDoesNotWaitForAnEndingCapture)
{
    addDesks(1);
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());
    // No output ever draws an ending frame for the switch to copy, and none
    // is needed: the strip starts sliding on the next main-loop turn.
    test::runFor(std::chrono::milliseconds(DeskAnimationBase::kEndingScreenshotTimeoutMs + 100));
    flush();
    EXPECT_TRUE(node->isAnimating());
    EXPECT_TRUE(desk(1)->isActive());
    finish();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_FALSE(node->isActive());
}

TEST_F(DeskAnimationTest, PressingAgainTakesTheAnimationOneDeskFurther)
{
    addDesks(2);
    desks->activateAdjacentDesk(false, DesksSwitchSource::DeskSwitchShortcut);
    paint();
    // A repeat this early is ignored: the strip is still mostly on the
    // starting desk, so bending on would whip past the ending one.
    EXPECT_TRUE(desks->activateAdjacentDesk(false, DesksSwitchSource::DeskSwitchShortcut));
    EXPECT_EQ(1, desks->animation()->endingDeskIndex());
    now += 150;
    paint();
    // Past halfway, the next press bends the slide one desk further.
    EXPECT_TRUE(desks->activateAdjacentDesk(false, DesksSwitchSource::DeskSwitchShortcut));
    EXPECT_EQ(2, desks->animation()->endingDeskIndex());
    EXPECT_EQ(desk(2), desks->activeDesk());
    flush();
    // Past the last desk the press is ignored instead of landing the
    // slide on the spot.
    EXPECT_TRUE(desks->activateAdjacentDesk(false, DesksSwitchSource::DeskSwitchShortcut));
    ASSERT_NE(nullptr, desks->animation());
    EXPECT_TRUE(node->isAnimating());
    finish();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(2, desks->activeDeskIndex());
    EXPECT_EQ(0, screenshots);
}

TEST_F(DeskAnimationTest, ASwitchLandsWithKeyboardFocusOnTheEndingDesksWindow)
{
    addDesks(1);
    Window *first = makeWindow();
    desks->activateDesk(desk(1), DesksSwitchSource::DeskRestored);
    Window *second = makeWindow();
    desks->activateDesk(desk(0), DesksSwitchSource::DeskRestored);
    ASSERT_EQ(first, active());
    ASSERT_EQ(first->rootSurface(), seat.focusedSurface());

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    compositor.frameStarted(double(now));
    flush();
    paint();
    EXPECT_EQ(second, active());
    EXPECT_EQ(second->rootSurface(), seat.focusedSurface());

    now += 1000;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(second, active());
    EXPECT_EQ(second->rootSurface(), seat.focusedSurface());
}

TEST_F(DeskAnimationTest, AtTheEndTheDeskHitsTheWall)
{
    addDesks(1);
    EXPECT_TRUE(desks->activateAdjacentDesk(true, DesksSwitchSource::DeskSwitchShortcut));
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_TRUE(node->isActive());
    EXPECT_TRUE(desk(0)->isActive());
    finish();
    EXPECT_FALSE(node->isActive());
}

TEST_F(DeskAnimationTest, RemovingTheActiveDeskSlidesToTheOneThatTakesItsWindows)
{
    addDesks(1);
    desks->activateDesk(desk(1), DesksSwitchSource::IndexedDeskSwitchShortcut);
    finish();
    Window *window = makeWindow();
    const Desk *removed = desk(1);
    desks->removeDesk(desk(1), DesksCreationRemovalSource::Keyboard);
    ASSERT_NE(nullptr, desks->animation());
    EXPECT_EQ(2u, desks->desks().size());
    EXPECT_TRUE(desk(0)->isActive());
    finish();
    ASSERT_EQ(1u, desks->desks().size());
    EXPECT_NE(removed, desk(0));
    EXPECT_EQ(desk(0), desks->deskOf(window));
    EXPECT_TRUE(window->isVisible());
    EXPECT_FALSE(node->isActive());
}

TEST_F(DeskAnimationTest, ASwipeFollowsTheFingersAndLandsOnTheNearestDesk)
{
    addDesks(2);
    WmGestureHandler gestures(desks);
    input.setGestureFilter(&gestures);
    // Finger travel in millimetres; the accelerated motion has no say.
    const auto swipe = [this](double mm) {
        const base::PointF travel(mm / WmGestureHandler::kMmPerUnacceleratedUnit, 0);
        input.onPointerGestureUpdate(at(now), input::GestureType::Swipe, travel * 5, travel, 1, 0);
    };

    EXPECT_FALSE(gestures.claimGesture(input::Timestamp(), input::GestureType::Swipe, 2));
    EXPECT_TRUE(gestures.claimGesture(input::Timestamp(), input::GestureType::Swipe, 4));
    EXPECT_FALSE(gestures.claimGesture(input::Timestamp(), input::GestureType::Pinch, 3));

    input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
    swipe(-1);
    EXPECT_EQ(nullptr, desks->animation());
    swipe(-2);
    ASSERT_NE(nullptr, desks->animation());
    EXPECT_EQ(desk(1), desks->activeDesk());
    EXPECT_EQ(desk(0), desks->chosenDesk());
    paint();
    for (int i = 0; i < 6; ++i) {
        now += 8;
        swipe(-WmGestureHandler::kSwipeLengthPerDeskMm / 6);
    }
    EXPECT_EQ(desk(2), desks->activeDesk());
    EXPECT_EQ(desk(0), desks->chosenDesk());
    paint();
    now += 8;
    swipe(WmGestureHandler::kSwipeLengthPerDeskMm / 5);
    for (int i = 0; i < 3; ++i) {
        now += 8;
        swipe(0.05);
    }
    now += 200;
    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
    EXPECT_EQ(desk(1), desks->chosenDesk());
    finish();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(desk(1), desks->activeDesk());
    input.setGestureFilter(nullptr);
}

TEST_F(DeskAnimationTest, AShortFlickSwitchesDesksAndAShortHeldSwipeDoesNot)
{
    addDesks(1);
    WmGestureHandler gestures(desks);
    input.setGestureFilter(&gestures);
    for (const bool flick : {false, true}) {
        input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
        for (int i = 0; i < 4; ++i) {
            now += 8;
            const base::PointF travel(-4 / WmGestureHandler::kMmPerUnacceleratedUnit, 0);
            input.onPointerGestureUpdate(at(now), input::GestureType::Swipe, travel, travel, 1, 0);
            paint();
        }
        for (int i = 0; !flick && i < 3; ++i) {
            now += 8;
            const base::PointF travel(-0.05 / WmGestureHandler::kMmPerUnacceleratedUnit, 0);
            input.onPointerGestureUpdate(at(now), input::GestureType::Swipe, travel, travel, 1, 0);
        }
        now += flick ? 8 : 200;
        input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
        finish();
        EXPECT_EQ(nullptr, desks->animation()) << flick;
        EXPECT_EQ(desk(flick ? 1 : 0), desks->activeDesk()) << flick;
    }
    input.setGestureFilter(nullptr);
}

TEST_F(DeskAnimationTest, AFlickInOneEventSwitchesDesks)
{
    addDesks(1);
    WmGestureHandler gestures(desks);
    input.setGestureFilter(&gestures);

    input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
    now += 8;
    const base::PointF travel(-6 / WmGestureHandler::kMmPerUnacceleratedUnit, 0);
    input.onPointerGestureUpdate(at(now), input::GestureType::Swipe, travel, travel, 1, 0);
    paint();
    now += 9;
    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
    finish();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(desk(1), desks->activeDesk());
    input.setGestureFilter(nullptr);
}

TEST_F(DeskAnimationTest, ASwipeStartedDuringADragSwitchesNothing)
{
    addDesks(1);
    bool dragging = true;
    WmGestureHandler gestures(desks, [&dragging] {
        return dragging;
    });
    input.setGestureFilter(&gestures);
    const auto swipe = [this] {
        input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
        for (int i = 0; i < 4; ++i) {
            now += 8;
            const base::PointF travel(-4 / WmGestureHandler::kMmPerUnacceleratedUnit, 0);
            input.onPointerGestureUpdate(at(now), input::GestureType::Swipe, travel, travel, 1, 0);
        }
    };

    swipe();
    EXPECT_EQ(nullptr, desks->animation());
    dragging = false;
    now += 8;
    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
    EXPECT_EQ(desk(0), desks->activeDesk());

    swipe();
    ASSERT_NE(nullptr, desks->animation());
    now += 8;
    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
    finish();
    EXPECT_EQ(desk(1), desks->activeDesk());
    input.setGestureFilter(nullptr);
}

TEST_F(DeskAnimationTest, ASwipeWarmsUpAsItStartsUnlessItIsIgnored)
{
    bool dragging = false;
    WmGestureHandler gestures(desks, [&dragging] {
        return dragging;
    });
    int warmUps = 0;
    gestures.setWarmUp([&warmUps] {
        ++warmUps;
    });

    EXPECT_TRUE(gestures.claimGesture(input::Timestamp(), input::GestureType::Swipe, 3));
    EXPECT_EQ(1, warmUps);
    EXPECT_TRUE(gestures.claimGesture(input::Timestamp(), input::GestureType::Swipe, 4));
    EXPECT_EQ(2, warmUps);
    dragging = true;
    EXPECT_TRUE(gestures.claimGesture(input::Timestamp(), input::GestureType::Swipe, 3));
    EXPECT_EQ(2, warmUps);
}

TEST_F(DeskAnimationTest, ASingleDeskIgnoresTheSwipe)
{
    WmGestureHandler gestures(desks);
    input.setGestureFilter(&gestures);
    input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
    for (const double mm : {10.0, -30.0}) {
        now += 8;
        const base::PointF travel(mm / WmGestureHandler::kMmPerUnacceleratedUnit, 0);
        input.onPointerGestureUpdate(at(now), input::GestureType::Swipe, travel, travel, 1, 0);
        EXPECT_EQ(nullptr, desks->animation());
    }
    now += 8;
    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_FALSE(node->isActive());
    EXPECT_EQ(desk(0), desks->activeDesk());
    input.setGestureFilter(nullptr);
}

TEST_F(DeskAnimationTest, AtTheFirstDeskTheFingersPullAgainstTheEdge)
{
    addDesks(1);
    WmGestureHandler gestures(desks);
    input.setGestureFilter(&gestures);
    input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
    const base::PointF travel(10 / WmGestureHandler::kMmPerUnacceleratedUnit, 0);
    input.onPointerGestureUpdate(at(now), input::GestureType::Swipe, travel, travel, 1, 0);
    ASSERT_NE(nullptr, desks->animation());
    EXPECT_TRUE(node->isTracking());
    EXPECT_TRUE(node->reachedEdge());
    EXPECT_EQ(desk(0), desks->activeDesk());
    paint();
    now += 100;
    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
    finish();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_FALSE(node->isActive());
    EXPECT_EQ(desk(0), desks->activeDesk());
    input.setGestureFilter(nullptr);
}

TEST_F(DeskAnimationTest, AnotherSwipeCatchesTheSettlingDesks)
{
    addDesks(1);
    WmGestureHandler gestures(desks);
    input.setGestureFilter(&gestures);
    const auto swipe = [this](double mm) {
        const base::PointF travel(mm / WmGestureHandler::kMmPerUnacceleratedUnit, 0);
        input.onPointerGestureUpdate(at(now), input::GestureType::Swipe, travel, travel, 1, 0);
    };
    input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
    swipe(-3);
    paint();
    swipe(-15);
    now += 200;
    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
    paint();
    now += 50;
    paint();
    DeskAnimationBase *animation = desks->animation();
    ASSERT_NE(nullptr, animation);
    EXPECT_TRUE(node->isAnimating());

    input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
    swipe(-3);
    EXPECT_EQ(animation, desks->animation());
    EXPECT_TRUE(node->isTracking());
    swipe(-40);
    now += 200;
    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
    finish();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(desk(1), desks->activeDesk());
    input.setGestureFilter(nullptr);
}

TEST_F(DeskAnimationTest, ASwipeBackActivatesTheDeskAsTheFingersLift)
{
    addDesks(1);
    WmGestureHandler gestures(desks);
    input.setGestureFilter(&gestures);
    const auto swipe = [this](double mm) {
        const base::PointF travel(mm / WmGestureHandler::kMmPerUnacceleratedUnit, 0);
        input.onPointerGestureUpdate(at(now), input::GestureType::Swipe, travel, travel, 1, 0);
    };
    input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
    swipe(-3);
    paint();
    for (int i = 0; i < 4; ++i) {
        now += 8;
        swipe(-6);
    }
    now += 8;
    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
    paint();
    now += 50;
    paint();
    EXPECT_EQ(desk(1), desks->activeDesk());

    input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
    for (int i = 0; i < 4; ++i) {
        now += 8;
        swipe(6);
    }
    EXPECT_EQ(desk(1), desks->chosenDesk());
    now += 8;
    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
    EXPECT_TRUE(node->isAnimating());
    EXPECT_EQ(desk(0), desks->activeDesk());
    EXPECT_EQ(desk(0), desks->chosenDesk());
    finish();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(desk(0), desks->activeDesk());
    input.setGestureFilter(nullptr);
}

TEST_F(DeskAnimationTest, UpAndDownSwipesSwitchNothing)
{
    addDesks(1);
    WmGestureHandler gestures(desks);
    ASSERT_TRUE(gestures.claimGesture(input::Timestamp(), input::GestureType::Swipe, 3));
    gestures.onGestureUpdate(input::Timestamp(), {{}, {1, -50}});
    gestures.onGestureUpdate(input::Timestamp(), {{}, {-200, 0}});
    gestures.onGestureEnd(input::Timestamp(), false);
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_TRUE(desk(0)->isActive());
}

TEST_F(DeskAnimationTest, ActivatingAWindowOnAnotherDeskSlidesThereAndKeepsIt)
{
    addDesks(1);
    Window *first = makeWindow();
    desks->activateDesk(desk(1), DesksSwitchSource::IndexedDeskSwitchShortcut);
    finish();
    makeWindow();
    manager.activation()->activate(first);
    EXPECT_EQ(first, active());
    EXPECT_TRUE(desk(0)->isActive());
    ASSERT_NE(nullptr, desks->animation());
    finish();
    EXPECT_EQ(first, active());
    EXPECT_EQ(nullptr, desks->animation());
}

TEST_F(DeskAnimationTest, ADeskClickedInTheOverviewGlidesThereOnTime)
{
    addDesks(2);
    desks->activateDesk(desk(2), DesksSwitchSource::MiniViewButton);
    ASSERT_NE(nullptr, desks->animation());
    paint();
    now += scene::DeskSwitchNode::kQuickAnimationDurationMs;
    paint();
    EXPECT_TRUE(node->isAnimating());
    now += scene::DeskSwitchNode::kGlideDurationMs - scene::DeskSwitchNode::kQuickAnimationDurationMs;
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(desk(2), desks->activeDesk());
}

TEST_F(DeskAnimationTest, AWindowSentAwaySlidesOffTheScreen)
{
    addDesks(1);
    Window *window = makeWindow();
    desks->sendToDeskAtIndex(window, 1);
    EXPECT_TRUE(slideOut->isActive());
    EXPECT_FALSE(window->isVisible());
    now += scene::SlideOutNode::kDurationMs;
    paint();
    EXPECT_FALSE(slideOut->isActive());
}

TEST_F(DeskAnimationTest, RemovingAnotherDeskMidSwitchStillLandsOnTheChosenDesk)
{
    addDesks(2);
    Desk *first = desk(0);
    Desk *chosen = desk(1);
    desks->activateDesk(chosen, DesksSwitchSource::MiniViewButton);
    ASSERT_NE(nullptr, desks->animation());
    desks->removeDesk(first, DesksCreationRemovalSource::Button);
    finish();
    EXPECT_EQ(nullptr, desks->animation());
    ASSERT_EQ(2u, desks->desks().size());
    EXPECT_EQ(chosen, desks->activeDesk());
    EXPECT_TRUE(chosen->isActive());
    EXPECT_FALSE(desk(1)->isActive());
}

TEST_F(DeskAnimationTest, ADialogSentAwayTakesItsParentAlongInTheSlide)
{
    addDesks(1);
    Window *parent = makeWindow();
    Window *dialog = makeWindow("app", parent);
    ASSERT_EQ(dialog, active());
    renderer.calls.clear();
    desks->sendToDeskAtIndex(dialog, 1);
    EXPECT_TRUE(slideOut->isActive());
    int drawn = 0;
    for (const auto &call : renderer.calls) {
        if (call.kind == "texture")
            ++drawn;
    }
    EXPECT_GE(drawn, 2);
    EXPECT_EQ(desk(1), desks->deskOf(parent));
    EXPECT_FALSE(parent->isVisible());
    EXPECT_FALSE(dialog->isVisible());
}

TEST_F(DeskAnimationTest, ActivatingAWindowElsewhereMidSwitchLandsTheSwitchFirst)
{
    addDesks(2);
    Window *first = makeWindow();
    desks->activateDesk(desk(2), DesksSwitchSource::IndexedDeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());
    manager.activation()->activate(first);
    EXPECT_EQ(first, active());
    EXPECT_TRUE(desk(0)->isActive());
    EXPECT_TRUE(first->isVisible());
    finish();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_TRUE(desk(0)->isActive());
    EXPECT_EQ(first, active());
}

TEST_F(DeskAnimationTest, SwitchingDuringARemovalStillRemovesTheDesk)
{
    addDesks(2);
    desks->activateDesk(desk(1), DesksSwitchSource::IndexedDeskSwitchShortcut);
    finish();
    Window *window = makeWindow();
    desks->removeDesk(desk(1), DesksCreationRemovalSource::Keyboard);
    ASSERT_NE(nullptr, desks->animation());
    desks->activateAdjacentDesk(false, DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_EQ(2u, desks->desks().size());
    EXPECT_EQ(desk(0), desks->deskOf(window));
    finish();
    EXPECT_EQ(1, desks->activeDeskIndex());
}

TEST_F(DesksTest, AWindowBeingDraggedComesAlong)
{
    addDesks(1);
    Window *dragged = makeWindow();
    Window *left = makeWindow("other");
    manager.activation()->activate(dragged);
    ASSERT_TRUE(manager.eventHandler()->beginMove(dragged, base::PointF(150, 10)));
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    EXPECT_EQ(desk(1), desks->deskOf(dragged));
    EXPECT_TRUE(dragged->isVisible());
    EXPECT_FALSE(left->isVisible());
    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Success);
    EXPECT_TRUE(dragged->isVisible());
}

TEST_F(DeskAnimationTest, ALiveSwitchMovesWithoutEndingFrames)
{
    outputs = {"a", "b"};
    addDesks(1);
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    flush();
    EXPECT_TRUE(node->isLive());
    EXPECT_TRUE(node->isAnimating());
    renderer.setOutputContext({"c", kOutput, kOutput.size(), 1, 0, 0, {}});
    EXPECT_FALSE(node->occludesOutput(renderer));
    now += 1000;
    paint("a");
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_TRUE(desk(1)->isActive());
}

TEST_F(DeskAnimationTest, ALiveSwitchSlidesBothDesksRealWindows)
{
    addDesks(1);
    Window *first = makeWindow();
    desks->activateDesk(desk(1), DesksSwitchSource::DeskRestored);
    Window *second = makeWindow();
    desks->activateDesk(desk(0), DesksSwitchSource::DeskRestored);

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());
    // One warm-up capture of the incoming desk, no starting frame.
    EXPECT_EQ(1, screenshots);

    // The first frame of the slide: both desks' real windows are shown,
    // the ending desk offset one slot to the right.
    compositor.frameStarted(double(now));
    flush();
    EXPECT_TRUE(first->isVisible());
    EXPECT_TRUE(second->isVisible());
    EXPECT_EQ(base::Point(0, 0), first->presentationOffset());
    EXPECT_EQ(base::Point(1050, 0), second->presentationOffset());

    now += 1000;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(base::Point(0, 0), second->presentationOffset());
    EXPECT_TRUE(second->isVisible());
    EXPECT_FALSE(first->isVisible());
    EXPECT_TRUE(first->isDeskHidden());
}

TEST_F(DeskAnimationTest, ALiveSwitchToALowerDeskStartsOnTheStartingDesk)
{
    addDesks(2);
    desks->activateDesk(desk(2), DesksSwitchSource::DeskRestored);
    Window *starting = makeWindow();
    desks->activateDesk(desk(1), DesksSwitchSource::DeskRestored);
    Window *ending = makeWindow();
    desks->activateDesk(desk(2), DesksSwitchSource::DeskRestored);

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());
    EXPECT_TRUE(node->isLive());

    // The first frame still shows the starting desk in place, with the
    // ending desk one slot to its left, not the other way round.
    compositor.frameStarted(double(now));
    flush();
    EXPECT_TRUE(starting->isVisible());
    EXPECT_TRUE(ending->isVisible());
    EXPECT_EQ(base::Point(0, 0), starting->presentationOffset());
    EXPECT_EQ(base::Point(-1050, 0), ending->presentationOffset());

    now += 1000;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(1, desks->activeDeskIndex());
    EXPECT_EQ(base::Point(0, 0), ending->presentationOffset());
    EXPECT_FALSE(starting->isVisible());
}

TEST_F(DeskAnimationTest, ALiveSwitchSlidesTheWallpaperWithItsDesks)
{
    addDesks(1);
    makeWindow();
    desks->activateDesk(desk(1), DesksSwitchSource::DeskRestored);
    makeWindow();
    desks->activateDesk(desk(0), DesksSwitchSource::DeskRestored);

    auto *wallpaper = static_cast<scene::WallpaperNode *>(
            surfaceContainer->addChild(std::make_unique<scene::WallpaperNode>()));
    wallpaper->setGeometry(kOutput);
    surfaceContainer->lower(wallpaper);
    manager.setWallpaperNodes({wallpaper});
    const auto wallpapers = [&] {
        std::vector<scene::WallpaperNode *> nodes;
        for (scene::Node *child : surfaceContainer->children()) {
            if (auto *node = dynamic_cast<scene::WallpaperNode *>(child))
                nodes.push_back(node);
        }
        return nodes;
    };

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());

    // First frame: the original layer stays with the starting desk and a
    // copy of the same picture sits one slot over, ready to slide in. The
    // gap between the layers is the line between the desks.
    compositor.frameStarted(double(now));
    flush();
    EXPECT_EQ(kOutput, wallpaper->geometry());
    ASSERT_EQ(2u, wallpapers().size());
    scene::WallpaperNode *clone = wallpapers()[0] == wallpaper ? wallpapers()[1] : wallpapers()[0];
    EXPECT_EQ(base::Rect(1050, 0, 1000, 800), clone->geometry());

    now += 1000;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(kOutput, wallpaper->geometry());
    EXPECT_EQ(1u, wallpapers().size());
}

TEST_F(DeskAnimationTest, ALiveSwitchSlidesTheDesktopIconsWithTheirDesks)
{
    addDesks(1);
    Window *desktop = makeWindow();
    desktop->setBounds(kOutput);
    desktop->setRole(WindowRole::Desktop);

    const auto clones = [&] {
        std::vector<scene::Node *> found;
        for (scene::Node *child : surfaceContainer->children())
            if (child->name() == "desk switch desktop clone")
                found.push_back(child);
        return found;
    };

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());
    EXPECT_TRUE(node->isLive());

    // First frame: the real icons still sit with the starting desk, and
    // their copy waits one slot over, ready to slide in with the ending
    // desk instead of popping in at the landing.
    compositor.frameStarted(double(now));
    flush();
    EXPECT_EQ(base::Point(0, 0), desktop->presentationOffset());
    ASSERT_EQ(1u, clones().size());
    EXPECT_EQ(base::Rect(1050, 0, 1000, 800), clones()[0]->geometry());

    now += 1000;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(base::Point(0, 0), desktop->presentationOffset());
    EXPECT_TRUE(clones().empty());
}

TEST_F(DeskAnimationTest, TheMenuBarSlidesWithTheDeskInsteadOfHiding)
{
    addDesks(1);
    Window *panel = makeWindow();
    panel->setBounds(base::Rect(0, 0, 1000, 32));
    panel->setRole(WindowRole::Panel);
    panel->setFocusPolicy(FocusPolicy::NoFocus);
    makeWindow();

    DockLayoutManager dockLayout(&manager);
    manager.setDockLayoutManager(&dockLayout);
    dockLayout.update();
    dockLayout.advance(1000);
    dockLayout.advance(1000 + DockLayoutManager::kSlideDurationMs);
    ASSERT_FALSE(panel->isPresentationHidden());

    const auto clones = [&] {
        std::vector<scene::Node *> found;
        for (scene::Node *child : surfaceContainer->children())
            if (child->name() == "desk switch desktop clone")
                found.push_back(child);
        return found;
    };

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());

    // Both desks show the captured bar; the real window stays hidden
    // for the whole strip and takes over at the landing.
    compositor.frameStarted(double(now));
    flush();
    EXPECT_GT(panel->presentationOffset().x(), 1000);
    EXPECT_TRUE(panel->isPresentationHidden());
    ASSERT_EQ(2u, clones().size());
    bool starting = false;
    bool ending = false;
    for (const scene::Node *clone : clones()) {
        starting |= clone->geometry() == panel->contentBounds();
        ending |= clone->geometry() == panel->contentBounds().translated(base::Point(1050, 0));
    }
    EXPECT_TRUE(starting);
    EXPECT_TRUE(ending);

    now += 1000;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(base::Point(0, 0), panel->presentationOffset());
    EXPECT_FALSE(panel->isPresentationHidden());
    EXPECT_TRUE(clones().empty());
}

TEST_F(DeskAnimationTest, TheMenuBarSlidesThroughIntermediateDesksWhenBending)
{
    addDesks(2);
    Window *panel = makeWindow();
    panel->setBounds(base::Rect(0, 0, 1000, 32));
    panel->setRole(WindowRole::Panel);
    panel->setFocusPolicy(FocusPolicy::NoFocus);
    makeWindow();

    DockLayoutManager dockLayout(&manager);
    manager.setDockLayoutManager(&dockLayout);
    dockLayout.update();
    dockLayout.advance(1000);
    dockLayout.advance(1000 + DockLayoutManager::kSlideDurationMs);
    ASSERT_FALSE(panel->isPresentationHidden());

    const auto clones = [&] {
        std::vector<scene::Node *> found;
        for (scene::Node *child : surfaceContainer->children())
            if (child->name() == "desk switch desktop clone")
                found.push_back(child);
        return found;
    };

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());

    compositor.frameStarted(double(now));
    flush();
    ASSERT_EQ(2u, clones().size());
    bool starting = false;
    for (const scene::Node *clone : clones())
        starting |= clone->geometry() == panel->contentBounds();
    EXPECT_TRUE(starting);

    now += 150;
    compositor.frameStarted(double(now));
    flush();

    // Bend through to the next desk: the intermediate desk keeps its
    // own (copied) bar sliding past while the real bar heads on.
    ASSERT_TRUE(desks->activateAdjacentDesk(false, DesksSwitchSource::DeskSwitchShortcut));
    compositor.frameStarted(double(now));
    flush();
    EXPECT_GT(panel->presentationOffset().x(), 1000);
    bool intermediateVisible = false;
    for (const scene::Node *clone : clones())
        intermediateVisible |= clone->geometry().x() > 0 && clone->geometry().x() < 1050;
    EXPECT_TRUE(intermediateVisible);

    now += 2000;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(2, desks->activeDeskIndex());
    EXPECT_EQ(base::Point(0, 0), panel->presentationOffset());
    EXPECT_TRUE(clones().empty());
}

TEST_F(DeskAnimationTest, ALiveSwitchRisesTheBarsWhenLeavingFullscreen)
{
    addDesks(1);
    Window *dock = makeWindow();
    dock->setBounds(base::Rect(0, 760, 1000, 40));
    dock->setRole(WindowRole::Dock);
    dock->setFocusPolicy(FocusPolicy::NoFocus);
    Window *panel = makeWindow();
    panel->setBounds(base::Rect(0, 0, 1000, 32));
    panel->setRole(WindowRole::Panel);
    panel->setFocusPolicy(FocusPolicy::NoFocus);
    Window *fullscreen = makeWindow();
    fullscreen->setBounds(kOutput);
    fullscreen->setFullscreen(true);

    DockLayoutManager dockLayout(&manager);
    manager.setDockLayoutManager(&dockLayout);
    manager.onPointerMotion(input::Timestamp(std::chrono::milliseconds(0)), base::PointF(500, 400));
    dockLayout.update();
    dockLayout.advance(1000);
    dockLayout.advance(1000 + DockLayoutManager::kSlideDurationMs);
    ASSERT_EQ(DockAutoHideState::Hidden, dockLayout.autoHideState(dock));
    ASSERT_EQ(DockAutoHideState::Hidden, dockLayout.autoHideState(panel));

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());
    EXPECT_TRUE(node->isLive());

    // Fully sunk at the strip's first frame, rising from there.
    compositor.frameStarted(double(now));
    flush();
    EXPECT_EQ(base::Point(0, 40), dock->presentationOffset());
    EXPECT_GT(panel->presentationOffset().x(), 1000);
    const int dockFirstY = dock->presentationOffset().y();

    // On the way over they rise the rest of the way home.
    now += 150;
    compositor.frameStarted(double(now));
    flush();
    EXPECT_LT(dock->presentationOffset().y(), dockFirstY);
    EXPECT_GT(dock->presentationOffset().y(), 0);

    now += 1000;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(base::Point(0, 0), dock->presentationOffset());
    EXPECT_EQ(base::Point(0, 0), panel->presentationOffset());
    EXPECT_FALSE(dockLayout.hasStripRise(dock));
    EXPECT_FALSE(dockLayout.hasStripRise(panel));

    // The layout taking back over must not replay its slide from the
    // stale hidden offset: the bar stays home, no blink at the landing.
    dockLayout.update();
    dockLayout.advance(double(now));
    EXPECT_EQ(base::Point(0, 0), panel->presentationOffset());
    EXPECT_FALSE(panel->isPresentationHidden());
}

TEST_F(DeskAnimationTest, ALiveSwitchRisesTheDockWhenLeavingTheMaximizedDesk)
{
    addDesks(1);
    Window *dock = makeWindow();
    dock->setBounds(base::Rect(0, 760, 1000, 40));
    dock->setRole(WindowRole::Dock);
    dock->setFocusPolicy(FocusPolicy::NoFocus);
    Window *panel = makeWindow();
    panel->setBounds(base::Rect(0, 0, 1000, 32));
    panel->setRole(WindowRole::Panel);
    panel->setFocusPolicy(FocusPolicy::NoFocus);
    Window *maximized = makeWindow();
    maximized->activate();
    maximized->maximize();

    DockLayoutManager dockLayout(&manager);
    manager.setDockLayoutManager(&dockLayout);
    dockLayout.setBehavior(DockAutoHideBehavior::WhenObstructed);
    manager.onPointerMotion(input::Timestamp(std::chrono::milliseconds(0)), base::PointF(500, 400));
    dockLayout.update();
    dockLayout.advance(1000);
    dockLayout.advance(1000 + DockLayoutManager::kSlideDurationMs);
    // The maximized window hides the dock but not the menu bar.
    ASSERT_EQ(DockAutoHideState::Hidden, dockLayout.autoHideState(dock));
    ASSERT_EQ(DockAutoHideState::Shown, dockLayout.autoHideState(panel));

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());
    EXPECT_TRUE(node->isLive());

    compositor.frameStarted(double(now));
    flush();
    EXPECT_EQ(base::Point(0, 40), dock->presentationOffset());
    EXPECT_GT(panel->presentationOffset().x(), 1000);
    EXPECT_FALSE(dockLayout.hasStripRise(panel));
    const int dockFirstY = dock->presentationOffset().y();

    now += 150;
    compositor.frameStarted(double(now));
    flush();
    EXPECT_LT(dock->presentationOffset().y(), dockFirstY);
    EXPECT_GT(dock->presentationOffset().y(), 0);

    now += 1000;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(base::Point(0, 0), dock->presentationOffset());
    EXPECT_EQ(base::Point(0, 0), panel->presentationOffset());
    EXPECT_FALSE(dockLayout.hasStripRise(dock));
    EXPECT_EQ(DockAutoHideState::Shown, dockLayout.autoHideState(dock));
}

TEST_F(DeskAnimationTest, ALiveSwitchRisesTheBarsWhenLeavingFullscreenForAWindowedDesk)
{
    addDesks(1);
    // The ending desk holds a maximized window; with the default dock
    // behavior the bars are shown there, so they still rise.
    desks->activateDesk(desk(1), DesksSwitchSource::DeskRestored);
    Window *maximized = makeWindow();
    maximized->maximize();
    desks->activateDesk(desk(0), DesksSwitchSource::DeskRestored);

    Window *dock = makeWindow();
    dock->setBounds(base::Rect(0, 760, 1000, 40));
    dock->setRole(WindowRole::Dock);
    dock->setFocusPolicy(FocusPolicy::NoFocus);
    Window *panel = makeWindow();
    panel->setBounds(base::Rect(0, 0, 1000, 32));
    panel->setRole(WindowRole::Panel);
    panel->setFocusPolicy(FocusPolicy::NoFocus);
    Window *fullscreen = makeWindow();
    fullscreen->setBounds(kOutput);
    fullscreen->setFullscreen(true);

    DockLayoutManager dockLayout(&manager);
    manager.setDockLayoutManager(&dockLayout);
    manager.onPointerMotion(input::Timestamp(std::chrono::milliseconds(0)), base::PointF(500, 400));
    dockLayout.update();
    dockLayout.advance(1000);
    dockLayout.advance(1000 + DockLayoutManager::kSlideDurationMs);
    ASSERT_EQ(DockAutoHideState::Hidden, dockLayout.autoHideState(dock));
    ASSERT_EQ(DockAutoHideState::Hidden, dockLayout.autoHideState(panel));

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());
    EXPECT_TRUE(node->isLive());

    compositor.frameStarted(double(now));
    flush();
    EXPECT_EQ(base::Point(0, 40), dock->presentationOffset());
    EXPECT_GT(panel->presentationOffset().x(), 1000);
    const int dockFirstY = dock->presentationOffset().y();

    now += 150;
    compositor.frameStarted(double(now));
    flush();
    EXPECT_LT(dock->presentationOffset().y(), dockFirstY);
    EXPECT_GT(dock->presentationOffset().y(), 0);

    now += 1000;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(base::Point(0, 0), dock->presentationOffset());
    EXPECT_EQ(base::Point(0, 0), panel->presentationOffset());
    EXPECT_FALSE(dockLayout.hasStripRise(dock));
    EXPECT_EQ(DockAutoHideState::Shown, dockLayout.autoHideState(dock));
}

TEST_F(DeskAnimationTest, ALiveSwitchSinksTheBarsWhenArrivingAtFullscreen)
{
    addDesks(1);
    Window *dock = makeWindow();
    dock->setBounds(base::Rect(0, 760, 1000, 40));
    dock->setRole(WindowRole::Dock);
    dock->setFocusPolicy(FocusPolicy::NoFocus);
    Window *panel = makeWindow();
    panel->setBounds(base::Rect(0, 0, 1000, 32));
    panel->setRole(WindowRole::Panel);
    panel->setFocusPolicy(FocusPolicy::NoFocus);

    desks->activateDesk(desk(1), DesksSwitchSource::DeskRestored);
    Window *fullscreen = makeWindow();
    fullscreen->setBounds(kOutput);
    fullscreen->setFullscreen(true);
    desks->activateDesk(desk(0), DesksSwitchSource::DeskRestored);

    DockLayoutManager dockLayout(&manager);
    manager.setDockLayoutManager(&dockLayout);
    manager.onPointerMotion(input::Timestamp(std::chrono::milliseconds(0)), base::PointF(500, 400));
    dockLayout.update();
    dockLayout.advance(1000);
    dockLayout.advance(1000 + DockLayoutManager::kSlideDurationMs);
    ASSERT_EQ(DockAutoHideState::Shown, dockLayout.autoHideState(dock));
    ASSERT_EQ(DockAutoHideState::Shown, dockLayout.autoHideState(panel));
    ASSERT_EQ(base::Point(0, 0), dock->presentationOffset());

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());
    EXPECT_TRUE(node->isLive());

    // Home at the start, sunk by the landing.
    compositor.frameStarted(double(now));
    flush();
    EXPECT_EQ(base::Point(0, 0), dock->presentationOffset());
    EXPECT_GT(panel->presentationOffset().x(), 1000);
    // The fullscreen desk has no menu bar at any point of the approach.
    EXPECT_TRUE(panel->isPresentationHidden());

    now += 150;
    compositor.frameStarted(double(now));
    flush();
    EXPECT_LT(dock->presentationOffset().y(), 40);
    EXPECT_GT(dock->presentationOffset().y(), 0);
    EXPECT_GT(panel->presentationOffset().x(), 0);
    EXPECT_LT(panel->presentationOffset().x(), 1050);
    EXPECT_TRUE(panel->isPresentationHidden());

    now += 1000;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(base::Point(0, 40), dock->presentationOffset());
    EXPECT_EQ(base::Point(0, 0), panel->presentationOffset());
    EXPECT_TRUE(panel->isPresentationHidden());
    EXPECT_TRUE(dock->isPresentationHidden());
    EXPECT_FALSE(dockLayout.hasStripRise(dock));
    EXPECT_EQ(DockAutoHideState::Hidden, dockLayout.autoHideState(dock));
    EXPECT_EQ(DockAutoHideState::Hidden, dockLayout.autoHideState(panel));
}

TEST_F(DeskAnimationTest, ALiveSwitchStaysShownAboveAnInactiveFullscreenWindow)
{
    addDesks(1);
    Window *dock = makeWindow();
    dock->setBounds(base::Rect(0, 760, 1000, 40));
    dock->setRole(WindowRole::Dock);
    dock->setFocusPolicy(FocusPolicy::NoFocus);
    Window *panel = makeWindow();
    panel->setBounds(base::Rect(0, 0, 1000, 32));
    panel->setRole(WindowRole::Panel);
    panel->setFocusPolicy(FocusPolicy::NoFocus);
    Window *fullscreen = makeWindow();
    fullscreen->setBounds(kOutput);
    fullscreen->setFullscreen(true);
    makeWindow();

    DockLayoutManager dockLayout(&manager);
    manager.setDockLayoutManager(&dockLayout);
    manager.onPointerMotion(input::Timestamp(std::chrono::milliseconds(0)), base::PointF(500, 400));
    dockLayout.update();
    dockLayout.advance(1000);
    dockLayout.advance(1000 + DockLayoutManager::kSlideDurationMs);
    ASSERT_EQ(DockAutoHideState::Shown, dockLayout.autoHideState(dock));
    ASSERT_EQ(DockAutoHideState::Shown, dockLayout.autoHideState(panel));

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());

    compositor.frameStarted(double(now));
    flush();
    EXPECT_EQ(base::Point(0, 0), dock->presentationOffset());
    EXPECT_GT(panel->presentationOffset().x(), 1000);
    EXPECT_FALSE(dockLayout.hasStripRise(dock));

    now += 1000;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(base::Point(0, 0), dock->presentationOffset());
    EXPECT_EQ(DockAutoHideState::Shown, dockLayout.autoHideState(dock));
}

TEST_F(DeskAnimationTest, ALiveSwitchDoesNotSinkForAnInactiveFullscreenWindow)
{
    addDesks(1);
    Window *dock = makeWindow();
    dock->setBounds(base::Rect(0, 760, 1000, 40));
    dock->setRole(WindowRole::Dock);
    dock->setFocusPolicy(FocusPolicy::NoFocus);
    Window *panel = makeWindow();
    panel->setBounds(base::Rect(0, 0, 1000, 32));
    panel->setRole(WindowRole::Panel);
    panel->setFocusPolicy(FocusPolicy::NoFocus);

    desks->activateDesk(desk(1), DesksSwitchSource::DeskRestored);
    Window *fullscreen = makeWindow();
    fullscreen->setBounds(kOutput);
    fullscreen->setFullscreen(true);
    makeWindow();
    desks->activateDesk(desk(0), DesksSwitchSource::DeskRestored);

    DockLayoutManager dockLayout(&manager);
    manager.setDockLayoutManager(&dockLayout);
    manager.onPointerMotion(input::Timestamp(std::chrono::milliseconds(0)), base::PointF(500, 400));
    dockLayout.update();
    dockLayout.advance(1000);
    dockLayout.advance(1000 + DockLayoutManager::kSlideDurationMs);
    ASSERT_EQ(DockAutoHideState::Shown, dockLayout.autoHideState(dock));

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());

    compositor.frameStarted(double(now));
    flush();
    EXPECT_EQ(base::Point(0, 0), dock->presentationOffset());
    EXPECT_FALSE(dockLayout.hasStripRise(dock));

    now += 1000;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(base::Point(0, 0), dock->presentationOffset());
    EXPECT_EQ(DockAutoHideState::Shown, dockLayout.autoHideState(dock));
}

TEST_F(DeskAnimationTest, ALiveSwitchKeepsTheBarsRisenWhileBendingAcrossEmptyDesks)
{
    addDesks(2);
    Window *dock = makeWindow();
    dock->setBounds(base::Rect(0, 760, 1000, 40));
    dock->setRole(WindowRole::Dock);
    dock->setFocusPolicy(FocusPolicy::NoFocus);
    Window *fullscreen = makeWindow();
    fullscreen->setBounds(kOutput);
    fullscreen->setFullscreen(true);

    DockLayoutManager dockLayout(&manager);
    manager.setDockLayoutManager(&dockLayout);
    manager.onPointerMotion(input::Timestamp(std::chrono::milliseconds(0)), base::PointF(500, 400));
    dockLayout.update();
    dockLayout.advance(1000);
    dockLayout.advance(1000 + DockLayoutManager::kSlideDurationMs);
    ASSERT_EQ(DockAutoHideState::Hidden, dockLayout.autoHideState(dock));

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());

    compositor.frameStarted(double(now));
    flush();
    ASSERT_EQ(base::Point(0, 40), dock->presentationOffset());

    now += 150;
    compositor.frameStarted(double(now));
    flush();
    const int risenY = dock->presentationOffset().y();
    EXPECT_LT(risenY, 40);
    EXPECT_GT(risenY, 0);

    // A held shortcut bends the strip to the next empty desk: the dock
    // must not dive back down and rise again.
    ASSERT_TRUE(desks->activateAdjacentDesk(false, DesksSwitchSource::DeskSwitchShortcut));
    compositor.frameStarted(double(now));
    flush();
    EXPECT_LE(dock->presentationOffset().y(), risenY);
    EXPECT_GT(dock->presentationOffset().y(), 0);

    now += 2000;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(2, desks->activeDeskIndex());
    EXPECT_EQ(base::Point(0, 0), dock->presentationOffset());
    EXPECT_FALSE(dockLayout.hasStripRise(dock));
}

TEST_F(DeskAnimationTest, ALiveSwitchLeavesTheDockAloneWhileThePointerRestsAtTheBottom)
{
    addDesks(1);
    Window *dock = makeWindow();
    dock->setBounds(base::Rect(0, 760, 1000, 40));
    dock->setRole(WindowRole::Dock);
    dock->setFocusPolicy(FocusPolicy::NoFocus);
    Window *panel = makeWindow();
    panel->setBounds(base::Rect(0, 0, 1000, 32));
    panel->setRole(WindowRole::Panel);
    panel->setFocusPolicy(FocusPolicy::NoFocus);
    Window *fullscreen = makeWindow();
    fullscreen->setBounds(kOutput);
    fullscreen->setFullscreen(true);

    DockLayoutManager dockLayout(&manager);
    manager.setDockLayoutManager(&dockLayout);
    // The pointer rests at the very bottom, holding the dock up by itself.
    input.onPointerMotionLogical(input::Timestamp(std::chrono::milliseconds(0)),
                                 base::PointF(500, 799));
    dockLayout.update();
    dockLayout.advance(1000);
    dockLayout.advance(1000 + DockLayoutManager::kSlideDurationMs);
    ASSERT_EQ(base::Point(0, 0), dock->presentationOffset());

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());

    // No rise for the dock; the menu bar still rises as usual.
    compositor.frameStarted(double(now));
    flush();
    EXPECT_EQ(base::Point(0, 0), dock->presentationOffset());
    EXPECT_FALSE(dockLayout.hasStripRise(dock));
    EXPECT_GT(panel->presentationOffset().x(), 1000);

    now += 1000;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(base::Point(0, 0), dock->presentationOffset());
    EXPECT_EQ(base::Point(0, 0), panel->presentationOffset());
}

TEST_F(DeskAnimationTest, ALiveSwitchLeavesTheBarsAloneWithoutFullscreen)
{
    addDesks(1);
    makeWindow();
    Window *dock = makeWindow();
    dock->setBounds(base::Rect(0, 760, 1000, 40));
    dock->setRole(WindowRole::Dock);
    dock->setFocusPolicy(FocusPolicy::NoFocus);
    Window *panel = makeWindow();
    panel->setBounds(base::Rect(0, 0, 1000, 32));
    panel->setRole(WindowRole::Panel);
    panel->setFocusPolicy(FocusPolicy::NoFocus);

    DockLayoutManager dockLayout(&manager);
    manager.setDockLayoutManager(&dockLayout);
    dockLayout.update();
    dockLayout.advance(1000);
    dockLayout.advance(1000 + DockLayoutManager::kSlideDurationMs);
    ASSERT_EQ(base::Point(0, 0), dock->presentationOffset());
    ASSERT_EQ(base::Point(0, 0), panel->presentationOffset());

    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());

    compositor.frameStarted(double(now));
    flush();
    EXPECT_EQ(base::Point(0, 0), dock->presentationOffset());
    EXPECT_GT(panel->presentationOffset().x(), 1000);
    EXPECT_FALSE(dockLayout.hasStripRise(dock));
    EXPECT_FALSE(dockLayout.hasStripRise(panel));

    now += 1000;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(base::Point(0, 0), dock->presentationOffset());
    EXPECT_EQ(base::Point(0, 0), panel->presentationOffset());
}

namespace {

std::string checkInvariants(WindowManager &manager, DesksController *desks)
{
    const auto &list = desks->desks();
    if (list.empty())
        return "desk count " + std::to_string(list.size());
    int active = 0;
    std::set<const Window *> seen;
    for (const auto &desk : list) {
        active += desk->isActive();
        for (const Window *window : desk->windows()) {
            if (!seen.insert(window).second)
                return "a window on two desks";
            if (desks->deskOf(window) != desk.get())
                return "a desk lists a window that is not on it";
        }
    }
    if (active != 1 || !desks->activeDesk() || !desks->activeDesk()->isActive())
        return "active desks " + std::to_string(active);
    for (Window *window : manager.windows()) {
        const Desk *desk = desks->deskOf(window);
        if (desk && desks->deskIndex(desk) < 0)
            return "a window on a removed desk";
        if (window->isDeskHidden() != (desk && !desk->isActive()))
            return "desk visibility of " + window->applicationId();
        if (window->isVisible() != (window->targetVisibility() && !window->isDeskHidden()))
            return "visibility of " + window->applicationId();
        const bool root = !window->transientParent() || !manager.hasWindow(window->transientParent());
        const bool deskWindow = root && window->role() == WindowRole::Normal && !window->isPopup()
                && !window->isAlwaysOnTop();
        if (deskWindow && !desk && !desks->isVisibleOnAllDesks(window))
            return "a desk window on no desk: " + window->applicationId();
    }
    if (Window *activeWindow = manager.activation()->activeWindow();
        activeWindow && !activeWindow->isVisible())
        return "the active window is not on screen";
    return {};
}

} // namespace

TEST_F(DeskAnimationTest, RandomRunsKeepEveryInvariant)
{
    WmGestureHandler gestures(desks);
    input.setGestureFilter(&gestures);
    for (const unsigned seed : {1u, 7u, 42u, 2026u}) {
        std::mt19937 random(seed);
        const auto pick = [&random](int count) {
            return int(std::uniform_int_distribution<int>(0, count - 1)(random));
        };
        std::deque<std::string> history;
        int created = 0;
        const auto anyWindow = [&]() -> Window * {
            const auto &windows = manager.windows();
            return windows.empty() ? nullptr : windows[pick(int(windows.size()))];
        };
        bool swiping = false;
        for (int step = 0; step < 2500; ++step) {
            std::string op;
            switch (pick(22)) {
            case 0:
            case 1: {
                Window *parent = pick(4) == 0 ? anyWindow() : nullptr;
                const std::string id = "w" + std::to_string(++created);
                Window *window = manager.createWindow(
                        makeSurface({200, 150}),
                        {.requestedSize = {200, 150}, .applicationId = id, .transientParent = parent});
                if (pick(2))
                    manager.activation()->activate(window);
                op = "create " + id + (parent ? " dialog" : "");
                break;
            }
            case 2:
                if (Window *window = anyWindow()) {
                    op = "destroy " + window->applicationId();
                    manager.destroyWindow(window);
                }
                break;
            case 3:
            case 4:
                if (Window *window = anyWindow()) {
                    op = "activate " + window->applicationId();
                    manager.activation()->activate(window);
                }
                break;
            case 5:
                if (Window *window = anyWindow()) {
                    op = "minimize/restore " + window->applicationId();
                    if (window->state()->isMinimized())
                        window->restore();
                    else
                        window->minimize();
                }
                break;
            case 6:
                if (Window *window = anyWindow()) {
                    op = "hide/unhide " + window->applicationId();
                    window->setHidden(!window->isHidden());
                }
                break;
            case 7:
                if (Window *window = anyWindow()) {
                    op = "always on top " + window->applicationId();
                    window->setAlwaysOnTop(!window->isAlwaysOnTop());
                }
                break;
            case 8:
                op = "new desk";
                if (Desk *desk = desks->newDesk(DesksCreationRemovalSource::Keyboard); desk && pick(2))
                    desks->activateDesk(desk, DesksSwitchSource::NewDeskShortcut);
                break;
            case 9:
                if (desks->canRemoveDesks() && !desks->areDesksBeingModified()) {
                    const int index = pick(int(desks->desks().size()));
                    op = "remove desk " + std::to_string(index);
                    desks->removeDesk(desk(index), DesksCreationRemovalSource::Keyboard);
                }
                break;
            case 10:
            case 11: {
                const bool left = pick(2);
                op = left ? "left" : "right";
                desks->activateAdjacentDesk(left, DesksSwitchSource::DeskSwitchShortcut);
                break;
            }
            case 12: {
                const int index = pick(int(desks->desks().size()));
                op = "activate desk " + std::to_string(index);
                if (!desks->areDesksBeingModified())
                    desks->activateDesk(desk(index), pick(2) ? DesksSwitchSource::ApiSwitch
                                                            : DesksSwitchSource::IndexedDeskSwitchShortcut);
                break;
            }
            case 13:
                if (Window *window = anyWindow()) {
                    const int index = pick(int(desks->desks().size()));
                    op = "send " + window->applicationId() + " to "
                            + std::to_string(index);
                    desks->sendToDeskAtIndex(window, index);
                }
                break;
            case 14:
                if (Window *window = anyWindow()) {
                    op = "all desks " + window->applicationId();
                    desks->setVisibleOnAllDesks(window, !desks->isVisibleOnAllDesks(window));
                }
                break;
            case 15:
                if (Window *window = anyWindow()) {
                    op = "rename";
                    if (Desk *target = desks->deskOf(window))
                        desks->setDeskName(target, pick(2) ? "x" : "");
                }
                break;
            case 16:
                op = "swipe";
                if (!swiping) {
                    input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
                    swiping = true;
                }
                now += pick(20);
                {
                    const base::PointF travel(pick(600) - 300, pick(60) - 30);
                    input.onPointerGestureUpdate(at(now), input::GestureType::Swipe, travel,
                                                 travel, 1, 0);
                }
                break;
            case 17:
                op = "swipe end";
                if (swiping)
                    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, pick(5) == 0);
                swiping = false;
                break;
            case 18:
                op = "screenshots " + std::string(screenshotsFail ? "on" : "off");
                screenshotsFail = pick(6) == 0;
                break;
            default:
                now += pick(400);
                op = "paint";
                paint();
                break;
            }
            history.push_back(op);
            if (history.size() > 25)
                history.pop_front();
            const std::string broken = checkInvariants(manager, desks);
            if (!broken.empty()) {
                std::string trail;
                for (const auto &line : history)
                    trail += "\n  " + line;
                FAIL() << "seed " << seed << " step " << step << ": " << broken << trail;
            }
        }
        if (swiping)
            input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
        finish();
        now += 1000;
        finish();
        EXPECT_EQ(nullptr, desks->animation()) << "seed " << seed;
        EXPECT_EQ("", checkInvariants(manager, desks)) << "seed " << seed;
        while (!manager.windows().empty())
            manager.destroyWindow(manager.windows().back());
        while (desks->canRemoveDesks())
            desks->removeDesk(desk(int(desks->desks().size()) - 1),
                              DesksCreationRemovalSource::DesksRestore);
        surfaces.clear();
        scene.root()->collectRetired();
    }
    input.setGestureFilter(nullptr);
}
