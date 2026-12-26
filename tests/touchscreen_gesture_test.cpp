// SPDX-License-Identifier: BSD-3-Clause

#include "accelerator_test_fixture.h"
#include "input/touch.h"
#include "input/touch_delegate.h"
#include "wm/gestures/touchscreen_gesture_handler.h"

namespace {

struct TouchClient : input::TouchDelegate {
    int downs = 0;
    int ups = 0;
    int cancels = 0;
    int motions = 0;

    void onTouchDestroying(input::Touch *) override {}
    bool canAcceptTouchEventsForSurface(compositor::Surface *) const override { return true; }
    void onTouchDown(compositor::Surface *, input::Timestamp, int32_t, const base::PointF &) override
    {
        ++downs;
    }
    void onTouchUp(input::Timestamp, int32_t) override { ++ups; }
    void onTouchMotion(input::Timestamp, int32_t, const base::PointF &) override { ++motions; }
    void onTouchFrame() override {}
    void onTouchCancel() override { ++cancels; }
};

struct CycleView : wm::WindowCycleView {
    void showWindowCycle(const std::vector<wm::Window *> &, int, const std::string &) override {}
    void selectWindowCycleEntry(int) override {}
    void hideWindowCycle() override {}
    bool windowCycleViewContains(const base::PointF &) const override { return false; }
    int windowCycleEntryAt(const base::PointF &) const override { return -1; }
};

class TouchscreenGestureTest : public AcceleratorTest
{
protected:
    TouchClient client;
    input::Touch touch {&client, &seat};
    CycleView view;
    std::unique_ptr<wm::TouchscreenGestureHandler> handler;
    wm::OverviewController *overview = manager.overview();
    wm::Window *app = nullptr;

    void SetUp() override
    {
        AcceleratorTest::SetUp();
        auto *node = static_cast<scene::OverviewNode *>(surfaceContainer->addChild(
                std::make_unique<scene::OverviewNode>([this] { return time; })));
        auto *bar = static_cast<scene::OverviewDeskBarNode *>(
                surfaceContainer->addChild(std::make_unique<scene::OverviewDeskBarNode>(node)));
        manager.setDeskOverlays({node, bar});
        overview->setNodes(node, bar);
        overview->setNext(filter.get());
        input.setEventSink(overview);
        cycle->setView(&view);
        handler = std::make_unique<wm::TouchscreenGestureHandler>(&manager, cycle.get());
        input.setTouchscreenGestureFilter(handler.get());
        teardown.setInputManager(&input);
        app = makeWindow({250, 200, 500, 400});
        manager.activation()->activate(app);
    }

    void TearDown() override
    {
        input.setTouchscreenGestureFilter(nullptr);
        cycle->setView(nullptr);
        AcceleratorTest::TearDown();
    }

    void down(int count)
    {
        for (int id = 0; id < count; ++id)
            input.onTouchDown(at(time), id, {0.4 + id * 0.1, 0.6});
        input.onTouchFrame(at(time));
    }

    void move(double dx, double dy, int count = 3)
    {
        time += 20;
        for (int id = count - 1; id >= 0; --id)
            input.onTouchMotion(at(time), id, {0.4 + id * 0.1 + dx, 0.6 + dy});
        input.onTouchFrame(at(time));
    }

