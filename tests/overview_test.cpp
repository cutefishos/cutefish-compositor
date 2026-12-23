// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <linux/input-event-codes.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <vector>

#include <gtest/gtest.h>

#include "base/event_loop.h"
#include "base/geometry.h"
#include "compositor/compositor.h"
#include "compositor/surface.h"
#include "core/main_loop.h"
#include "display/display_manager.h"
#include "fake_renderer.h"
#include "input/input_manager.h"
#include "input/seat.h"
#include "scene/desk_switch_node.h"
#include "scene/overview_node.h"
#include "scene/scene.h"
#include "scene/window_animation.h"
#include "shm_test_util.h"
#include "wm/activation.h"
#include "wm/desks/desk.h"
#include "wm/desks/desks_controller.h"
#include "wm/dock_layout_manager.h"
#include "wm/gestures/wm_gesture_handler.h"
#include "wm/overview/overview_controller.h"
#include "wm/stacking.h"
#include "wm/toplevel_event_handler.h"
#include "wm/window.h"
#include "wm/window_manager.h"
#include "wm/window_state.h"

using namespace cutefish;
using namespace cutefish::wm;
using State = OverviewController::State;

namespace {

base::RectF lerp(const base::RectF &a, const base::RectF &b, double t)
{
    return base::RectF(a.x() + (b.x() - a.x()) * t, a.y() + (b.y() - a.y()) * t,
                  a.width() + (b.width() - a.width()) * t,
                  a.height() + (b.height() - a.height()) * t);
}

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
    bool renderToTexture(std::unique_ptr<render::Texture> &texture, const base::Rect &rect,
                         const std::function<void()> &paint) override
    {
        ++textureCalls;
        const size_t before = calls.size();
        paint();
        if (!texture || texture->size() != rect.size())
            texture = std::make_unique<FrameTexture>(rect.size());
        for (size_t i = before; i < calls.size(); ++i) {
            if (calls[i].texture)
                contents[texture.get()] = calls[i].texture;
        }
        return true;
    }

    std::map<const render::Texture *, const render::Texture *> contents;
    int textureCalls = 0;

    void drawBackgroundBlur(const base::Rect &bounds, int, const base::Rect &,
                            const render::GlassParams &, const ui::Path &, uint64_t) override
    {
        blurs.push_back(bounds);
    }

    std::vector<base::Rect> blurs;
};

class OverviewTest : public testing::Test
{
protected:
    int64_t now = 1000;
    scene::Scene scene;
    scene::Node *surfaceContainer =
            scene.root()->addChild(std::make_unique<scene::Node>("surfaces"));
    compositor::Compositor compositor {surfaceContainer};
    FrameRenderer renderer;
    input::Seat seat {&compositor};
    input::InputManager input {&seat};
    WindowManager manager {&compositor, &seat};
    DesksController *desks = manager.desks();
    OverviewController *overview = manager.overview();
    scene::OverviewNode *node = static_cast<scene::OverviewNode *>(
            surfaceContainer->addChild(std::make_unique<scene::OverviewNode>([this] {
                return now;
            })));
    scene::OverviewDeskBarNode *bar = static_cast<scene::OverviewDeskBarNode *>(
            surfaceContainer->addChild(std::make_unique<scene::OverviewDeskBarNode>(node)));

    std::vector<std::unique_ptr<compositor::Surface>> surfaces;
    std::shared_ptr<compositor::ShmPool> pool = testsupport::makePool(1 << 20);

    void SetUp() override
    {
        scene.setSize(kOutput.size());
        manager.setOutputBounds(kOutput);
        manager.setDeskOverlays({node, bar});
        overview->setNodes(node, bar);
        overview->setNext(&manager);
        input.setBounds(kOutput.size());
        input.setEventSink(overview);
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

    Window *makeWindow(const base::Rect &bounds)
    {
        Window *window = manager.createWindow(makeSurface(bounds.size()),
                                              {.requestedSize = bounds.size(),
                                               .applicationId = "app"});
        window->setBounds(bounds);
        manager.activation()->activate(window);
        return window;
    }

    Window *active() { return manager.activation()->activeWindow(); }

    Desk *desk(int index) const { return desks->deskAt(index); }

    void flush()
    {
        core::mainLoop()->dispatch();
    }

    void paint()
    {
        renderer.calls.clear();
        renderer.setOutputContext({"out", kOutput, kOutput.size(), 1, 0, 0, {}});
        renderer.frameTime = double(now);
        surfaceContainer->render(renderer);
        flush();
    }

    void settle()
    {
        paint();
        now += 1500;
        paint();
        paint();
    }

    static input::Timestamp at(int64_t ms)
    {
        return input::Timestamp(std::chrono::milliseconds(ms));
    }

    void moveTo(const base::PointF &location) { input.onPointerMotionLogical(at(now), location); }

    void click(const base::PointF &location)
    {
        moveTo(location);
        input.onPointerButton(at(now), BTN_LEFT, true);
        input.onPointerButton(at(now), BTN_LEFT, false);
    }

    void key(uint32_t code)
    {
        input.onKey(at(now), code, true);
        input.onKey(at(now), code, false);
    }

    int indexOf(const Window *window) const
    {
        const auto &items = overview->items();
        for (size_t index = 0; index < items.size(); ++index) {
            if (items[index].window == window)
                return int(index);
        }
        return -1;
    }

    bool drewContentOf(const Window *window) const
    {
        const render::Texture *texture = window->rootSurface()->node()->texture();
        return texture
                && std::any_of(renderer.calls.begin(), renderer.calls.end(),
                               [texture](const auto &call) {
                                   return call.texture == texture;
                               });
    }

    base::RectF placeOf(const Window *window) const
    {
        const int index = indexOf(window);
        return index >= 0 ? overview->items()[index].bounds : base::RectF();
    }

    void show()
    {
        ASSERT_TRUE(overview->enter());
        settle();
        ASSERT_EQ(State::Shown, overview->state());
    }
};

} // namespace

TEST_F(OverviewTest, TheShortcutBringsItInAndTakesItAway)
{
    Window *first = makeWindow(base::Rect(100, 100, 500, 400));
    Window *second = makeWindow(base::Rect(300, 200, 500, 400));
    overview->toggle();
    EXPECT_EQ(State::Entering, overview->state());
    EXPECT_TRUE(node->isActive());
    settle();
    EXPECT_EQ(State::Shown, overview->state());

    ASSERT_EQ(2u, overview->items().size());
    const base::RectF a = placeOf(first);
    const base::RectF b = placeOf(second);
    EXPECT_FALSE(a.intersects(b));
    ASSERT_EQ(1u, overview->bars().size());
    for (const base::RectF &place : {a, b}) {
        EXPECT_GE(place.top(), overview->bars()[0].bounds.bottom());
        EXPECT_TRUE(base::RectF(kOutput).contains(place));
        EXPECT_LT(place.width(), 500);
    }
    EXPECT_LT(a.left(), b.left());

    overview->toggle();
    EXPECT_EQ(State::Exiting, overview->state());
    settle();
    EXPECT_EQ(State::Hidden, overview->state());
    EXPECT_FALSE(node->isActive());
    EXPECT_TRUE(overview->items().empty());
    EXPECT_EQ(second, active());
}

TEST_F(OverviewTest, TheShortcutDoesNothingWhileAWindowIsDragged)
{
    Window *window = makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_TRUE(manager.eventHandler()->beginMove(window, base::PointF(300, 110)));
    overview->toggle();
    EXPECT_EQ(State::Hidden, overview->state());
    EXPECT_FALSE(node->isActive());

    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Success);
    overview->toggle();
    EXPECT_EQ(State::Entering, overview->state());
}

TEST_F(OverviewTest, ThePointerAndTheKeysAreTheOverviewsWhileItIsUp)
{
    Window *window = makeWindow(base::Rect(100, 100, 500, 400));
    EXPECT_FALSE(overview->onPointerMotion(at(now), base::PointF(300, 300)));
    EXPECT_FALSE(overview->onKey(at(now), KEY_A, true));
    EXPECT_FALSE(overview->onKey(at(now), KEY_A, false));

    show();
    EXPECT_TRUE(overview->onPointerMotion(at(now), placeOf(window).center()));
    EXPECT_EQ(0, overview->hovered());
    EXPECT_TRUE(overview->onKey(at(now), KEY_A, true));
    EXPECT_TRUE(overview->onKey(at(now), KEY_A, false));

    overview->exit();
    EXPECT_FALSE(overview->onPointerMotion(at(now), base::PointF(300, 300)));
    EXPECT_FALSE(overview->onKey(at(now), KEY_A, true));
    EXPECT_FALSE(overview->onKey(at(now), KEY_A, false));
    settle();
    EXPECT_EQ(State::Hidden, overview->state());
}

TEST_F(OverviewTest, ThePanelsAndTheDockKeepTheirInput)
{
    Window *window = makeWindow(base::Rect(100, 100, 500, 400));
    Window *dock = makeWindow(base::Rect(300, 740, 400, 60));
    dock->setRole(WindowRole::Dock);
    dock->setFocusPolicy(FocusPolicy::NoFocus);
    manager.activation()->activate(window);
    show();
    ASSERT_EQ(1u, overview->items().size());

    EXPECT_EQ(OverviewController::Hit::Type::Panel, overview->hitTest(base::PointF(500, 770)).type);
    EXPECT_FALSE(overview->onPointerMotion(at(now), base::PointF(500, 770)));
    EXPECT_FALSE(overview->onPointerButton(at(now), base::PointF(500, 770), BTN_LEFT, true));
    EXPECT_FALSE(overview->onPointerButton(at(now), base::PointF(500, 770), BTN_LEFT, false));
    EXPECT_EQ(State::Shown, overview->state());
    EXPECT_TRUE(overview->onPointerMotion(at(now), base::PointF(500, 600)));
}

TEST_F(OverviewTest, FloatingWindowsFadeAwayAndLeaveItTheInput)
{
    Window *window = makeWindow(base::Rect(100, 100, 500, 400));
    Window *floating = makeWindow(base::Rect(300, 200, 300, 200));
    floating->setAlwaysOnTop(true);
    const auto opacity = [floating] {
        return dynamic_cast<const scene::WindowAnimation *>(floating->node())->opacity();
    };
    overview->advance(double(now));
    ASSERT_EQ(1.f, opacity());

    ASSERT_TRUE(overview->enter());
    paint();
    overview->advance(double(now) + scene::OverviewNode::kTransitionDurationMs / 2);
    EXPECT_GT(1.f, opacity());
    EXPECT_LT(0.f, opacity());
    settle();
    overview->advance(double(now));
    EXPECT_EQ(0.f, opacity());
    ASSERT_EQ(1u, overview->items().size());
    EXPECT_EQ(window, overview->items().front().window);
    EXPECT_NE(OverviewController::Hit::Type::Panel, overview->hitTest(base::PointF(450, 300)).type);

    overview->toggle();
    settle();
    overview->advance(double(now));
    EXPECT_EQ(1.f, opacity());
}

TEST_F(OverviewTest, TheDockBehavesAsOnAnEmptyDeskInOverview)
{
    DockLayoutManager layout {&manager};
    Window *dock = makeWindow(base::Rect(200, 720, 600, 80));
    dock->setRole(WindowRole::Dock);
    dock->setFocusPolicy(FocusPolicy::NoFocus);
    layout.setBehavior(DockAutoHideBehavior::WhenObstructed);
    Window *maximized = makeWindow(base::Rect(100, 100, 500, 400));
    maximized->activate();
    maximized->maximize();
    layout.update();
    layout.advance(double(now));
    layout.advance(double(now + DockLayoutManager::kSlideDurationMs));
    ASSERT_TRUE(dock->isPresentationHidden());

    ASSERT_TRUE(overview->enter());
    paint();
    // Halfway through the overview transition the dock is half-way up:
    // its reveal follows the overview's own progress 1:1.
    layout.advance(double(now) + scene::OverviewNode::kTransitionDurationMs / 2);
    EXPECT_GT(dock->presentationOffset().y(), 0);
    EXPECT_LT(dock->presentationOffset().y(), 80);
    EXPECT_FALSE(dock->isPresentationHidden());
    const double shownAt = double(now) + scene::OverviewNode::kTransitionDurationMs;
    layout.advance(shownAt);
    layout.advance(shownAt + DockLayoutManager::kSlideDurationMs);
    EXPECT_EQ(base::Point(), dock->presentationOffset());
    EXPECT_FALSE(dock->isPresentationHidden());
    EXPECT_EQ(DockAutoHideState::Shown, layout.autoHideState(dock));

    settle();
    overview->exit();
    // Halfway out the dock is half-way back down, following the
    // overview's own progress on the way out too.
    layout.advance(double(now) + scene::OverviewNode::kTransitionDurationMs / 2);
    EXPECT_GT(dock->presentationOffset().y(), 0);
    EXPECT_LT(dock->presentationOffset().y(), 80);
    settle();
    layout.advance(double(now));
    layout.advance(double(now + DockLayoutManager::kSlideDurationMs));
    EXPECT_TRUE(dock->isPresentationHidden());
}

TEST_F(OverviewTest, ThePanelsGiveWayAsItComesIn)
{
    DockLayoutManager layout {&manager};
    Window *panel = makeWindow(base::Rect(0, 0, 1000, 30));
    panel->setRole(WindowRole::Panel);
    panel->setFocusPolicy(FocusPolicy::NoFocus);
    makeWindow(base::Rect(100, 100, 500, 400));
    layout.advance(double(now));
    layout.advance(double(now + DockLayoutManager::kSlideDurationMs));
    ASSERT_EQ(base::Point(), panel->presentationOffset());

    ASSERT_TRUE(overview->enter());
    paint();
    layout.advance(double(now) + scene::OverviewNode::kTransitionDurationMs / 2);
    EXPECT_GT(0, panel->presentationOffset().y());
    EXPECT_LT(-30, panel->presentationOffset().y());
    EXPECT_FALSE(panel->isPresentationHidden());
    settle();
    layout.advance(double(now));
    EXPECT_EQ(base::Point(0, -30), panel->presentationOffset());
    EXPECT_TRUE(panel->isPresentationHidden());
    EXPECT_EQ(kOutput.top(), overview->bars().front().bounds.top());
    const base::Rect work = manager.outputAreas().front().workArea;
    EXPECT_EQ(std::round((work.top() + OverviewController::kBarPadding) / 2.0),
              overview->bars().front().desks.front().bounds.top());
    EXPECT_NE(OverviewController::Hit::Type::Panel, overview->hitTest(base::PointF(500, 10)).type);

    overview->toggle();
    settle();
    layout.advance(double(now));
    EXPECT_EQ(base::Point(), panel->presentationOffset());
    EXPECT_FALSE(panel->isPresentationHidden());
}

TEST_F(OverviewTest, AClickedWindowIsActivatedAndLandsOnTop)
{
    Window *first = makeWindow(base::Rect(100, 100, 500, 400));
    Window *second = makeWindow(base::Rect(300, 200, 500, 400));
    show();
    moveTo(placeOf(first).center());
    EXPECT_EQ(indexOf(first), overview->hovered());
    click(placeOf(first).center());
    EXPECT_EQ(State::Exiting, overview->state());
    EXPECT_EQ(first, active());
    EXPECT_EQ(first, overview->items().back().window);
    settle();
    EXPECT_EQ(State::Hidden, overview->state());
    EXPECT_EQ(first, manager.windows().back());
    EXPECT_NE(second, active());
}

TEST_F(OverviewTest, EscapeAndAClickOnNothingLeaveAsItWas)
{
    Window *window = makeWindow(base::Rect(100, 100, 500, 400));
    show();
    key(KEY_ESC);
    EXPECT_EQ(State::Exiting, overview->state());
    settle();
    EXPECT_EQ(State::Hidden, overview->state());

    show();
    click(base::PointF(10, 790));
    EXPECT_EQ(State::Exiting, overview->state());
    EXPECT_EQ(window, active());
    settle();

    show();
    ASSERT_EQ(OverviewController::Hit::Type::Bar, overview->hitTest(base::PointF(10, 10)).type);
    click(base::PointF(10, 10));
    EXPECT_EQ(State::Exiting, overview->state());
    EXPECT_EQ(window, active());
}

TEST_F(OverviewTest, TheKeyboardPicksAWindow)
{
    Window *left = makeWindow(base::Rect(0, 200, 400, 300));
    Window *right = makeWindow(base::Rect(600, 200, 400, 300));
    show();
    key(KEY_RIGHT);
    EXPECT_EQ(indexOf(right), overview->selected());
    key(KEY_LEFT);
    EXPECT_EQ(indexOf(left), overview->selected());
    key(KEY_ENTER);
    EXPECT_EQ(State::Exiting, overview->state());
    EXPECT_EQ(left, active());
}

TEST_F(OverviewTest, APressStaysWithItsWindowWhenTheOthersChange)
{
    Window *bottom = makeWindow(base::Rect(0, 100, 300, 300));
    Window *middle = makeWindow(base::Rect(350, 100, 300, 300));
    Window *top = makeWindow(base::Rect(700, 100, 300, 300));
    show();
    ASSERT_EQ(3u, overview->items().size());

    moveTo(placeOf(middle).center());
    input.onPointerButton(at(now), BTN_LEFT, true);
    manager.destroyWindow(middle);
    input.onPointerButton(at(now), BTN_LEFT, false);
    EXPECT_EQ(State::Shown, overview->state());
    EXPECT_EQ(top, active());

    moveTo(placeOf(top).center());
    input.onPointerButton(at(now), BTN_LEFT, true);
    manager.destroyWindow(bottom);
    input.onPointerButton(at(now), BTN_LEFT, false);
    EXPECT_EQ(State::Exiting, overview->state());
    EXPECT_EQ(top, active());
}