    void lift(int count)
    {
        time += 150;
        for (int id = 0; id < count; ++id)
            input.onTouchUp(at(time), id);
        input.onTouchFrame(at(time));
    }
};

TEST_F(TouchscreenGestureTest, OrdinaryTouchDoesNotWaitForRecognition)
{
    down(2);
    input.onTouchMotion(at(10), 0, {0.39, 0.60});
    input.onTouchMotion(at(10), 1, {0.51, 0.60});
    EXPECT_EQ(2, client.motions);
    input.onTouchFrame(at(10));
    lift(2);
    EXPECT_EQ(2, client.ups);
    EXPECT_EQ(0, client.cancels);
}

TEST_F(TouchscreenGestureTest, InputMethodSurfacesKeepAllTheirContacts)
{
    auto *layer = scene.root()->addChild(std::make_unique<scene::Node>("input-method"));
    compositor.setInputMethodContainer(layer);
    auto *panel = makeSurface({400, 180});
    panel->reparentNode(layer);
    panel->setPosition({300, 400});
    down(3);
    move(0, -0.3);
    lift(3);
    EXPECT_FALSE(overview->isActive());
    EXPECT_EQ(3, client.ups);
    EXPECT_EQ(0, client.cancels);
}

TEST_F(TouchscreenGestureTest, WithoutOptInThreeFingersStillReachTheClient)
{
    input.setTouchscreenGestureFilter(nullptr);
    down(3);
    move(0, -0.3);
    lift(3);
    EXPECT_FALSE(overview->isActive());
    EXPECT_EQ(3, client.motions);
    EXPECT_EQ(3, client.ups);
    EXPECT_EQ(0, client.cancels);
}

TEST_F(TouchscreenGestureTest, LateContactsAndSeparateDevicesCannotCombine)
{
    down(2);
    input.onTouchDown(at(300), 2, {0.6, 0.6});
    time = 300;
    move(0, -0.3);
    lift(3);
    down(2);
    input.onTouchDown(at(time), 2, {0.6, 0.6}, &client);
    move(0, -0.3);
    lift(3);
    down(2);
    move(0, -0.1, 2);
    input.onTouchDown(at(time), 2, {0.6, 0.5});
    move(0, -0.4);
    lift(3);
    EXPECT_FALSE(overview->isActive());
    EXPECT_EQ(9, client.ups);
    EXPECT_EQ(0, client.cancels);
}

TEST_F(TouchscreenGestureTest, AStationaryFingerOrTremorReturnsMotionToTheClient)
{
    down(3);
    move(0, -0.005);
    lift(3);
    EXPECT_EQ(3, client.motions);
    down(3);
    move(0, -0.2, 2);
    lift(3);
    EXPECT_EQ(5, client.motions);
    EXPECT_EQ(6, client.ups);
    EXPECT_EQ(0, client.cancels);
}

TEST_F(TouchscreenGestureTest, ClaimsOncePerFrameAndWaitsForAllContactsToLeave)
{
    down(3);
    for (int id : {2, 0, 1})
        input.onTouchMotion(at(10), id, {0.4 + id * 0.1, 0.45});
    EXPECT_FALSE(overview->isActive());
    EXPECT_EQ(0, client.motions);
    input.onTouchFrame(at(10));
    ASSERT_TRUE(overview->node()->isTracking());
    EXPECT_EQ(1, client.cancels);
    time = 10;
    move(0, -0.25);
    time += 500;
    EXPECT_TRUE(overview->node()->isTracking());
    EXPECT_LT(overview->node()->progress(), 0.9);
    move(0, 0);
    input.onTouchUp(at(time + 100), 0);
    input.onTouchDown(at(time + 101), 0, {0.4, 0.6});
    lift(3);
    overview->completeTransition();
    EXPECT_FALSE(overview->isActive());
    EXPECT_EQ(3, client.downs);
    EXPECT_EQ(0, client.ups);
    EXPECT_EQ(1, client.cancels);
    down(1);
    lift(1);
    EXPECT_EQ(1, client.ups);
}

TEST_F(TouchscreenGestureTest, UpEntersOverviewAndDownExitsWithoutSelecting)
{
    down(3);
    move(0, -0.32);
    lift(3);
    overview->completeTransition();
    ASSERT_TRUE(overview->capturesInput());
    down(3);
    move(0, 0.32);
    lift(3);
    overview->completeTransition();
    EXPECT_FALSE(overview->isActive());
    EXPECT_EQ(app, manager.activation()->activeWindow());
}

TEST_F(TouchscreenGestureTest, SessionBlockDropsTheEntireSequence)
{
    down(3);
    move(0, -0.2);
    ASSERT_TRUE(overview->node()->isTracking());
    ASSERT_TRUE(session.requestLock());
    EXPECT_FALSE(overview->isActive());
    lift(3);
    down(3);
    move(0, -0.32);
    lift(3);
    EXPECT_FALSE(overview->isActive());
    EXPECT_EQ(3, client.downs);
    EXPECT_EQ(1, client.cancels);
}

TEST_F(TouchscreenGestureTest, SwitcherCommitsOnLiftAndAbortsOnAnExtraContact)
{
    auto *other = makeWindow({20, 20, 150, 100});
    manager.activation()->activate(other);
    manager.activation()->activate(app);
    down(3);
    move(-0.15, 0);
    ASSERT_TRUE(cycle->isViewShown());
    EXPECT_EQ(app, manager.activation()->activeWindow());
    input.onTouchDown(at(time), 3, {0.62, 0.55});
    EXPECT_FALSE(cycle->isCycling());
    lift(4);
    EXPECT_EQ(app, manager.activation()->activeWindow());
    down(3);
    move(0.15, 0);
    move(0, 0);
    lift(3);
    EXPECT_EQ(app, manager.activation()->activeWindow());
    down(3);
    move(-0.15, 0);
    lift(3);
    EXPECT_EQ(other, manager.activation()->activeWindow());
}

TEST_F(TouchscreenGestureTest, PinchCanBeCancelledAndReversedWithFourOrFiveFingers)
{
    const base::PointF points[] = {{-0.18, 0}, {0, -0.2}, {0.18, 0}, {0, 0.2}, {0.14, 0.16}};
    auto *desktop = manager.showDesktop();
    for (int count : {4, 5}) {
        const auto pinch = [&](double from, double to) {
            const base::PointF center(0.5, 0.5);
            for (int id = 0; id < count; ++id)
                input.onTouchDown(at(time), id, center + points[id] * from);
            time += 20;
            for (int id = 0; id < count; ++id)
                input.onTouchMotion(at(time), id, center + points[id] * to);
            input.onTouchFrame(at(time));
        };
        pinch(1, 0.55);
        ASSERT_TRUE(desktop->isActive());
        input.onTouchCancel(at(time));
        EXPECT_FALSE(desktop->isActive());
        pinch(1, 0.55);
        lift(count);
        ASSERT_TRUE(desktop->isActive());
        pinch(0.55, 1);
        lift(count);
        EXPECT_FALSE(desktop->isActive());
        EXPECT_EQ(app, manager.activation()->activeWindow());
    }
}

} // namespace