TEST_F(OverviewTest, AKeyHeldSinceBeforeGoesUpAtTheWindow)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    EXPECT_FALSE(overview->onKey(at(now), KEY_LEFTMETA, true));
    show();
    EXPECT_TRUE(overview->onKey(at(now), KEY_A, true));
    EXPECT_FALSE(overview->onKey(at(now), KEY_LEFTMETA, false));
    EXPECT_TRUE(overview->onKey(at(now), KEY_A, false));
}

TEST_F(OverviewTest, ActivationFromElsewhereEndsIt)
{
    Window *first = makeWindow(base::Rect(100, 100, 500, 400));
    makeWindow(base::Rect(300, 200, 500, 400));
    show();
    manager.activation()->activate(first);
    EXPECT_EQ(State::Exiting, overview->state());
}

TEST_F(OverviewTest, MinimizedWindowsAreLeftOut)
{
    Window *shown = makeWindow(base::Rect(100, 100, 500, 400));
    Window *minimized = makeWindow(base::Rect(300, 200, 500, 400));
    minimized->minimize();
    ASSERT_TRUE(minimized->state()->isMinimized());
    const auto *animation = dynamic_cast<const scene::WindowAnimation *>(minimized->node());
    ASSERT_TRUE(animation && animation->type() == scene::WindowAnimation::Type::Minimize
                && animation->isRunning());
    show();
    ASSERT_EQ(1u, overview->items().size());
    EXPECT_EQ(shown, overview->items()[0].window);
    paint();
    EXPECT_FALSE(drewContentOf(minimized));
}

TEST_F(OverviewTest, ClickingADeskSwitchesThereAndTakesItAway)
{
    Window *first = makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    Window *second = makeWindow(base::Rect(200, 100, 500, 400));
    desks->activateDesk(desk(0), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_EQ(first, active());
    show();
    ASSERT_EQ(1u, overview->items().size());
    click(overview->bars()[0].desks[1].bounds.center());
    EXPECT_EQ(desk(1), desks->activeDesk());
    EXPECT_EQ(State::Exiting, overview->state());
    EXPECT_TRUE(node->covers());
    EXPECT_EQ(second, active());
}

TEST_F(OverviewTest, AClickedDeskSlidesInWhileTheDeskBarGoes)
{
    auto *switchNode = static_cast<scene::DeskSwitchNode *>(
            surfaceContainer->addChild(std::make_unique<scene::DeskSwitchNode>([this] {
                return now;
            })));
    manager.setDeskOverlays({node, switchNode, bar});
    desks->setSwitchNode(switchNode);
    int screenshots = 0;
    desks->setScreenshotter([this, &screenshots](const std::function<void(render::Renderer &)> &paint) {
        ++screenshots;
        paint(renderer);
        scene::DeskSwitchNode::Frames frames;
        frames["out"] = std::make_unique<FrameTexture>(kOutput.size());
        return frames;
    });
    makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    show();

    click(overview->bars()[0].desks[1].bounds.center());
    EXPECT_EQ(0, screenshots);
    ASSERT_NE(nullptr, desks->animation());
    EXPECT_TRUE(switchNode->isActive());
    EXPECT_EQ(desk(1), desks->activeDesk());
    EXPECT_EQ(State::Exiting, overview->state());
    EXPECT_TRUE(node->isActive());
    EXPECT_FALSE(node->covers());

    paint();
    now += scene::OverviewNode::kTransitionDurationMs / 2;
    paint();
    EXPECT_TRUE(switchNode->isAnimating());
    const double halfway = node->progress(double(now));
    EXPECT_GT(halfway, 0);
    EXPECT_LT(halfway, 1);

    settle();
    settle();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(State::Hidden, overview->state());
    EXPECT_EQ(desk(1), desks->activeDesk());
    EXPECT_FALSE(node->isActive());
}

TEST_F(OverviewTest, ASwitchingDeskWhileShownSlidesInsideTheOverview)
{
    auto *switchNode = static_cast<scene::DeskSwitchNode *>(
            surfaceContainer->addChild(std::make_unique<scene::DeskSwitchNode>([this] {
                return now;
            })));
    manager.setDeskOverlays({node, switchNode, bar});
    desks->setSwitchNode(switchNode);
    int screenshots = 0;
    desks->setScreenshotter([this, &screenshots](const std::function<void(render::Renderer &)> &paint) {
        ++screenshots;
        paint(renderer);
        scene::DeskSwitchNode::Frames frames;
        frames["out"] = std::make_unique<FrameTexture>(kOutput.size());
        return frames;
    });
    Window *first = makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    desks->activateDesk(desk(1), DesksSwitchSource::DeskRestored);
    Window *second = makeWindow(base::Rect(200, 100, 500, 400));
    desks->activateDesk(desk(0), DesksSwitchSource::DeskRestored);
    show();
    ASSERT_EQ(State::Shown, overview->state());
    ASSERT_GE(indexOf(first), 0);
    ASSERT_LT(indexOf(second), 0);

    // The keyboard path, not a mini-view click: the overview stays up and
    // the two desks' windows slide inside it.
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    EXPECT_EQ(0, screenshots);
    ASSERT_NE(nullptr, desks->animation());
    EXPECT_TRUE(switchNode->isLive());
    EXPECT_EQ(State::Shown, overview->state());
    EXPECT_EQ(desk(1), desks->activeDesk());
    // The bar's active outline flips to the ending desk at once, before
    // the slide has moved.
    EXPECT_TRUE(overview->bars()[0].desks[1].active);
    EXPECT_FALSE(overview->bars()[0].desks[0].active);

    flush();
    compositor.frameStarted(double(now));
    EXPECT_TRUE(node->hasDeskTransition());
    now += 150;
    compositor.frameStarted(double(now));
    paint();
    EXPECT_EQ(State::Shown, overview->state());
    EXPECT_TRUE(node->hasDeskTransition());
    EXPECT_GT(node->deskTransitionSlide(), 0);
    EXPECT_LT(node->deskTransitionSlide(), 1000);

    settle();
    settle();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(State::Shown, overview->state());
    EXPECT_EQ(desk(1), desks->activeDesk());
    EXPECT_FALSE(node->hasDeskTransition());
    EXPECT_LT(indexOf(first), 0);
    EXPECT_GE(indexOf(second), 0);
}

TEST_F(OverviewTest, ASwipeInTheOverviewFollowsTheFingersToTheNextDesk)
{
    auto *switchNode = static_cast<scene::DeskSwitchNode *>(
            surfaceContainer->addChild(std::make_unique<scene::DeskSwitchNode>([this] {
                return now;
            })));
    manager.setDeskOverlays({node, switchNode, bar});
    desks->setSwitchNode(switchNode);
    desks->setScreenshotter([this](const std::function<void(render::Renderer &)> &paint) {
        paint(renderer);
        scene::DeskSwitchNode::Frames frames;
        frames["out"] = std::make_unique<FrameTexture>(kOutput.size());
        return frames;
    });
    Window *first = makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    desks->activateDesk(desk(1), DesksSwitchSource::DeskRestored);
    Window *second = makeWindow(base::Rect(200, 100, 500, 400));
    desks->activateDesk(desk(0), DesksSwitchSource::DeskRestored);
    show();
    ASSERT_EQ(State::Shown, overview->state());

    const double t0 = double(now);
    ASSERT_TRUE(desks->startSwipeAnimation(false));
    desks->updateSwipeAnimation(-0.5, t0 + 16);
    compositor.frameStarted(t0 + 16);
    flush();
    EXPECT_EQ(State::Shown, overview->state());
    ASSERT_TRUE(node->hasDeskTransition());
    // Half a desk over, following the fingers one to one, and the bar's
    // active outline already on the desk most of the strip is showing.
    EXPECT_GT(node->deskTransitionSlide(), 300);
    EXPECT_LT(node->deskTransitionSlide(), 700);
    EXPECT_TRUE(overview->bars()[0].desks[1].active);
    EXPECT_FALSE(overview->bars()[0].desks[0].active);

    desks->endSwipeAnimation(t0 + 32);
    now = int64_t(t0 + 32);
    settle();
    settle();
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_EQ(State::Shown, overview->state());
    EXPECT_EQ(desk(1), desks->activeDesk());
    EXPECT_FALSE(node->hasDeskTransition());
    EXPECT_LT(indexOf(first), 0);
    EXPECT_GE(indexOf(second), 0);
}

TEST_F(OverviewTest, TheDeskBarScrollsInsteadOfShrinkingItsThumbnails)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    for (int i = 0; i < 20; ++i)
        ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    show();

    const auto &desksBar = overview->bars()[0].desks;
    ASSERT_EQ(21u, desksBar.size());
    // Full-size thumbnails (80 logical px tall, 100 wide at this output),
    // the strip simply runs off the right edge.
    EXPECT_DOUBLE_EQ(100, desksBar[0].bounds.width());
    EXPECT_GT(desksBar[20].bounds.x(), 1000);

    // Wheel over the bar scrolls the strip.
    const double before = desksBar[0].bounds.x();
    ASSERT_TRUE(overview->onPointerAxis(at(now), overview->bars()[0].bounds.center(),
                                        base::PointF(0, 5), true));
    EXPECT_LT(overview->bars()[0].desks[0].bounds.x(), before);

    // Switching to the last desk scrolls it into view.
    desks->activateDesk(desk(20), DesksSwitchSource::DeskRestored);
    const auto &last = overview->bars()[0].desks[20];
    EXPECT_GE(last.bounds.x(), 0);
    EXPECT_LE(last.bounds.right(), 1000);
    EXPECT_TRUE(last.active);
}

TEST_F(OverviewTest, LeavingTheOverviewEarlyRestoresFadedWindowOpacity)
{
    Window *floating = makeWindow(base::Rect(100, 100, 500, 400));
    floating->setAlwaysOnTop(true);
    auto *animation = static_cast<scene::WindowAnimation *>(floating->node());
    ASSERT_NE(nullptr, animation);
    show();
    overview->advance(double(now));
    ASSERT_FLOAT_EQ(0, animation->opacity());

    overview->exit();
    now += 100;
    overview->advance(double(now));
    ASSERT_LT(animation->opacity(), 1);

    // Ending the exit right here (as a desk switch immediately after the
    // exit key does) restores the opacity at once, not on some later frame.
    overview->exitImmediately();
    EXPECT_FLOAT_EQ(1, animation->opacity());
}

TEST_F(OverviewTest, HittingTheWallIsSkippedWhileTheOverviewIsUp)
{
    auto *switchNode = static_cast<scene::DeskSwitchNode *>(
            surfaceContainer->addChild(std::make_unique<scene::DeskSwitchNode>([this] {
                return now;
            })));
    manager.setDeskOverlays({node, switchNode, bar});
    desks->setSwitchNode(switchNode);
    desks->setScreenshotter([this](const std::function<void(render::Renderer &)> &paint) {
        paint(renderer);
        scene::DeskSwitchNode::Frames frames;
        frames["out"] = std::make_unique<FrameTexture>(kOutput.size());
        return frames;
    });
    makeWindow(base::Rect(100, 100, 500, 400));
    show();

    // Past the first desk while shown: no wall bounce over the overview.
    EXPECT_TRUE(desks->activateAdjacentDesk(true, DesksSwitchSource::DeskSwitchShortcut));
    EXPECT_FALSE(switchNode->isActive());
    EXPECT_EQ(State::Shown, overview->state());

    // Nor on the way out, mid-exit.
    overview->exit();
    EXPECT_EQ(State::Exiting, overview->state());
    EXPECT_TRUE(desks->activateAdjacentDesk(true, DesksSwitchSource::DeskSwitchShortcut));
    EXPECT_FALSE(switchNode->isActive());

    settle();
    EXPECT_EQ(State::Hidden, overview->state());
}

TEST_F(OverviewTest, OpeningTheOverviewStopsAWallHitInFlight)
{
    auto *switchNode = static_cast<scene::DeskSwitchNode *>(
            surfaceContainer->addChild(std::make_unique<scene::DeskSwitchNode>([this] {
                return now;
            })));
    manager.setDeskOverlays({node, switchNode, bar});
    desks->setSwitchNode(switchNode);
    desks->setScreenshotter([this](const std::function<void(render::Renderer &)> &paint) {
        paint(renderer);
        scene::DeskSwitchNode::Frames frames;
        frames["out"] = std::make_unique<FrameTexture>(kOutput.size());
        return frames;
    });
    makeWindow(base::Rect(100, 100, 500, 400));

    ASSERT_TRUE(desks->activateAdjacentDesk(true, DesksSwitchSource::DeskSwitchShortcut));
    ASSERT_TRUE(switchNode->isActive());

    overview->toggle();
    EXPECT_FALSE(switchNode->isActive());
    settle();
    EXPECT_EQ(State::Shown, overview->state());
}

TEST_F(OverviewTest, ClickingTheDeskItIsOnTakesItAway)
{
    Window *window = makeWindow(base::Rect(100, 100, 500, 400));
    show();
    click(overview->bars()[0].desks[0].bounds.center());
    EXPECT_EQ(State::Exiting, overview->state());
    EXPECT_EQ(desk(0), desks->activeDesk());
    EXPECT_EQ(window, active());
}

TEST_F(OverviewTest, AHoveredDeskIsNotRingedAndAPressedOneDimsWhileTheButtonIsOnIt)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    show();
    const auto other = [&] {
        return overview->bars()[0].desks[1];
    };
    const base::PointF on = other().bounds.center();
    moveTo(on);
    EXPECT_FALSE(other().highlighted);
    EXPECT_FALSE(other().pressed);
    EXPECT_TRUE(other().closeShown);

    input.onPointerButton(at(now), BTN_LEFT, true);
    EXPECT_TRUE(other().pressed);
    EXPECT_FALSE(other().highlighted);
    moveTo(on + base::PointF(0, 4));
    EXPECT_TRUE(other().pressed);
    moveTo(on + base::PointF(0, 40));
    EXPECT_FALSE(other().pressed);
    EXPECT_TRUE(other().dragged);
    input.onPointerButton(at(now), BTN_LEFT, false);
    EXPECT_FALSE(other().pressed);
    EXPECT_FALSE(other().dragged);
    EXPECT_EQ(desk(0), desks->activeDesk());
    EXPECT_EQ(State::Shown, overview->state());
}

TEST_F(OverviewTest, ALoneDeskPressedAndLeftDimsOnlyWhileTheButtonIsOnIt)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    show();
    const auto lone = [&] {
        return overview->bars()[0].desks[0];
    };
    const base::PointF on = lone().bounds.center();
    moveTo(on);
    input.onPointerButton(at(now), BTN_LEFT, true);
    EXPECT_TRUE(lone().pressed);
    moveTo(on + base::PointF(0, 200));
    EXPECT_FALSE(lone().pressed);
    EXPECT_FALSE(lone().dragged);
    moveTo(on);
    EXPECT_TRUE(lone().pressed);
    moveTo(on + base::PointF(0, 200));
    input.onPointerButton(at(now), BTN_LEFT, false);
    EXPECT_FALSE(lone().pressed);
    EXPECT_EQ(State::Shown, overview->state());
}

TEST_F(OverviewTest, ADeskDraggedAlongTheBarTakesItsNewPlaceAndTheNamesFollowTheOrder)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    Desk *first = desk(0);
    Desk *second = desk(1);
    Desk *third = desk(2);
    show();
    const auto slots = overview->bars()[0].desks;
    ASSERT_EQ(3u, slots.size());
    const auto desksShown = [&] {
        return overview->bars()[0].desks;
    };

    const base::PointF from = slots[0].bounds.center();
    moveTo(from);
    input.onPointerButton(at(now), BTN_LEFT, true);
    moveTo(from + base::PointF(30, 120));
    auto shown = desksShown();
    ASSERT_EQ(3u, shown.size());
    EXPECT_TRUE(shown[0].dragged);
    EXPECT_EQ(slots[0].bounds.translated(30, 0), shown[0].bounds);
    EXPECT_EQ("Desk 1", shown[0].name);

    const double step = slots[1].bounds.x() - slots[0].bounds.x();
    moveTo(from + base::PointF(step * 0.6, 0));
    shown = desksShown();
    EXPECT_EQ(uintptr_t(second), shown[0].id);
    EXPECT_EQ(slots[0].bounds, shown[0].bounds);
    EXPECT_EQ(uintptr_t(first), shown[1].id);
    EXPECT_TRUE(shown[1].dragged);

    moveTo(from + base::PointF(step * 5, 0));
    shown = desksShown();
    EXPECT_EQ(uintptr_t(first), shown[2].id);
    EXPECT_EQ(slots[2].bounds, shown[2].bounds);
    input.onPointerButton(at(now), BTN_LEFT, false);

    EXPECT_EQ(second, desk(0));
    EXPECT_EQ(third, desk(1));
    EXPECT_EQ(first, desk(2));
    EXPECT_EQ(State::Shown, overview->state());
    EXPECT_EQ(first, desks->activeDesk());
    shown = desksShown();
    ASSERT_EQ(3u, shown.size());
    for (size_t index = 0; index < shown.size(); ++index) {
        EXPECT_FALSE(shown[index].dragged);
        EXPECT_EQ(slots[index].bounds, shown[index].bounds);
        EXPECT_EQ("Desk " + std::to_string(index + 1), shown[index].name);
    }
    EXPECT_EQ(uintptr_t(first), shown[2].id);
    EXPECT_TRUE(shown[2].active);
}

TEST_F(OverviewTest, ADeskDroppedWhereItWasStaysAndIsNotClicked)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    Desk *second = desk(1);
    show();
    const base::PointF from = overview->bars()[0].desks[1].bounds.center();
    moveTo(from);
    input.onPointerButton(at(now), BTN_LEFT, true);
    moveTo(from + base::PointF(20, 0));
    moveTo(from);
    input.onPointerButton(at(now), BTN_LEFT, false);
    EXPECT_EQ(second, desk(1));
    EXPECT_EQ(desk(0), desks->activeDesk());
    EXPECT_EQ(State::Shown, overview->state());
    EXPECT_FALSE(overview->bars()[0].desks[1].dragged);
}

TEST_F(OverviewTest, AWindowDraggedOntoADeskMovesThere)
{
    Window *moved = makeWindow(base::Rect(100, 100, 500, 400));
    Window *stays = makeWindow(base::Rect(300, 200, 500, 400));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    show();
    const base::PointF from = placeOf(moved).center();
    const base::PointF to = overview->bars()[0].desks[1].bounds.center();
    moveTo(from);
    input.onPointerButton(at(now), BTN_LEFT, true);
    for (int step = 1; step <= 10; ++step)
        moveTo(from + (to - from) * step / 10);
    EXPECT_TRUE(overview->bars()[0].desks[1].highlighted);
    input.onPointerButton(at(now), BTN_LEFT, false);
    EXPECT_EQ(desk(1), desks->deskOf(moved));
    EXPECT_EQ(desk(0), desks->activeDesk());
    EXPECT_EQ(State::Shown, overview->state());
    ASSERT_EQ(1u, overview->items().size());
    EXPECT_EQ(stays, overview->items()[0].window);
}

TEST_F(OverviewTest, AWindowLetGoElsewhereGoesBack)
{
    Window *window = makeWindow(base::Rect(100, 100, 500, 400));
    show();
    const base::RectF place = placeOf(window);
    moveTo(place.center());
    input.onPointerButton(at(now), BTN_LEFT, true);
    moveTo(place.center() + base::PointF(60, 40));
    input.onPointerButton(at(now), BTN_LEFT, false);
    EXPECT_EQ(State::Shown, overview->state());
    EXPECT_EQ(place, placeOf(window));
    EXPECT_EQ(desk(0), desks->deskOf(window));
}

TEST_F(OverviewTest, ThreeFingersUpFollowAndDownLeave)
{
    Window *window = makeWindow(base::Rect(0, 30, 1000, 740));
    WmGestureHandler gestures(desks, {}, overview);
    input.setGestureFilter(&gestures);
    const auto swipe = [this](double mm) {
        const base::PointF travel(0, mm / WmGestureHandler::kMmPerUnacceleratedUnit);
        input.onPointerGestureUpdate(at(now), input::GestureType::Swipe, travel * 5, travel, 1, 0);
    };

    input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
    swipe(10);
    EXPECT_EQ(State::Hidden, overview->state());
    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);

    const auto hold = [&](double direction) {
        for (int step = 0; step < 3; ++step) {
            now += 10;
            swipe(0.05 * direction);
        }
    };

    input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
    for (int step = 0; step < 6; ++step) {
        now += 10;
        swipe(-WmGestureHandler::kOverviewSwipeLengthMm * 0.1);
    }
    hold(-1);
    EXPECT_EQ(State::Entering, overview->state());
    const double progress = node->progress(double(now) + 5);
    EXPECT_NEAR(0.6, progress, 0.05);
    const base::RectF halfway = node->presentedRect(0, progress, double(now));
    EXPECT_LT(halfway.width(), window->bounds().width());
    EXPECT_GT(halfway.width(), placeOf(window).width());
    now += 200;
    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
    settle();
    EXPECT_EQ(State::Shown, overview->state());

    input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
    for (int step = 0; step < 3; ++step) {
        now += 10;
        swipe(WmGestureHandler::kOverviewSwipeLengthMm * 0.1);
    }
    hold(1);
    now += 200;
    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
    settle();
    EXPECT_EQ(State::Shown, overview->state());

    input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
    for (int step = 0; step < 3; ++step) {
        now += 8;
        swipe(WmGestureHandler::kOverviewSwipeLengthMm * 0.1);
    }
    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
    EXPECT_EQ(State::Exiting, overview->state());
    settle();
    EXPECT_EQ(State::Hidden, overview->state());
    input.setGestureFilter(nullptr);
}

TEST_F(OverviewTest, AFlickInOneEventBringsItIn)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    WmGestureHandler gestures(desks, {}, overview);
    input.setGestureFilter(&gestures);

    input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
    now += 8;
    const base::PointF travel(0, -6 / WmGestureHandler::kMmPerUnacceleratedUnit);
    input.onPointerGestureUpdate(at(now), input::GestureType::Swipe, travel * 5, travel, 1, 0);
    now += 9;
    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
    EXPECT_EQ(State::Entering, overview->state());
    settle();
    EXPECT_EQ(State::Shown, overview->state());
    input.setGestureFilter(nullptr);
}

TEST_F(OverviewTest, SlowFingersPastTheThresholdMoveItWithoutAJump)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    show();
    WmGestureHandler gestures(desks, {}, overview);
    input.setGestureFilter(&gestures);
    const double step = 0.5;
    const double length = WmGestureHandler::kOverviewSwipeLengthMm;

    input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
    double previous = 1;
    double travel = 0;
    while (travel < 4 * WmGestureHandler::kContinuousGestureMoveThresholdMm) {
        now += 10;
        travel += step;
        const base::PointF delta(0, step / WmGestureHandler::kMmPerUnacceleratedUnit);
        input.onPointerGestureUpdate(at(now), input::GestureType::Swipe, delta * 5, delta, 1, 0);
        const double progress = node->progress(double(now) + 5);
        if (travel > WmGestureHandler::kContinuousGestureMoveThresholdMm)
            EXPECT_LT(progress, previous);
        EXPECT_LE(previous - progress, 2 * step / length + 1e-9);
        previous = progress;
    }
    EXPECT_NEAR(1 - travel / length, previous, 1e-9);
    input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
    settle();
    input.setGestureFilter(nullptr);
}

TEST_F(OverviewTest, EveryDeskPreviewShowsItsWindows)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    Window *there = makeWindow(base::Rect(200, 100, 500, 400));
    desks->activateDesk(desk(0), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_FALSE(there->isVisible());
    show();
    bar->invalidatePreviews();
    paint();
    paint();
    EXPECT_TRUE(drewContentOf(there));
}

TEST_F(OverviewTest, ADraggedWindowShrinksOnItsWayToTheBar)
{
    Window *window = makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    show();
    const base::RectF place = placeOf(window);
    const int index = indexOf(window);
    const auto dragged = [&] {
        return node->presentedRect(index, 1, double(now));
    };
    moveTo(place.center());
    input.onPointerButton(at(now), BTN_LEFT, true);
    moveTo(place.center() + base::PointF(40, 10));
    EXPECT_EQ(place.size(), dragged().size());
    EXPECT_TRUE(dragged().contains(place.center() + base::PointF(40, 10)));
    moveTo(place.center() + base::PointF(-40, 0));
    EXPECT_EQ(place.size(), dragged().size());

    const auto bar = overview->bars()[0];
    const double expanded = 124;
    const base::PointF onBar = bar.desks[1].bounds.center();
    moveTo(onBar);
    EXPECT_NEAR(500 * expanded / 800, dragged().width(), 0.01);
    EXPECT_NEAR(400 * expanded / 800, dragged().height(), 0.01);
    EXPECT_TRUE(dragged().contains(onBar));

    const base::PointF between(onBar.x(), (place.center().y() + bar.bounds.top() + expanded) / 2);
    moveTo(between);
    EXPECT_NEAR((place.width() + 500 * expanded / 800) / 2, dragged().width(), 0.01);
    input.onPointerButton(at(now), BTN_LEFT, false);
}

TEST_F(OverviewTest, GlassIsDrawnWhereTheWindowIsShown)
{
    Window *window = makeWindow(base::Rect(100, 100, 500, 400));
    compositor::Surface *surface = window->rootSurface();
    surface->setBackgroundBlur(base::Rect(0, 0, 100, 400), 10);
    surface->commit();
    compositor.updateTextures(renderer);
    show();
    renderer.blurs.clear();
    paint();
    const base::RectF place = placeOf(window);
    const double scale = place.width() / 500;
    ASSERT_EQ(2, renderer.blurs.size());
    EXPECT_EQ(base::RectF(place.topLeft(), base::SizeF(100, 400) * scale).toEnclosingRect(),
              renderer.blurs[0]);
    EXPECT_EQ(overview->bars()[0].newDesk.toEnclosingRect(), renderer.blurs[1]);
}

TEST_F(OverviewTest, ABlurredWindowIsNotDrawnAgainEachTimeItComesIn)
{
    Window *window = makeWindow(base::Rect(100, 100, 500, 400));
    compositor::Surface *surface = window->rootSurface();
    surface->setBackgroundBlur(base::Rect(0, 0, 100, 400), 10);
    surface->commit();
    compositor.updateTextures(renderer);
    paint();
    show();
    overview->exit();
    settle();
    ASSERT_EQ(State::Hidden, overview->state());

    ASSERT_TRUE(overview->enter());
    paint();
    EXPECT_FALSE(drewContentOf(window));
}

TEST_F(OverviewTest, APreviewsCloseButtonCombinesItsDeskIntoTheNext)
{
    Window *here = makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    Window *there = makeWindow(base::Rect(200, 100, 500, 400));
    desks->activateDesk(desk(0), DesksSwitchSource::DeskSwitchShortcut);
    show();
    ASSERT_EQ(1u, overview->items().size());

    const base::RectF preview = overview->bars()[0].desks[1].bounds;
    moveTo(preview.center());
    EXPECT_FALSE(overview->bars()[0].desks[0].closeShown);
    EXPECT_TRUE(overview->bars()[0].desks[1].closeShown);
    EXPECT_FALSE(overview->bars()[0].desks[1].closeHovered);
    const base::RectF button = scene::OverviewDeskBarNode::closeButtonRect(preview);
    EXPECT_EQ(preview.left() - scene::OverviewDeskBarNode::kCloseOverhangX, button.left());
    EXPECT_EQ(preview.top() - scene::OverviewDeskBarNode::kCloseOverhangY, button.top());
    moveTo(button.center());
    EXPECT_TRUE(overview->bars()[0].desks[1].closeHovered);

    click(button.center());
    ASSERT_EQ(1u, desks->desks().size());
    EXPECT_EQ(desk(0), desks->deskOf(there));
    EXPECT_EQ(State::Shown, overview->state());
    EXPECT_EQ(2u, overview->items().size());
    EXPECT_GE(indexOf(here), 0);
    moveTo(overview->bars()[0].desks[0].bounds.center());
    EXPECT_FALSE(overview->bars()[0].desks[0].closeShown);
}

TEST_F(OverviewTest, TheCloseButtonsOverhangPastItsPreviewHitsIt)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    show();
    const auto &bar = overview->bars()[0];
    const base::RectF first = bar.desks[0].bounds;
    const base::RectF preview = bar.desks[1].bounds;
    const base::RectF button = scene::OverviewDeskBarNode::closeButtonRect(preview);
    EXPECT_GT(button.left(), first.right());
    EXPECT_GE(button.top(), bar.bounds.top());
    EXPECT_GE(scene::OverviewDeskBarNode::closeButtonRect(first).left(), bar.bounds.left());

    const base::PointF outside(preview.left() - scene::OverviewDeskBarNode::kCloseOverhangX / 2,
                               preview.top() + 4);
    ASSERT_FALSE(preview.contains(outside));
    ASSERT_TRUE(button.contains(outside));
    // A button that was never shown cannot be hit.
    EXPECT_EQ(OverviewController::Hit::Type::Bar, overview->hitTest(outside).type);
    moveTo(preview.center());
    ASSERT_TRUE(overview->bars()[0].desks[1].closeShown);
    const OverviewController::Hit hit = overview->hitTest(outside);
    EXPECT_EQ(OverviewController::Hit::Type::DeskClose, hit.type);
    EXPECT_EQ(1, hit.index);
    const base::PointF beside(button.left() - 1, outside.y());
    EXPECT_EQ(OverviewController::Hit::Type::Bar, overview->hitTest(beside).type);

    moveTo(outside);
    EXPECT_TRUE(overview->bars()[0].desks[1].closeShown);
    EXPECT_TRUE(overview->bars()[0].desks[1].closeHovered);
    input.onPointerButton(at(now), BTN_LEFT, true);
    EXPECT_TRUE(overview->bars()[0].desks[1].closePressed);
    EXPECT_FALSE(overview->bars()[0].desks[1].pressed);
    input.onPointerButton(at(now), BTN_LEFT, false);
    ASSERT_EQ(1u, desks->desks().size());

    const base::RectF only = overview->bars()[0].desks[0].bounds;
    const base::PointF overhang(only.left() - scene::OverviewDeskBarNode::kCloseOverhangX / 2,
                                only.top() + 4);
    EXPECT_EQ(OverviewController::Hit::Type::Bar, overview->hitTest(overhang).type);
}

TEST_F(OverviewTest, ClosingTheActiveDeskSwitchesAtOnceWithoutTheRemovalStrip)
{
    auto *switchNode = static_cast<scene::DeskSwitchNode *>(
            surfaceContainer->addChild(std::make_unique<scene::DeskSwitchNode>([this] {
                return now;
            })));
    manager.setDeskOverlays({node, switchNode, bar});
    desks->setSwitchNode(switchNode);
    desks->setScreenshotter([this](const std::function<void(render::Renderer &)> &paint) {
        paint(renderer);
        scene::DeskSwitchNode::Frames frames;
        frames["out"] = std::make_unique<FrameTexture>(kOutput.size());
        return frames;
    });
    Window *here = makeWindow(base::Rect(100, 100, 500, 400));
    show();

    click(overview->bars()[0].newDesk.center());
    ASSERT_EQ(2u, desks->desks().size());
    desks->activateDesk(desk(1), DesksSwitchSource::MiniViewButton);
    settle();
    ASSERT_EQ(desk(1), desks->activeDesk());
    ASSERT_EQ(nullptr, desks->animation());
    ASSERT_EQ(State::Shown, overview->state());
    EXPECT_TRUE(overview->items().empty());

    moveTo(overview->bars()[0].desks[1].bounds.center());
    const base::RectF preview = overview->bars()[0].desks[1].bounds;
    moveTo(preview.center());
    click(scene::OverviewDeskBarNode::closeButtonRect(preview).center());
    EXPECT_EQ(nullptr, desks->animation());
    EXPECT_FALSE(switchNode->isActive());
    ASSERT_EQ(1u, desks->desks().size());
    EXPECT_EQ(desk(0), desks->activeDesk());
    EXPECT_EQ(State::Shown, overview->state());
    ASSERT_EQ(1u, overview->items().size());
    EXPECT_EQ(here, overview->items()[0].window);
    paint();
    EXPECT_TRUE(drewContentOf(here));
}

TEST_F(OverviewTest, ClickingPlusKeepsItUnderThePointerForTheNextClick)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    show();

    const base::RectF plus = overview->bars()[0].newDesk;
    click(plus.center());
    ASSERT_EQ(2u, desks->desks().size());
    // The + has not moved: the row shifted left and the new desk sits
    // immediately to its left.
    EXPECT_EQ(plus, overview->bars()[0].newDesk);
    EXPECT_EQ(plus.left(),
              overview->bars()[0].desks[1].bounds.right() + 26);

    click(plus.center());
    ASSERT_EQ(3u, desks->desks().size());
    EXPECT_EQ(plus, overview->bars()[0].newDesk);

    // Leaving the + while the row still fits centers it again.
    moveTo(base::PointF(100, 300));
    EXPECT_NEAR(overview->bars()[0].desks.front().bounds.left(),
                kOutput.right() - overview->bars()[0].newDesk.right(), 1);
    const base::RectF centeredPlus = overview->bars()[0].newDesk;

    // However many desks are added, the + stays put under the pointer
    // and the row spills off the left edge of the screen instead.
    for (int count = 4; count <= 9; ++count) {
        click(centeredPlus.center());
        ASSERT_EQ(static_cast<size_t>(count), desks->desks().size());
        EXPECT_EQ(centeredPlus, overview->bars()[0].newDesk);
    }
    EXPECT_LT(overview->bars()[0].desks.front().bounds.left(), 0);

    // Too wide to center now: leaving the + sends it far right instead.
    moveTo(base::PointF(100, 300));
    EXPECT_NEAR(overview->bars()[0].newDesk.right(), kOutput.right() - 24, 1);
}

TEST_F(OverviewTest, ClickingPlusKeepsItUnderThePointerWhenTheRowStartsOverflowing)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    for (int index = 0; index < 6; ++index)
        ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    ASSERT_EQ(7u, desks->desks().size());
    show();

    // The first + click of the session is the one that first overflows
    // the bar: the + must not jump then either.
    const base::RectF plus = overview->bars()[0].newDesk;
    click(plus.center());
    ASSERT_EQ(8u, desks->desks().size());
    EXPECT_EQ(plus, overview->bars()[0].newDesk);

    click(plus.center());
    ASSERT_EQ(9u, desks->desks().size());
    EXPECT_EQ(plus, overview->bars()[0].newDesk);
}

TEST_F(OverviewTest, ClosingADeskLeavesTheNextCloseButtonUnderThePointer)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    show();

    const base::RectF preview = overview->bars()[0].desks[1].bounds;
    moveTo(preview.center());
    const base::RectF button = scene::OverviewDeskBarNode::closeButtonRect(preview);
    // Click left of the button's center, outside the preview: the next
    // close button must still appear under the pointer on its own.
    const base::PointF leftOfButton(button.left() + 2, button.center().y());
    moveTo(leftOfButton);
    click(leftOfButton);
    ASSERT_EQ(2u, desks->desks().size());

    // The right neighbour slid into the removed desk's place: its close
    // button is exactly where the pointer already is, already shown.
    EXPECT_EQ(button, scene::OverviewDeskBarNode::closeButtonRect(overview->bars()[0].desks[1].bounds));
    EXPECT_TRUE(overview->bars()[0].desks[1].closeShown);
    EXPECT_TRUE(overview->bars()[0].desks[1].closeHovered);
    click(leftOfButton);
    EXPECT_EQ(1u, desks->desks().size());

    // Hand off the button and the row settles back to centered.
    moveTo(base::PointF(100, 300));
    EXPECT_NEAR(overview->bars()[0].desks.front().bounds.left(),
                kOutput.right() - overview->bars()[0].newDesk.right(), 1);
}

TEST_F(OverviewTest, ClosingTheLastDeskLeavesTheLeftCloseButtonUnderThePointer)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    show();

    const base::RectF preview = overview->bars()[0].desks[1].bounds;
    moveTo(preview.center());
    const base::RectF button = scene::OverviewDeskBarNode::closeButtonRect(preview);
    moveTo(button.center());
    click(button.center());
    ASSERT_EQ(1u, desks->desks().size());

    // No right neighbour: the left one slid right into its place.
    EXPECT_EQ(button, scene::OverviewDeskBarNode::closeButtonRect(overview->bars()[0].desks[0].bounds));
}

TEST_F(OverviewTest, AHundredDesksDoNotRenderOffscreenBarPreviews)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    for (int index = 0; index < 99; ++index)
        ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    show();
    settle();

    renderer.textureCalls = 0;
    paint();

    // The bar is scrollable and 100 desks exist, but only visible bar
    // thumbnails and leaving previews may render; offscreen thumbnails
    // must not be captured or painted just because the model has them.
    EXPECT_LT(renderer.textureCalls, 10);
    EXPECT_EQ(100u, desks->desks().size());
}

TEST_F(OverviewTest, ClosingNearTheRightEdgeKeepsTheNextCloseButtonUnderThePointer)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    for (int index = 0; index < 20; ++index)
        ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    show();
    // Scroll to the very end: the last desk's right edge is at the room's.
    desks->activateDesk(desk(20), DesksSwitchSource::DeskRestored);
    ASSERT_LE(overview->bars()[0].desks[20].bounds.right(), 1000);

    // Start deleting a bit left of the rightmost desk.
    const base::RectF preview = overview->bars()[0].desks[18].bounds;
    moveTo(preview.center());
    const base::RectF button = scene::OverviewDeskBarNode::closeButtonRect(preview);
    const base::PointF leftOfButton(button.left() + 2, button.center().y());
    moveTo(leftOfButton);
    click(leftOfButton);
    ASSERT_EQ(20u, desks->desks().size());

    // The right neighbour's close button is exactly where the pointer is,
    // even though the row end has reached the screen edge.
    EXPECT_EQ(button,
              scene::OverviewDeskBarNode::closeButtonRect(overview->bars()[0].desks[18].bounds));
    EXPECT_TRUE(overview->bars()[0].desks[18].closeHovered);
    click(leftOfButton);
    EXPECT_EQ(19u, desks->desks().size());
    EXPECT_EQ(button,
              scene::OverviewDeskBarNode::closeButtonRect(overview->bars()[0].desks[18].bounds));
}

TEST_F(OverviewTest, SwitchingDesksWhileExitingStillAnimates)
{
    auto *switchNode = static_cast<scene::DeskSwitchNode *>(
            surfaceContainer->addChild(std::make_unique<scene::DeskSwitchNode>([this] {
                return now;
            })));
    manager.setDeskOverlays({node, switchNode, bar});
    desks->setSwitchNode(switchNode);
    desks->setScreenshotter([this](const std::function<void(render::Renderer &)> &paint) {
        paint(renderer);
        scene::DeskSwitchNode::Frames frames;
        frames["out"] = std::make_unique<FrameTexture>(kOutput.size());
        return frames;
    });
    makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_NE(nullptr, desks->newDesk(DesksCreationRemovalSource::Keyboard));
    show();

    // On the way out, immediately switch desks: the switch must slide
    // the real desks instead of landing instantly through the
    // departing overview.
    overview->exit();
    ASSERT_EQ(OverviewController::State::Exiting, overview->state());
    desks->activateDesk(desk(1), DesksSwitchSource::DeskSwitchShortcut);
    ASSERT_NE(nullptr, desks->animation());
    EXPECT_TRUE(switchNode->isLive());
    EXPECT_EQ(OverviewController::State::Hidden, overview->state());

    settle();
    EXPECT_EQ(nullptr, desks->animation());
    ASSERT_EQ(desk(1), desks->activeDesk());
}

TEST_F(OverviewTest, EvenOneDeskGetsAPreview)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    show();
    ASSERT_EQ(1u, overview->bars().size());
    const auto one = overview->bars()[0];
    ASSERT_EQ(1u, one.desks.size());
    EXPECT_TRUE(one.desks[0].active);
    const base::RectF preview = one.desks[0].bounds;
    EXPECT_NEAR(double(kOutput.width()) / kOutput.height(), preview.width() / preview.height(),
                0.02);
    EXPECT_EQ(preview.height(), one.newDesk.height());
    EXPECT_NEAR(preview.width() / 2, one.newDesk.width(), 1);
    const base::RectF place = overview->items()[0].bounds;

    click(one.newDesk.center());
    EXPECT_EQ(2u, desks->desks().size());
    EXPECT_EQ(desk(0), desks->activeDesk());
    EXPECT_EQ(State::Shown, overview->state());
    EXPECT_EQ(2u, overview->bars()[0].desks.size());
    EXPECT_EQ(one.bounds.height(), overview->bars()[0].bounds.height());
    now += 1500;
    EXPECT_EQ(place, overview->items()[0].bounds);
}

TEST_F(OverviewTest, AWindowDroppedOnNewGoesToANewDesk)
{
    Window *window = makeWindow(base::Rect(100, 100, 500, 400));
    makeWindow(base::Rect(300, 200, 500, 400));
    show();
    const base::PointF from = placeOf(window).center();
    const base::PointF to = overview->bars()[0].newDesk.center();
    moveTo(from);
    input.onPointerButton(at(now), BTN_LEFT, true);
    for (int step = 1; step <= 10; ++step)
        moveTo(from + (to - from) * step / 10);
    EXPECT_TRUE(overview->bars()[0].newDeskHighlighted);
    input.onPointerButton(at(now), BTN_LEFT, false);
    ASSERT_EQ(2u, desks->desks().size());
    EXPECT_EQ(desk(1), desks->deskOf(window));
    EXPECT_EQ(desk(0), desks->activeDesk());
}

TEST_F(OverviewTest, TheCursorIsTheDefaultOneThroughout)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_FALSE(seat.cursorOverride().has_value());
    ASSERT_TRUE(overview->enter());
    EXPECT_EQ(input::CursorShape::Default, seat.cursorOverride());
    settle();
    key(KEY_ESC);
    EXPECT_EQ(State::Exiting, overview->state());
    EXPECT_EQ(input::CursorShape::Default, seat.cursorOverride());
    settle();
    EXPECT_EQ(State::Hidden, overview->state());
    EXPECT_FALSE(seat.cursorOverride().has_value());
}

TEST_F(OverviewTest, ThreeFingersDownOverAWindowBringItToTheFront)
{
    Window *below = makeWindow(base::Rect(100, 100, 500, 400));
    Window *above = makeWindow(base::Rect(300, 200, 500, 400));
    WmGestureHandler gestures(desks, {}, overview);
    input.setGestureFilter(&gestures);
    const auto swipe = [this](double mm) {
        const base::PointF travel(0, mm / WmGestureHandler::kMmPerUnacceleratedUnit);
        input.onPointerGestureUpdate(at(now), input::GestureType::Swipe, travel * 5, travel, 1, 0);
    };
    const auto flickDown = [&] {
        input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
        for (int step = 0; step < 3; ++step) {
            now += 8;
            swipe(WmGestureHandler::kOverviewSwipeLengthMm * 0.1);
        }
        input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
        settle();
    };

    show();
    moveTo(base::PointF(990, 790));
    flickDown();
    EXPECT_EQ(State::Hidden, overview->state());
    EXPECT_EQ(above, active());

    show();
    moveTo(placeOf(below).center());
    ASSERT_EQ(indexOf(below), overview->hovered());
    flickDown();
    EXPECT_EQ(State::Hidden, overview->state());
    EXPECT_EQ(below, active());
    input.setGestureFilter(nullptr);
}

TEST_F(OverviewTest, AClickWhileItComesInTakesTheWindowUnderThePointer)
{
    Window *first = makeWindow(base::Rect(100, 100, 400, 300));
    Window *second = makeWindow(base::Rect(500, 300, 400, 300));
    ASSERT_EQ(second, active());
    ASSERT_TRUE(overview->enter());
    paint();
    now += 120;
    const double progress = node->progress(double(now));
    ASSERT_GT(progress, 0.1);
    ASSERT_LT(progress, 0.9);
    ASSERT_EQ(State::Entering, overview->state());
    const base::RectF drawn = node->presentedRect(indexOf(first), progress, double(now));
    click(drawn.center());
    EXPECT_EQ(State::Exiting, overview->state());
    EXPECT_EQ(first, active());
}

TEST_F(OverviewTest, AClickedWindowIsDrawnOverTheRestAllTheWayOut)
{
    Window *behind = makeWindow(base::Rect(100, 100, 600, 400));
    Window *front = makeWindow(base::Rect(300, 200, 600, 400));
    ASSERT_EQ(front, active());
    show();
    click(placeOf(behind).center());
    ASSERT_EQ(State::Exiting, overview->state());
    EXPECT_EQ(behind, active());
    ASSERT_EQ(2u, overview->items().size());
    EXPECT_EQ(behind, overview->items().back().window);
    for (int step = 0; step < 6; ++step) {
        now += 40;
        paint();
        const auto drawnAt = [this](const Window *window) {
            const render::Texture *texture = window->rootSurface()->node()->texture();
            int last = -1;
            for (size_t i = 0; i < renderer.calls.size(); ++i) {
                const render::Texture *drawn = renderer.calls[i].texture;
                const auto cached = renderer.contents.find(drawn);
                if (drawn && (drawn == texture || (cached != renderer.contents.end() && cached->second == texture)))
                    last = int(i);
            }
            return last;
        };
        if (overview->state() != State::Exiting)
            break;
        ASSERT_GE(drawnAt(behind), 0);
        ASSERT_GE(drawnAt(front), 0);
        EXPECT_GT(drawnAt(behind), drawnAt(front)) << "step " << step;
    }
    settle();
    EXPECT_EQ(State::Hidden, overview->state());
    EXPECT_EQ(behind, active());
    EXPECT_EQ(behind, manager.windows().back());
}

TEST_F(OverviewTest, AClickKeepsEveryWindowsPlaceOnTheWayOut)
{
    Window *behind = makeWindow(base::Rect(300, 200, 400, 300));
    Window *front = makeWindow(base::Rect(100, 100, 800, 500));
    ASSERT_EQ(front, active());
    show();
    const base::RectF behindPlace = placeOf(behind);
    const base::RectF frontPlace = placeOf(front);
    ASSERT_NE(behindPlace, frontPlace);
    click(behindPlace.center());
    ASSERT_EQ(State::Exiting, overview->state());
    EXPECT_EQ(behindPlace, placeOf(behind));
    EXPECT_EQ(frontPlace, placeOf(front));
    now += 40;
    paint();
    const double progress = node->progress(double(now));
    const base::RectF drawn = node->presentedRect(indexOf(behind), progress, double(now));
    const base::RectF straight = lerp(base::RectF(behind->bounds()), behindPlace, progress);
    EXPECT_NEAR(straight.x(), drawn.x(), 1e-6);
    EXPECT_NEAR(straight.y(), drawn.y(), 1e-6);
}

TEST_F(OverviewTest, TheShortcutTurnsItAroundWhereverItIs)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    ASSERT_TRUE(overview->enter());
    paint();
    for (const State heading : {State::Exiting, State::Entering, State::Exiting}) {
        now += 50;
        const double before = node->progress(double(now));
        overview->toggle();
        EXPECT_EQ(heading, overview->state());
        EXPECT_NEAR(before, node->progress(double(now)), 1e-9);
        paint();
    }
    overview->toggle();
    settle();
    EXPECT_EQ(State::Shown, overview->state());
}

TEST_F(OverviewTest, ASidewaysSwipeLandsItWhereItWasHeading)
{
    makeWindow(base::Rect(100, 100, 500, 400));
    WmGestureHandler gestures(desks, {}, overview);
    input.setGestureFilter(&gestures);
    const auto sideways = [this] {
        const base::PointF travel(10 / WmGestureHandler::kMmPerUnacceleratedUnit, 0);
        input.onPointerGestureBegin(at(now), input::GestureType::Swipe, 3);
        input.onPointerGestureUpdate(at(now), input::GestureType::Swipe, travel * 5, travel, 1,
                                     0);
        input.onPointerGestureEnd(at(now), input::GestureType::Swipe, false);
    };

    ASSERT_TRUE(overview->enter());
    paint();
    now += 60;
    ASSERT_EQ(State::Entering, overview->state());
    sideways();
    EXPECT_EQ(State::Shown, overview->state());
    EXPECT_EQ(1, node->progress(double(now)));

    key(KEY_ESC);
    paint();
    now += 60;
    ASSERT_EQ(State::Exiting, overview->state());
    sideways();
    EXPECT_EQ(State::Hidden, overview->state());
    input.setGestureFilter(nullptr);
}

TEST_F(OverviewTest, ANewOutputSizeLaysItOutAgainAtOnce)
{
    Window *first = makeWindow(base::Rect(100, 100, 500, 400));
    Window *second = makeWindow(base::Rect(300, 200, 500, 400));
    show();
    const base::RectF place = placeOf(second);
    moveTo(place.center());
    input.onPointerButton(at(now), BTN_LEFT, true);
    moveTo(place.center() + base::PointF(60, 40));

    const base::Rect kWide(0, 0, 1600, 800);
    manager.setOutputBounds(kWide);
    EXPECT_EQ(State::Shown, overview->state());
    EXPECT_EQ(kWide, node->geometry());
    EXPECT_EQ(kWide, bar->geometry());
    ASSERT_EQ(1u, overview->bars().size());
    EXPECT_EQ(kWide, overview->bars()[0].output);
    ASSERT_EQ(2u, overview->items().size());
    for (const Window *window : {first, second}) {
        EXPECT_TRUE(base::RectF(kWide).contains(placeOf(window)));
        EXPECT_EQ(placeOf(window), node->items()[indexOf(window)].to);
    }
    EXPECT_NE(place, placeOf(second));
    input.onPointerButton(at(now), BTN_LEFT, false);
    EXPECT_EQ(State::Shown, overview->state());
    EXPECT_EQ(desk(0), desks->deskOf(second));
}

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
            bounds,
            {},
            display::DisplayRotation::Normal,
            primary};
}

const base::Rect kSecondary(1000, 0, 800, 600);

} // namespace

class MultiOutputOverviewTest : public OverviewTest
{
protected:
    display::DisplayManager displays;
    uint64_t revision = 0;

    void SetUp() override
    {
        OverviewTest::SetUp();
        ASSERT_TRUE(displays.installHardware(
                {"instance",
                 "seat0",
                 1,
                 {physicalDisplay("a", kOutput.size()), physicalDisplay("b", kSecondary.size())}}));
        apply(true);
        manager.setDisplayManager(&displays);
    }

    void TearDown() override
    {
        manager.setDisplayManager(nullptr);
        OverviewTest::TearDown();
    }

    void apply(bool withSecondary)
    {
        std::vector<display::LogicalDisplay> logical {logicalDisplay("a", kOutput, true)};
        std::vector<display::DisplayPlacement> placements;
        if (withSecondary) {
            logical.push_back(logicalDisplay("b", kSecondary, false));
            placements.push_back({displayId("b"), displayId("a"), display::LayoutEdge::Right, 0});
        }
        ASSERT_TRUE(displays.installApplied(
                {"instance", 1, ++revision, {}, logical, placements}));
    }
};

TEST_F(MultiOutputOverviewTest, AnOutputGoingOrComingLaysItOutAgain)
{
    Window *here = makeWindow(base::Rect(100, 100, 500, 400));
    Window *there = makeWindow(base::Rect(1100, 100, 500, 400));
    show();
    ASSERT_EQ(2u, overview->bars().size());
    EXPECT_TRUE(base::RectF(kSecondary).contains(placeOf(there)));

    apply(false);
    EXPECT_EQ(State::Shown, overview->state());
    EXPECT_EQ(kOutput, node->geometry());
    ASSERT_EQ(1u, overview->bars().size());
    ASSERT_EQ(2u, overview->items().size());
    for (const Window *window : {here, there})
        EXPECT_TRUE(base::RectF(kOutput).contains(placeOf(window)));

    apply(true);
    const base::Rect both = kOutput.united(kSecondary);
    EXPECT_EQ(both, node->geometry());
    EXPECT_EQ(both, bar->geometry());
    ASSERT_EQ(2u, overview->bars().size());
    EXPECT_EQ(kSecondary, overview->bars()[1].output);
    EXPECT_EQ(2u, overview->items().size());
}
