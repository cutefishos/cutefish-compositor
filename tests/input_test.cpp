// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Cutefish counterparts to chromium/src/components/exo/pointer_unittest.cc,
// keyboard_unittest.cc and seat_unittest.cc, against fake delegates.
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include <algorithm>
#include <functional>
#include <gtest/gtest.h>
#include <linux/input-event-codes.h>
#include <string>
#include <vector>

#include "base/event_loop.h"
#include "base/geometry.h"
#include "base/region.h"
#include "compositor/compositor.h"
#include "compositor/sub_surface.h"
#include "compositor/surface.h"
#include "fake_renderer.h"
#include "input/event_sink.h"
#include "input/input_manager.h"
#include "input/keyboard.h"
#include "input/pointer.h"
#include "input/pointer_delegate.h"
#include "input/seat.h"
#include "scene/node.h"
#include "scene/scene.h"
#include "scene/surface_node.h"
#include "shm_test_util.h"

using namespace cutefish;
using namespace cutefish::input;

namespace {

Timestamp at(int ms)
{
    return Timestamp(std::chrono::milliseconds(ms));
}

class FakePointerDelegate : public PointerDelegate
{
public:
    struct Enter {
        compositor::Surface* surface;
        base::PointF location;
        ButtonFlags buttons;
    };

    std::vector<std::string> calls;
    std::vector<Enter> enters;
    std::vector<compositor::Surface*> leaves;
    std::vector<base::PointF> motions;
    std::vector<std::pair<ButtonFlags, bool>> buttons;
    std::vector<std::pair<base::PointF, bool>> scrolls;
    int scrollStops = 0;
    int frames = 0;
    bool destroying = false;

    // Surfaces this delegate will accept; empty means all of them.
    std::vector<compositor::Surface*> acceptable;

    void onPointerDestroying(Pointer*) override { destroying = true; }

    bool canAcceptPointerEventsForSurface(compositor::Surface* surface) const override
    {
        if (acceptable.empty())
            return true;
        return std::find(acceptable.begin(), acceptable.end(), surface) != acceptable.end();
    }

    void onPointerEnter(compositor::Surface* surface, const base::PointF& location,
                        ButtonFlags pressedButtonFlags) override
    {
        calls.push_back("enter");
        enters.push_back({surface, location, pressedButtonFlags});
    }

    void onPointerLeave(compositor::Surface* surface) override
    {
        calls.push_back("leave");
        leaves.push_back(surface);
    }

    void onPointerMotion(Timestamp, const base::PointF& location) override
    {
        calls.push_back("motion");
        motions.push_back(location);
    }

    void onPointerButton(Timestamp, ButtonFlags changed, bool pressed) override
    {
        calls.push_back("button");
        buttons.emplace_back(changed, pressed);
    }

    void onPointerScroll(Timestamp, const base::PointF& offset, bool discrete) override
    {
        calls.push_back("scroll");
        scrolls.emplace_back(offset, discrete);
    }

    void onFingerScrollStop(Timestamp) override
    {
        calls.push_back("scroll_stop");
        ++scrollStops;
    }

    void onPointerFrame() override
    {
        calls.push_back("frame");
        ++frames;
    }
};

class FakeKeyboardDelegate : public KeyboardDelegate
{
public:
    struct Key {
        uint32_t code;
        bool pressed;
    };

    std::vector<std::string> calls;
    std::vector<compositor::Surface*> enters;
    std::vector<compositor::Surface*> leaves;
    PressedKeys enterKeys;
    std::vector<Key> keys;
    std::vector<KeyboardModifiers> modifiers;
    std::string keymap;
    int repeatRateHz = -1;
    int repeatDelayMs = -1;
    uint32_t nextSerial = 1;

    std::vector<compositor::Surface*> acceptable;
    std::function<void(uint32_t, bool)> onKey;

    bool canAcceptKeyboardEventsForSurface(compositor::Surface* surface) const override
    {
        if (acceptable.empty())
            return true;
        return std::find(acceptable.begin(), acceptable.end(), surface) != acceptable.end();
    }

    void onKeyboardEnter(compositor::Surface* surface, const PressedKeys& pressedKeys) override
    {
        calls.push_back("enter");
        enters.push_back(surface);
        enterKeys = pressedKeys;
    }

    void onKeyboardLeave(compositor::Surface* surface) override
    {
        calls.push_back("leave");
        leaves.push_back(surface);
    }

    uint32_t onKeyboardKey(Timestamp, uint32_t evdevCode, bool pressed) override
    {
        calls.push_back("key");
        keys.push_back({evdevCode, pressed});
        if (onKey)
            onKey(evdevCode, pressed);
        return nextSerial++;
    }

    void onKeyboardModifiers(const KeyboardModifiers& value) override
    {
        calls.push_back("modifiers");
        modifiers.push_back(value);
    }

    void onKeyRepeatSettingsChanged(bool enabled, std::chrono::milliseconds delay,
                                    std::chrono::milliseconds interval) override
    {
        calls.push_back("repeat_info");
        repeatRateHz = enabled && interval.count() > 0
            ? static_cast<int>(1000 / interval.count())
            : 0;
        repeatDelayMs = static_cast<int>(delay.count());
    }

    void onKeyboardLayoutUpdated(const std::string& value) override
    {
        calls.push_back("keymap");
        keymap = value;
    }
};

class InputTest : public testing::Test
{
protected:
    scene::Scene scene;
    scene::Node* surfaceContainer =
        scene.root()->addChild(std::make_unique<scene::Node>("surfaces"));
    scene::Node* cursorContainer =
        scene.root()->addChild(std::make_unique<scene::Node>("cursor"));
    compositor::Compositor compositor {surfaceContainer};
    testsupport::FakeRenderer renderer;
    std::shared_ptr<compositor::ShmPool> pool = testsupport::makePool(1 << 20);

    Seat seat {&compositor};

    void SetUp() override
    {
        scene.setSize(base::Size(800, 600));
        seat.setCursorContainer(cursorContainer);
    }

    void map(compositor::Surface* surface, const base::Point& position, const base::Size& size)
    {
        auto buffer = pool->createBuffer(size, 0, size.width() * 4,
                                         render::PixelFormat::Bgrx8888, nullptr);
        surface->attach(buffer, {});
        surface->commit();
        surface->setPosition(position);
        m_buffers.push_back(std::move(buffer));
    }

private:
    std::vector<std::shared_ptr<compositor::ShmBuffer>> m_buffers;
};

} // namespace

TEST_F(InputTest, PointerEntersAndLeavesAsItCrossesASurface)
{
    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(100, 100), base::Size(50, 40));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);

    seat.onPointerMotion(at(1), base::PointF(10, 10));
    EXPECT_TRUE(delegate.enters.empty());

    seat.onPointerMotion(at(2), base::PointF(120, 110));
    ASSERT_EQ(1u, delegate.enters.size());
    EXPECT_EQ(surface.get(), delegate.enters[0].surface);
    EXPECT_EQ(std::vector<std::string>({"enter", "frame"}), delegate.calls);

    seat.onPointerMotion(at(3), base::PointF(400, 400));
    ASSERT_EQ(1u, delegate.leaves.size());
    EXPECT_EQ(surface.get(), delegate.leaves[0]);
    EXPECT_EQ(std::vector<std::string>({"enter", "frame", "leave", "frame"}), delegate.calls);
}

TEST_F(InputTest, OnePointerMotionIsHitTestedOnceForAllItsHandlers)
{
    auto below = compositor.createSurface();
    map(below.get(), base::Point(100, 100), base::Size(50, 40));
    auto above = compositor.createSurface();
    map(above.get(), base::Point(300, 300), base::Size(50, 40));
    EXPECT_EQ(compositor.surfaceForNode(above->node()), above.get());
    EXPECT_EQ(compositor.surfaceForNode(surfaceContainer), nullptr);

    base::PointF local;
    seat.beginPointerMotion();
    EXPECT_EQ(seat.pointerTargetAt(surfaceContainer, base::PointF(120, 110), &local), below.get());
    EXPECT_EQ(local, base::PointF(20, 10));
    above->setPosition(base::Point(100, 100));
    local = {};
    EXPECT_EQ(seat.pointerTargetAt(surfaceContainer, base::PointF(120, 110), &local), below.get());
    EXPECT_EQ(local, base::PointF(20, 10));
    EXPECT_EQ(seat.pointerTargetAt(surfaceContainer, base::PointF(121, 110), &local), above.get());
    seat.endPointerMotion();
    EXPECT_EQ(seat.pointerTargetAt(surfaceContainer, base::PointF(120, 110), &local), above.get());
    seat.beginPointerMotion();
    EXPECT_EQ(seat.pointerTargetAt(surfaceContainer, base::PointF(120, 110), &local), above.get());
    above.reset();
    EXPECT_EQ(seat.pointerTargetAt(surfaceContainer, base::PointF(120, 110), &local), below.get());
    seat.endPointerMotion();
}

TEST_F(InputTest, EnterAndMotionCarrySurfaceLocalCoordinates)
{
    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(100, 100), base::Size(50, 40));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);

    seat.onPointerMotion(at(1), base::PointF(120, 110));
    ASSERT_EQ(1u, delegate.enters.size());
    EXPECT_EQ(base::PointF(20, 10), delegate.enters[0].location);
    EXPECT_TRUE(delegate.motions.empty());

    seat.onPointerMotion(at(2), base::PointF(130.5, 115.25));
    ASSERT_EQ(1u, delegate.motions.size());
    EXPECT_EQ(base::PointF(30.5, 15.25), delegate.motions[0]);
}

TEST_F(InputTest, ViewportPreservesSurfaceLocalPointerCoordinates)
{
    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(100, 100), base::Size(400, 200));
    surface->setBufferScale(2);
    surface->setCrop(base::RectF(25, 10, 100, 50));
    surface->setViewport(base::Size(200, 100));
    surface->commit();

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);

    seat.onPointerMotion(at(1), base::PointF(120, 110));
    ASSERT_EQ(1u, delegate.enters.size());
    EXPECT_EQ(base::PointF(20, 10), delegate.enters[0].location);
    EXPECT_TRUE(delegate.motions.empty());

    seat.onPointerMotion(at(2), base::PointF(130.5, 115.25));
    ASSERT_EQ(1u, delegate.motions.size());
    EXPECT_EQ(base::PointF(30.5, 15.25), delegate.motions[0]);
}

TEST_F(InputTest, AMotionToTheSameLocationIsSuppressed)
{
    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(200, 200));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);

    seat.onPointerMotion(at(1), base::PointF(10, 10));
    seat.onPointerMotion(at(2), base::PointF(10, 10));
    EXPECT_TRUE(delegate.motions.empty());

    seat.onPointerMotion(at(3), base::PointF(11, 10));
    EXPECT_EQ(1u, delegate.motions.size());
}

TEST_F(InputTest, HitTestingDescendsIntoSubsurfaces)
{
    auto parent = compositor.createSurface();
    auto child = compositor.createSurface();
    auto sub = compositor::SubSurface::create(child.get(), parent.get());
    sub->setPosition(base::Point(20, 20));

    map(child.get(), base::Point(0, 0), base::Size(30, 30));
    map(parent.get(), base::Point(100, 100), base::Size(80, 80));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);

    seat.onPointerMotion(at(1), base::PointF(105, 105));
    ASSERT_EQ(1u, delegate.enters.size());
    EXPECT_EQ(parent.get(), delegate.enters[0].surface);
    EXPECT_EQ(base::PointF(5, 5), delegate.enters[0].location);

    seat.onPointerMotion(at(2), base::PointF(125, 125));
    ASSERT_EQ(2u, delegate.enters.size());
    EXPECT_EQ(child.get(), delegate.enters[1].surface);
    EXPECT_EQ(base::PointF(5, 5), delegate.enters[1].location);
    EXPECT_EQ(1u, delegate.leaves.size());
}

TEST_F(InputTest, ParentAbovePlacedBelowSubsurfaceWinsHitTestInsideItsInputRegion)
{
    auto parent = compositor.createSurface();
    auto child = compositor.createSurface();
    auto sub = compositor::SubSurface::create(child.get(), parent.get());
    ASSERT_TRUE(sub->placeBelow(parent.get()));
    parent->setInputRegion(base::Region(base::Rect(10, 10, 30, 30)));

    map(child.get(), base::Point(0, 0), base::Size(80, 80));
    map(parent.get(), base::Point(100, 100), base::Size(80, 80));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);

    seat.onPointerMotion(at(1), base::PointF(120, 120));
    ASSERT_EQ(1u, delegate.enters.size());
    EXPECT_EQ(parent.get(), delegate.enters[0].surface);
    EXPECT_EQ(base::PointF(20, 20), delegate.enters[0].location);

    seat.onPointerMotion(at(2), base::PointF(160, 160));
    ASSERT_EQ(2u, delegate.enters.size());
    EXPECT_EQ(child.get(), delegate.enters[1].surface);
    EXPECT_EQ(base::PointF(60, 60), delegate.enters[1].location);
}

TEST_F(InputTest, AnInputRegionExcludesPartOfASurface)
{
    auto surface = compositor.createSurface();
    surface->setInputRegion(base::Region(base::Rect(0, 0, 20, 20)));
    map(surface.get(), base::Point(100, 100), base::Size(80, 80));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);

    seat.onPointerMotion(at(1), base::PointF(150, 150));
    EXPECT_TRUE(delegate.enters.empty());

    seat.onPointerMotion(at(2), base::PointF(110, 110));
    EXPECT_EQ(1u, delegate.enters.size());
}

TEST_F(InputTest, ButtonsAreReportedAndSeedThePressedSetOnEnter)
{
    auto first = compositor.createSurface();
    auto second = compositor.createSurface();
    map(first.get(), base::Point(0, 0), base::Size(100, 100));
    map(second.get(), base::Point(200, 0), base::Size(100, 100));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);

    seat.onPointerMotion(at(1), base::PointF(50, 50));
    seat.onPointerButton(at(2), base::PointF(50, 50), BTN_LEFT, true);

    ASSERT_EQ(1u, delegate.buttons.size());
    EXPECT_EQ(LeftButton, delegate.buttons[0].first);
    EXPECT_TRUE(delegate.buttons[0].second);

    seat.onPointerMotion(at(3), base::PointF(250, 50));
    EXPECT_EQ(1u, delegate.enters.size());
    EXPECT_TRUE(delegate.leaves.empty());

    seat.onPointerButton(at(4), base::PointF(250, 50), BTN_LEFT, false);
    ASSERT_EQ(2u, delegate.buttons.size());
    EXPECT_FALSE(delegate.buttons[1].second);
    EXPECT_EQ(NoButton, seat.pressedButtons());

    seat.onPointerMotion(at(5), base::PointF(251, 50));
    ASSERT_EQ(2u, delegate.enters.size());
    EXPECT_EQ(second.get(), delegate.enters[1].surface);
}

TEST_F(InputTest, AnEnterReportsButtonsHeldOutsideTheClient)
{
    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(100, 100));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);

    seat.updatePointerButtonState(BTN_LEFT, true);
    seat.onPointerMotion(at(1), base::PointF(50, 50));
    ASSERT_EQ(1u, delegate.enters.size());
    EXPECT_EQ(LeftButton, delegate.enters[0].buttons);
}

TEST_F(InputTest, AGrabbedPointerKeepsReportingLocationsOutsideTheSurface)
{
    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(100, 100), base::Size(50, 40));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);

    seat.onPointerMotion(at(1), base::PointF(120, 110));
    seat.onPointerButton(at(2), base::PointF(120, 110), BTN_LEFT, true);
    EXPECT_EQ(surface.get(), seat.pointerGrabSurface());

    seat.onPointerMotion(at(3), base::PointF(10, 20));
    EXPECT_EQ(surface.get(), pointer.focusedSurface());
    ASSERT_EQ(1u, delegate.motions.size());
    EXPECT_EQ(base::PointF(-90, -80), delegate.motions[0]);
    EXPECT_TRUE(delegate.leaves.empty());

    seat.onPointerButton(at(4), base::PointF(10, 20), BTN_RIGHT, true);
    seat.onPointerButton(at(5), base::PointF(10, 20), BTN_RIGHT, false);
    EXPECT_EQ(surface.get(), seat.pointerGrabSurface());

    seat.onPointerButton(at(6), base::PointF(10, 20), BTN_LEFT, false);
    EXPECT_EQ(nullptr, seat.pointerGrabSurface());

    seat.onPointerMotion(at(7), base::PointF(11, 20));
    EXPECT_EQ(nullptr, pointer.focusedSurface());
    ASSERT_EQ(1u, delegate.leaves.size());
    EXPECT_EQ(surface.get(), delegate.leaves[0]);
}

TEST_F(InputTest, AGrabHidesTheEventsFromEveryOtherClient)
{
    auto mine = compositor.createSurface();
    auto theirs = compositor.createSurface();
    map(mine.get(), base::Point(0, 0), base::Size(100, 100));
    map(theirs.get(), base::Point(200, 0), base::Size(100, 100));

    FakePointerDelegate first, second;
    first.acceptable = {mine.get()};
    second.acceptable = {theirs.get()};
    Pointer firstPointer(&first, &seat), secondPointer(&second, &seat);

    seat.onPointerMotion(at(1), base::PointF(50, 50));
    seat.onPointerButton(at(2), base::PointF(50, 50), BTN_LEFT, true);
    const auto secondEvents = second.calls.size();

    seat.onPointerMotion(at(3), base::PointF(250, 50));
    EXPECT_EQ(mine.get(), firstPointer.focusedSurface());
    EXPECT_EQ(nullptr, secondPointer.focusedSurface());
    EXPECT_EQ(secondEvents, second.calls.size());
}

TEST_F(InputTest, DestroyingTheGrabbedSurfaceEndsTheGrab)
{
    auto surface = compositor.createSurface();
    auto other = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(100, 100));
    map(other.get(), base::Point(200, 0), base::Size(100, 100));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);

    seat.onPointerMotion(at(1), base::PointF(50, 50));
    seat.onPointerButton(at(2), base::PointF(50, 50), BTN_LEFT, true);
    surface.reset();
    EXPECT_EQ(nullptr, seat.pointerGrabSurface());

    seat.onPointerMotion(at(3), base::PointF(250, 50));
    ASSERT_EQ(2u, delegate.enters.size());
    EXPECT_EQ(other.get(), delegate.enters[1].surface);
}

TEST_F(InputTest, ScrollAndScrollStopReachTheDelegate)
{
    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(100, 100));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);
    seat.onPointerMotion(at(1), base::PointF(50, 50));

    seat.onPointerAxis(at(2), base::PointF(50, 50), base::PointF(0, 10), true);
    ASSERT_EQ(1u, delegate.scrolls.size());
    EXPECT_EQ(base::PointF(0, 10), delegate.scrolls[0].first);
    EXPECT_TRUE(delegate.scrolls[0].second);

    seat.onPointerAxis(at(3), base::PointF(50, 50), base::PointF(3.5, -2.0), false);
    ASSERT_EQ(2u, delegate.scrolls.size());
    EXPECT_FALSE(delegate.scrolls[1].second);

    seat.onPointerAxisStop(at(4), base::PointF(50, 50));
    EXPECT_EQ(1, delegate.scrollStops);
    EXPECT_EQ(4, delegate.frames);
}

TEST_F(InputTest, APointerIgnoresSurfacesItsClientDoesNotOwn)
{
    auto mine = compositor.createSurface();
    auto theirs = compositor.createSurface();
    map(mine.get(), base::Point(0, 0), base::Size(100, 100));
    map(theirs.get(), base::Point(200, 0), base::Size(100, 100));

    FakePointerDelegate delegate;
    delegate.acceptable = {mine.get()};
    Pointer pointer(&delegate, &seat);

    seat.onPointerMotion(at(1), base::PointF(250, 50));
    EXPECT_TRUE(delegate.enters.empty());

    seat.onPointerMotion(at(2), base::PointF(50, 50));
    ASSERT_EQ(1u, delegate.enters.size());
    EXPECT_EQ(mine.get(), delegate.enters[0].surface);
}

TEST_F(InputTest, DestroyingTheFocusedSurfaceLeavesAndClearsFocus)
{
    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(100, 100));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);
    seat.onPointerMotion(at(1), base::PointF(50, 50));
    ASSERT_EQ(surface.get(), pointer.focusedSurface());

    compositor::Surface* raw = surface.get();
    surface.reset();

    EXPECT_EQ(nullptr, pointer.focusedSurface());
    ASSERT_EQ(1u, delegate.leaves.size());
    EXPECT_EQ(raw, delegate.leaves[0]);

    seat.onPointerMotion(at(2), base::PointF(60, 60));
    EXPECT_EQ(1u, delegate.enters.size());
}

TEST_F(InputTest, SetCursorLiftsTheSurfaceOutOfTheStackAndTracksTheHotspot)
{
    auto surface = compositor.createSurface();
    auto cursor = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(200, 200));
    map(cursor.get(), base::Point(0, 0), base::Size(24, 24));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);

    // set_cursor before focus does nothing, per the protocol.
    pointer.setCursor(cursor.get(), base::Point(4, 4));
    EXPECT_EQ(nullptr, pointer.cursorSurface());

    seat.onPointerMotion(at(1), base::PointF(50, 60));
    pointer.setCursor(cursor.get(), base::Point(4, 4));

    EXPECT_EQ(cursor.get(), pointer.cursorSurface());
    EXPECT_EQ(base::Point(4, 4), pointer.hotspot());
    EXPECT_TRUE(cursor->hasRole());
    EXPECT_EQ(cursorContainer, cursor->node()->parent());
    EXPECT_EQ(base::Point(46, 56), cursor->position());

    seat.onPointerMotion(at(2), base::PointF(100, 100));
    EXPECT_EQ(base::Point(96, 96), cursor->position());

    EXPECT_EQ(surface.get(), pointer.focusedSurface());
}

TEST_F(InputTest, ViewportCursorPreservesHotspotAndSampling)
{
    auto surface = compositor.createSurface();
    auto cursor = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(200, 200));
    map(cursor.get(), base::Point(0, 0), base::Size(24, 24));

    cursor->setCrop(base::RectF(4, 4, 16, 16));
    cursor->setViewport(base::Size(32, 32));
    cursor->commit();
    EXPECT_EQ(cursor->contentSize(), base::Size(32, 32));
    EXPECT_EQ(cursor->surfaceToBuffer().map(base::PointF()), base::PointF(4, 4));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);

    // set_cursor before focus does nothing, per the protocol.
    pointer.setCursor(cursor.get(), base::Point(4, 4));
    EXPECT_EQ(nullptr, pointer.cursorSurface());

    seat.onPointerMotion(at(1), base::PointF(50, 60));
    pointer.setCursor(cursor.get(), base::Point(4, 4));

    EXPECT_EQ(cursor.get(), pointer.cursorSurface());
    EXPECT_EQ(base::Point(4, 4), pointer.hotspot());
    EXPECT_TRUE(cursor->hasRole());
    EXPECT_EQ(cursorContainer, cursor->node()->parent());
    EXPECT_EQ(base::Point(46, 56), cursor->position());

    seat.onPointerMotion(at(2), base::PointF(100, 100));
    EXPECT_EQ(base::Point(96, 96), cursor->position());

    EXPECT_EQ(surface.get(), pointer.focusedSurface());
}

TEST_F(InputTest, LosingFocusDropsTheCursorSurface)
{
    auto surface = compositor.createSurface();
    auto cursor = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(100, 100));
    map(cursor.get(), base::Point(0, 0), base::Size(24, 24));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);
    seat.onPointerMotion(at(1), base::PointF(50, 50));
    pointer.setCursor(cursor.get(), base::Point(0, 0));
    ASSERT_EQ(cursor.get(), pointer.cursorSurface());

    seat.onPointerMotion(at(2), base::PointF(500, 500));
    EXPECT_EQ(nullptr, pointer.cursorSurface());
    EXPECT_FALSE(cursor->hasRole());
}

TEST_F(InputTest, ASurfaceWithARoleCannotBecomeTheCursor)
{
    auto surface = compositor.createSurface();
    auto child = compositor.createSurface();
    auto sub = compositor::SubSurface::create(child.get(), surface.get());
    map(child.get(), base::Point(0, 0), base::Size(20, 20));
    map(surface.get(), base::Point(0, 0), base::Size(100, 100));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);
    seat.onPointerMotion(at(1), base::PointF(50, 50));

    pointer.setCursor(child.get(), base::Point(0, 0));
    EXPECT_EQ(nullptr, pointer.cursorSurface());
}

TEST_F(InputTest, ACursorSurfaceCannotBecomeASubsurface)
{
    auto surface = compositor.createSurface();
    auto cursor = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(100, 100));
    map(cursor.get(), base::Point(0, 0), base::Size(24, 24));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);
    seat.onPointerMotion(at(1), base::PointF(50, 50));
    pointer.setCursor(cursor.get(), base::Point(0, 0));
    ASSERT_EQ(cursor.get(), pointer.cursorSurface());

    EXPECT_EQ(nullptr, compositor::SubSurface::create(cursor.get(), surface.get()));
}

TEST_F(InputTest, DestroyingTheCursorSurfaceClearsIt)
{
    auto surface = compositor.createSurface();
    auto cursor = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(100, 100));
    map(cursor.get(), base::Point(0, 0), base::Size(24, 24));

    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);
    seat.onPointerMotion(at(1), base::PointF(50, 50));
    pointer.setCursor(cursor.get(), base::Point(0, 0));

    cursor.reset();
    EXPECT_EQ(nullptr, pointer.cursorSurface());
    EXPECT_EQ(surface.get(), pointer.focusedSurface());
}

TEST_F(InputTest, AKeyboardSendsItsKeymapAndRepeatInfoOnCreation)
{
    auto delegate = std::make_unique<FakeKeyboardDelegate>();
    FakeKeyboardDelegate* raw = delegate.get();
    Keyboard keyboard(std::move(delegate), &seat);

    EXPECT_FALSE(raw->keymap.empty());
    EXPECT_NE(std::string::npos, raw->keymap.find("xkb_keymap"));
    EXPECT_EQ(25, raw->repeatRateHz);
    EXPECT_EQ(500, raw->repeatDelayMs);
    EXPECT_EQ(std::vector<std::string>({"keymap", "repeat_info"}), raw->calls);
}

TEST_F(InputTest, ALayoutChangeResendsTheKeymapWithTheHeldModifiers)
{
    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(100, 100));

    auto delegate = std::make_unique<FakeKeyboardDelegate>();
    FakeKeyboardDelegate* raw = delegate.get();
    Keyboard keyboard(std::move(delegate), &seat);
    seat.setFocusedSurface(surface.get());
    seat.onKey(at(1), KEY_LEFTSHIFT, true);
    const std::string original = raw->keymap;
    raw->calls.clear();
    raw->modifiers.clear();

    ASSERT_TRUE(seat.setKeyboardLayout("de"));
    EXPECT_EQ(std::vector<std::string>({"keymap", "modifiers"}), raw->calls);
    EXPECT_NE(original, raw->keymap);
    ASSERT_EQ(1u, raw->modifiers.size());
    EXPECT_NE(0u, raw->modifiers[0].depressed);

    raw->calls.clear();
    EXPECT_FALSE(seat.setKeyboardLayout("definitely-not-a-layout"));
    EXPECT_TRUE(raw->calls.empty());
}

TEST_F(InputTest, AKeymapContainsTheConfiguredLayoutsAndVariantsInOrder)
{
    const auto context = std::unique_ptr<xkb_context, decltype(&xkb_context_unref)>(
            xkb_context_new(XKB_CONTEXT_NO_ENVIRONMENT_NAMES), xkb_context_unref);
    ASSERT_TRUE(context);
    const auto readKeymap = [&] {
        return std::unique_ptr<xkb_keymap, decltype(&xkb_keymap_unref)>(
                xkb_keymap_new_from_string(context.get(), seat.clientXkbTracker()->keymap().c_str(),
                                           XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS),
                xkb_keymap_unref);
    };
    const auto expectSymbol = [](xkb_keymap *keymap, uint32_t code, xkb_layout_index_t group,
                                 xkb_keysym_t expected) {
        const xkb_keysym_t *symbols = nullptr;
        ASSERT_EQ(1, xkb_keymap_key_get_syms_by_level(
                             keymap, code + XkbTracker::kEvdevToXkbOffset, group, 0, &symbols));
        EXPECT_EQ(expected, symbols[0]);
    };

    ASSERT_TRUE(seat.setKeyboardLayouts({"us", "ru", "ua"}, "us"));
    const auto threeGroups = readKeymap();
    ASSERT_TRUE(threeGroups);
    EXPECT_EQ(3u, xkb_keymap_num_layouts(threeGroups.get()));
    expectSymbol(threeGroups.get(), KEY_S, 0, XKB_KEY_s);
    expectSymbol(threeGroups.get(), KEY_S, 1, XKB_KEY_Cyrillic_yeru);
    expectSymbol(threeGroups.get(), KEY_S, 2, XKB_KEY_Ukrainian_i);
    // One compilation serves both trackers.
    EXPECT_EQ(seat.xkbTracker()->keymap(), seat.clientXkbTracker()->keymap());

    ASSERT_TRUE(seat.setKeyboardLayouts({"de", "us-intl", "ru", "ua"}, "de"));
    const auto fourGroups = readKeymap();
    ASSERT_TRUE(fourGroups);
    EXPECT_EQ(4u, xkb_keymap_num_layouts(fourGroups.get()));
    expectSymbol(fourGroups.get(), KEY_APOSTROPHE, 1, XKB_KEY_dead_acute);
    expectSymbol(fourGroups.get(), KEY_S, 2, XKB_KEY_Cyrillic_yeru);
    expectSymbol(fourGroups.get(), KEY_S, 3, XKB_KEY_Ukrainian_i);
    EXPECT_EQ(XKB_KEY_z, seat.xkbTracker()->keysym(KEY_Y));
    EXPECT_EQ(0u, seat.clientXkbTracker()->modifiers().group);

    ASSERT_TRUE(seat.setKeyboardLayout("de"));
    const auto singleGroup = readKeymap();
    ASSERT_TRUE(singleGroup);
    EXPECT_EQ(1u, xkb_keymap_num_layouts(singleGroup.get()));
    ASSERT_TRUE(seat.setKeyboardLayout(""));
    EXPECT_EQ(XKB_KEY_y, seat.clientXkbTracker()->keysym(KEY_Y));
}

TEST_F(InputTest, AGroupSwitchKeepsTheKeymapAndSendsOnlyTheModifiers)
{
    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(100, 100));

    auto delegate = std::make_unique<FakeKeyboardDelegate>();
    auto *raw = delegate.get();
    Keyboard keyboard(std::move(delegate), &seat);
    seat.setFocusedSurface(surface.get());
    ASSERT_TRUE(seat.setKeyboardLayouts({"us", "ru"}, "us"));
    seat.onKey(at(1), KEY_LEFTSHIFT, true);
    const std::string keymap = raw->keymap;
    raw->calls.clear();
    raw->modifiers.clear();

    ASSERT_TRUE(seat.setKeyboardLayouts({"us", "ru"}, "ru"));
    EXPECT_EQ(keymap, raw->keymap);
    EXPECT_EQ(std::vector<std::string>({"modifiers"}), raw->calls);
    ASSERT_EQ(1u, raw->modifiers.size());
    EXPECT_EQ(1u, raw->modifiers[0].group);
    EXPECT_NE(0u, raw->modifiers[0].depressed);
    EXPECT_EQ(XKB_KEY_Cyrillic_YERU, seat.clientXkbTracker()->keysym(KEY_S));
    EXPECT_EQ("ru", seat.xkbTracker()->layoutName());

    raw->calls.clear();
    raw->modifiers.clear();
    seat.onKey(at(2), KEY_LEFTSHIFT, false);
    ASSERT_FALSE(raw->modifiers.empty());
    EXPECT_EQ(0u, raw->modifiers.back().depressed);
    EXPECT_EQ(1u, raw->modifiers.back().group);

    // A layout the list does not have changes nothing and sends nothing.
    raw->calls.clear();
    EXPECT_FALSE(seat.setKeyboardLayouts({"us", "ru"}, "fr"));
    EXPECT_TRUE(raw->calls.empty());
    EXPECT_EQ(1u, seat.clientXkbTracker()->modifiers().group);
}

TEST_F(InputTest, NonGroupXkbOptionsAreSharedByBothTrackers)
{
    const std::vector<std::string> layouts {"us", "ru"};
    ASSERT_TRUE(seat.setKeyboardLayouts(layouts, "us", "caps:escape"));
    const auto keymap = seat.xkbTracker()->keymap();
    EXPECT_EQ(keymap, seat.clientXkbTracker()->keymap());
    EXPECT_EQ(XKB_KEY_Escape, seat.xkbTracker()->keysym(KEY_CAPSLOCK));
    EXPECT_EQ(XKB_KEY_Escape, seat.clientXkbTracker()->keysym(KEY_CAPSLOCK));
    ASSERT_TRUE(seat.setKeyboardLayouts(layouts, "ru", "caps:escape"));
    EXPECT_EQ(keymap, seat.xkbTracker()->keymap());
    EXPECT_EQ(1u, seat.clientXkbTracker()->modifiers().group);

    // Changing options alone replaces the keymap instead of reusing the old one.
    ASSERT_TRUE(seat.setKeyboardLayouts(layouts, "ru"));
    EXPECT_NE(keymap, seat.xkbTracker()->keymap());
    EXPECT_EQ(seat.xkbTracker()->keymap(), seat.clientXkbTracker()->keymap());
    EXPECT_EQ(XKB_KEY_Caps_Lock, seat.clientXkbTracker()->keysym(KEY_CAPSLOCK));
    ASSERT_TRUE(seat.setKeyboardLayout("us", "caps:escape"));
    EXPECT_EQ(XKB_KEY_Escape, seat.clientXkbTracker()->keysym(KEY_CAPSLOCK));
}

TEST_F(InputTest, AnInvalidLayoutListKeepsBothStatesAndSendsNoEvents)
{
    auto surface = compositor.createSurface();
    auto delegate = std::make_unique<FakeKeyboardDelegate>();
    auto *client = delegate.get();
    Keyboard keyboard(std::move(delegate), &seat);
    seat.setFocusedSurface(surface.get());
    ASSERT_TRUE(seat.setKeyboardLayouts({"de", "ua"}, "ua"));
    seat.onKey(at(1), KEY_LEFTSHIFT, true);
    const auto keymap = client->keymap;
    const auto serverModifiers = seat.xkbTracker()->modifiers();
    const auto clientModifiers = seat.clientXkbTracker()->modifiers();
    client->calls.clear();

    for (const auto &layouts : std::vector<std::vector<std::string>> {
            {}, {""}, {"de", ""}, {"de", "de"}, {"de", "ru,ua"}, {"de", "us-"},
            {"us", "de", "ru", "ua", "fr"}}) {
        EXPECT_FALSE(seat.setKeyboardLayouts(layouts, ""));
        EXPECT_EQ(keymap, seat.xkbTracker()->keymap());
        EXPECT_EQ(keymap, seat.clientXkbTracker()->keymap());
        EXPECT_EQ(serverModifiers, seat.xkbTracker()->modifiers());
        EXPECT_EQ(clientModifiers, seat.clientXkbTracker()->modifiers());
        EXPECT_TRUE(client->calls.empty());
    }

    EXPECT_FALSE(seat.setKeyboardLayouts({"de", "ua"}, "ru"));
    EXPECT_EQ(keymap, seat.xkbTracker()->keymap());
    EXPECT_EQ(serverModifiers, seat.xkbTracker()->modifiers());
    EXPECT_TRUE(client->calls.empty());
}

TEST_F(InputTest, OnlyTheSingleLayoutSetterAcceptsAnExplicitlyEmptyVariant)
{
    ASSERT_TRUE(seat.setKeyboardLayout("de-"));
    const auto *server = seat.xkbTracker();
    const auto *client = seat.clientXkbTracker();
    const auto keymap = server->keymap();
    EXPECT_EQ("de-", server->layoutName());
    EXPECT_EQ("de-", client->layoutName());
    EXPECT_EQ(XKB_KEY_z, server->keysym(KEY_Y));
    EXPECT_EQ(XKB_KEY_z, client->keysym(KEY_Y));

    EXPECT_FALSE(seat.setKeyboardLayouts({"de-"}, "de-"));
    EXPECT_FALSE(seat.setKeyboardLayouts({"us", "de-"}, "us"));
    EXPECT_EQ(keymap, server->keymap());
    EXPECT_EQ(keymap, client->keymap());
}

TEST_F(InputTest, ASharedKeymapKeepsTheTwoStreamsOfHeldModifiersIndependent)
{
    seat.setShortcutConvention(ShortcutConvention::Command);
    ASSERT_TRUE(seat.setKeyboardLayout("de"));
    const auto *server = seat.xkbTracker();
    const auto *client = seat.clientXkbTracker();
    seat.onKey(at(1), KEY_LEFTMETA, true);
    seat.onKey(at(2), KEY_A, true);
    seat.onKey(at(3), KEY_LEFTSHIFT, true);
    seat.onKey(at(4), KEY_RIGHTALT, true);
    const auto serverModifiers = server->modifiers();
    const auto clientModifiers = client->modifiers();
    ASSERT_NE(serverModifiers.depressed, clientModifiers.depressed);
    ASSERT_TRUE(client->modifierPressed("Mod5"));

    ASSERT_TRUE(seat.setKeyboardLayouts({"de", "ru", "ua"}, "de"));
    EXPECT_EQ(server, seat.xkbTracker());
    EXPECT_EQ(client, seat.clientXkbTracker());
    EXPECT_EQ(server->keymap(), client->keymap());
    EXPECT_EQ(serverModifiers, server->modifiers());
    EXPECT_EQ(clientModifiers, client->modifiers());
    seat.onKey(at(5), KEY_RIGHTALT, false);
    seat.onKey(at(6), KEY_LEFTSHIFT, false);
    seat.onKey(at(7), KEY_A, false);
    seat.onKey(at(8), KEY_LEFTMETA, false);
    EXPECT_EQ(0u, server->modifiers().depressed);
    EXPECT_EQ(0u, client->modifiers().depressed);
}

TEST_F(InputTest, HeldLockKeysFinishTheirOriginalActionAfterAKeymapChange)
{
    const std::vector<std::string> layouts[] = {{"us", "ru", "ua"}, {"us", "ua", "ru"}};
    for (const auto &[code, modifier] : {std::pair {KEY_CAPSLOCK, XKB_MOD_NAME_CAPS},
                                        std::pair {KEY_NUMLOCK, XKB_MOD_NAME_NUM}}) {
        const auto *server = seat.xkbTracker();
        const auto *client = seat.clientXkbTracker();
        bool wasLocked = server->modifierActive(modifier);
        for (int press = 0; press < 2; ++press) {
            seat.onKey(at(1), code, true);
            const auto serverModifiers = server->modifiers();
            const auto clientModifiers = client->modifiers();
            const auto oldKeymap = client->keymap();
            ASSERT_TRUE(seat.setKeyboardLayouts(layouts[press], layouts[press].front()));
            EXPECT_NE(oldKeymap, client->keymap());
            EXPECT_EQ(serverModifiers, server->modifiers());
            EXPECT_EQ(clientModifiers, client->modifiers());
            seat.onKey(at(2), code, false);
            wasLocked = !wasLocked;
            EXPECT_EQ(wasLocked, server->modifierActive(modifier));
            EXPECT_EQ(wasLocked, client->modifierActive(modifier));
            EXPECT_EQ(0u, server->modifiers().depressed);
            EXPECT_EQ(0u, client->modifiers().depressed);
        }
    }
}

TEST_F(InputTest, AHeldLockKeyKeepsItsActionWhenTheNewKeymapStartsInAnotherGroup)
{
    ASSERT_TRUE(seat.setKeyboardLayout("us"));
    const auto *server = seat.xkbTracker();
    const auto *client = seat.clientXkbTracker();
    seat.onKey(at(1), KEY_CAPSLOCK, true);
    seat.onKey(at(2), KEY_CAPSLOCK, false);
    ASSERT_TRUE(server->modifierActive(XKB_MOD_NAME_CAPS));
    ASSERT_TRUE(client->modifierActive(XKB_MOD_NAME_CAPS));

    // The press that unlocks is still held when the keymap is replaced.
    seat.onKey(at(3), KEY_CAPSLOCK, true);
    ASSERT_TRUE(server->modifierActive(XKB_MOD_NAME_CAPS));
    ASSERT_TRUE(client->modifierActive(XKB_MOD_NAME_CAPS));

    ASSERT_TRUE(seat.setKeyboardLayouts({"us-colemak", "us"}, "us"));
    EXPECT_EQ(1u, server->modifiers().group);
    EXPECT_EQ(1u, client->modifiers().group);
    EXPECT_TRUE(server->modifierActive(XKB_MOD_NAME_CAPS));
    EXPECT_TRUE(client->modifierActive(XKB_MOD_NAME_CAPS));

    // Colemak replaces Caps Lock with Backspace, but the original release must still unlock.
    seat.onKey(at(4), KEY_CAPSLOCK, false);
    EXPECT_FALSE(server->modifierActive(XKB_MOD_NAME_CAPS));
    EXPECT_FALSE(client->modifierActive(XKB_MOD_NAME_CAPS));
    EXPECT_EQ(0u, server->modifiers().depressed);
    EXPECT_EQ(0u, client->modifiers().depressed);
}

TEST_F(InputTest, RepeatSettingsReachEveryKeyboardOnlyWhenTheyChange)
{
    auto delegate = std::make_unique<FakeKeyboardDelegate>();
    FakeKeyboardDelegate* raw = delegate.get();
    Keyboard keyboard(std::move(delegate), &seat);
    raw->calls.clear();

    KeyRepeatSettings settings;
    settings.delay = std::chrono::milliseconds(300);
    settings.interval = std::chrono::milliseconds(20);
    seat.setKeyRepeatSettings(settings);
    seat.setKeyRepeatSettings(settings);
    EXPECT_EQ(std::vector<std::string>({"repeat_info"}), raw->calls);
    EXPECT_EQ(50, raw->repeatRateHz);
    EXPECT_EQ(300, raw->repeatDelayMs);

    settings.enabled = false;
    seat.setKeyRepeatSettings(settings);
    EXPECT_EQ(0, raw->repeatRateHz);

    auto lateDelegate = std::make_unique<FakeKeyboardDelegate>();
    FakeKeyboardDelegate* late = lateDelegate.get();
    Keyboard lateKeyboard(std::move(lateDelegate), &seat);
    EXPECT_EQ(0, late->repeatRateHz);
    EXPECT_EQ(300, late->repeatDelayMs);
}

TEST_F(InputTest, KeyboardFocusFollowsTheSeatWithModifiersBeforeEnter)
{
    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(100, 100));

    auto delegate = std::make_unique<FakeKeyboardDelegate>();
    FakeKeyboardDelegate* raw = delegate.get();
    Keyboard keyboard(std::move(delegate), &seat);
    raw->calls.clear();

    seat.setFocusedSurface(surface.get());
    ASSERT_EQ(1u, raw->enters.size());
    EXPECT_EQ(surface.get(), raw->enters[0]);
    EXPECT_EQ(std::vector<std::string>({"modifiers", "enter"}), raw->calls);

    seat.setFocusedSurface(nullptr);
    ASSERT_EQ(1u, raw->leaves.size());
    EXPECT_EQ(surface.get(), raw->leaves[0]);
}

TEST_F(InputTest, EnterCarriesTheKeysAlreadyPressed)
{
    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(100, 100));

    auto delegate = std::make_unique<FakeKeyboardDelegate>();
    FakeKeyboardDelegate* raw = delegate.get();
    Keyboard keyboard(std::move(delegate), &seat);

    seat.onKey(at(1), KEY_A, true);
    seat.onKey(at(2), KEY_LEFTSHIFT, true);
    EXPECT_TRUE(raw->keys.empty());

    seat.setFocusedSurface(surface.get());
    ASSERT_EQ(1u, raw->enters.size());
    ASSERT_EQ(2u, raw->enterKeys.size());
    EXPECT_EQ(1u, raw->enterKeys.count(KEY_A));
    EXPECT_EQ(1u, raw->enterKeys.count(KEY_LEFTSHIFT));

    seat.onKey(at(3), KEY_A, false);
    ASSERT_EQ(1u, raw->keys.size());
    EXPECT_EQ(KEY_A, raw->keys[0].code);
    EXPECT_FALSE(raw->keys[0].pressed);
}

TEST_F(InputTest, KeyEventsReachTheFocusedSurfaceBeforeTheModifiersTheyChange)
{
    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(100, 100));

    auto delegate = std::make_unique<FakeKeyboardDelegate>();
    FakeKeyboardDelegate* raw = delegate.get();
    Keyboard keyboard(std::move(delegate), &seat);
    seat.setFocusedSurface(surface.get());
    raw->calls.clear();
    raw->modifiers.clear();

    // Some clients read Shift's own press against the modifier state before it.
    seat.onKey(at(1), KEY_LEFTSHIFT, true);
    EXPECT_EQ(std::vector<std::string>({"key", "modifiers"}), raw->calls);
    ASSERT_EQ(1u, raw->modifiers.size());
    EXPECT_NE(0u, raw->modifiers[0].depressed);

    seat.onKey(at(2), KEY_A, true);
    seat.onKey(at(3), KEY_A, false);
    ASSERT_EQ(3u, raw->keys.size());
    EXPECT_EQ(KEY_A, raw->keys[1].code);
    EXPECT_TRUE(raw->keys[1].pressed);
    EXPECT_FALSE(raw->keys[2].pressed);

    raw->calls.clear();
    seat.onKey(at(4), KEY_LEFTSHIFT, false);
    EXPECT_EQ(std::vector<std::string>({"key", "modifiers"}), raw->calls);
    ASSERT_FALSE(raw->modifiers.empty());
    EXPECT_EQ(0u, raw->modifiers.back().depressed);
}

TEST_F(InputTest, ARepeatedPressForAHeldKeyIsNotForwarded)
{
    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(100, 100));

    auto delegate = std::make_unique<FakeKeyboardDelegate>();
    FakeKeyboardDelegate* raw = delegate.get();
    Keyboard keyboard(std::move(delegate), &seat);
    seat.setFocusedSurface(surface.get());

    seat.onKey(at(1), KEY_A, true);
    seat.onKey(at(2), KEY_A, true);
    EXPECT_EQ(1u, raw->keys.size());
    EXPECT_EQ(1u, seat.pressedKeys().size());
}

TEST_F(InputTest, DestroyingTheFocusedSurfaceLeavesTheKeyboard)
{
    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(100, 100));

    auto delegate = std::make_unique<FakeKeyboardDelegate>();
    FakeKeyboardDelegate* raw = delegate.get();
    Keyboard keyboard(std::move(delegate), &seat);
    seat.setFocusedSurface(surface.get());
    ASSERT_EQ(surface.get(), keyboard.focusedSurface());

    compositor::Surface* rawSurface = surface.get();
    surface.reset();

    EXPECT_EQ(nullptr, keyboard.focusedSurface());
    EXPECT_EQ(nullptr, seat.focusedSurface());
    ASSERT_EQ(1u, raw->leaves.size());
    EXPECT_EQ(rawSurface, raw->leaves[0]);

    seat.onKey(at(2), KEY_A, true);
    EXPECT_TRUE(raw->keys.empty());
}

TEST_F(InputTest, AKeyboardIgnoresFocusOnSurfacesItsClientDoesNotOwn)
{
    auto mine = compositor.createSurface();
    auto theirs = compositor.createSurface();
    map(mine.get(), base::Point(0, 0), base::Size(100, 100));
    map(theirs.get(), base::Point(200, 0), base::Size(100, 100));

    auto delegate = std::make_unique<FakeKeyboardDelegate>();
    FakeKeyboardDelegate* raw = delegate.get();
    raw->acceptable = {mine.get()};
    Keyboard keyboard(std::move(delegate), &seat);

    seat.setFocusedSurface(theirs.get());
    EXPECT_TRUE(raw->enters.empty());

    seat.setFocusedSurface(mine.get());
    EXPECT_EQ(1u, raw->enters.size());
}

TEST_F(InputTest, ABorrowedFocusLeavesTheOtherClientFocusedWithoutNewKeys)
{
    auto app = compositor.createSurface();
    auto capture = compositor.createSurface();
    map(app.get(), base::Point(0, 0), base::Size(100, 100));
    map(capture.get(), base::Point(0, 0), base::Size(800, 600));

    auto appDelegate = std::make_unique<FakeKeyboardDelegate>();
    FakeKeyboardDelegate* appKeys = appDelegate.get();
    appKeys->acceptable = {app.get()};
    Keyboard appKeyboard(std::move(appDelegate), &seat);
    auto captureDelegate = std::make_unique<FakeKeyboardDelegate>();
    FakeKeyboardDelegate* captureKeys = captureDelegate.get();
    captureKeys->acceptable = {capture.get()};
    Keyboard captureKeyboard(std::move(captureDelegate), &seat);

    seat.setFocusedSurface(app.get());
    seat.onKey(at(1), KEY_LEFTSHIFT, true);
    seat.setFocusedSurface(capture.get(), true);
    EXPECT_TRUE(appKeys->leaves.empty());
    EXPECT_EQ(app.get(), appKeyboard.focusedSurface());
    ASSERT_EQ(1u, captureKeys->enters.size());

    appKeys->keys.clear();
    seat.onKey(at(2), KEY_ESC, true);
    seat.onKey(at(3), KEY_LEFTSHIFT, false);
    seat.onKey(at(4), KEY_ESC, false);
    ASSERT_EQ(1u, appKeys->keys.size());
    EXPECT_EQ(KEY_LEFTSHIFT, appKeys->keys[0].code);
    EXPECT_FALSE(appKeys->keys[0].pressed);
    EXPECT_EQ(0u, appKeys->modifiers.back().depressed);
    ASSERT_EQ(3u, captureKeys->keys.size());
    EXPECT_EQ(KEY_ESC, captureKeys->keys[0].code);
    EXPECT_TRUE(captureKeys->keys[0].pressed);

    seat.setFocusedSurface(app.get());
    EXPECT_TRUE(appKeys->leaves.empty());
    EXPECT_EQ(1u, appKeys->enters.size());
    ASSERT_EQ(1u, captureKeys->leaves.size());
    seat.onKey(at(5), KEY_A, true);
    ASSERT_EQ(2u, appKeys->keys.size());
    EXPECT_EQ(KEY_A, appKeys->keys[1].code);
}

TEST_F(InputTest, TheKeyThatEndsABorrowStaysWithTheBorrower)
{
    auto app = compositor.createSurface();
    auto capture = compositor.createSurface();
    map(app.get(), base::Point(0, 0), base::Size(100, 100));
    map(capture.get(), base::Point(0, 0), base::Size(800, 600));

    auto captureDelegate = std::make_unique<FakeKeyboardDelegate>();
    FakeKeyboardDelegate* captureKeys = captureDelegate.get();
    captureKeys->acceptable = {capture.get()};
    Keyboard captureKeyboard(std::move(captureDelegate), &seat);
    auto appDelegate = std::make_unique<FakeKeyboardDelegate>();
    FakeKeyboardDelegate* appKeys = appDelegate.get();
    appKeys->acceptable = {app.get()};
    Keyboard appKeyboard(std::move(appDelegate), &seat);

    seat.setFocusedSurface(app.get());
    seat.setFocusedSurface(capture.get(), true);
    captureKeys->onKey = [&](uint32_t code, bool pressed) {
        if (code == KEY_ESC && pressed)
            seat.setFocusedSurface(app.get());
    };

    seat.onKey(at(1), KEY_ESC, true);
    EXPECT_EQ(app.get(), appKeyboard.focusedSurface());
    EXPECT_TRUE(appKeys->keys.empty());
    seat.onKey(at(2), KEY_ESC, false);
    EXPECT_TRUE(appKeys->keys.empty());

    seat.onKey(at(3), KEY_ESC, true);
    ASSERT_EQ(1u, appKeys->keys.size());
    EXPECT_EQ(KEY_ESC, appKeys->keys[0].code);
    EXPECT_TRUE(appKeys->keys[0].pressed);
}

TEST_F(InputTest, ThePointerIsClampedToTheOutput)
{
    InputManager manager(&seat);
    manager.setBounds(base::Size(800, 600));
    manager.warpPointer(base::PointF(400, 300));

    manager.onPointerMotion(at(1), base::PointF(-1000, -1000));
    EXPECT_EQ(base::PointF(0, 0), manager.pointerPosition());

    manager.onPointerMotion(at(2), base::PointF(5000, 5000));
    EXPECT_EQ(base::PointF(799, 599), manager.pointerPosition());
}

TEST_F(InputTest, ATouchTakesTheHoverAwayUntilTheMouseIsUsedAgain)
{
    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(400, 300));
    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);
    InputManager manager(&seat);
    manager.setBounds(base::Size(800, 600));
    manager.onPointerMotionAbsolute(at(0), {100, 100});
    ASSERT_EQ(1u, delegate.enters.size());

    delegate.calls.clear();
    manager.onTouchDown(at(1), 1, base::PointF(0.5, 0.5));
    manager.onTouchUp(at(2), 1);
    manager.onTouchFrame(at(2));
    EXPECT_TRUE(seat.cursorHiddenByTouch());
    EXPECT_EQ(std::vector<std::string>({"leave", "frame"}), delegate.calls);

    delegate.calls.clear();
    manager.onPointerAxis(at(3), base::PointF(0, 10), true);
    EXPECT_FALSE(seat.cursorHiddenByTouch());
    EXPECT_EQ(std::vector<std::string>({"enter", "frame", "scroll", "frame"}), delegate.calls);
    EXPECT_EQ(base::PointF(100, 100), delegate.enters.back().location);

    manager.onTouchDown(at(4), 1, base::PointF(0.5, 0.5));
    manager.onTouchUp(at(5), 1);
    delegate.calls.clear();
    manager.onPointerButton(at(6), BTN_LEFT, true);
    EXPECT_FALSE(seat.cursorHiddenByTouch());
    EXPECT_EQ(std::vector<std::string>({"enter", "frame", "button", "frame"}), delegate.calls);

    delegate.calls.clear();
    manager.onTouchDown(at(7), 1, base::PointF(0.5, 0.5));
    manager.onTouchUp(at(8), 1);
    EXPECT_FALSE(seat.cursorHiddenByTouch());
    EXPECT_TRUE(delegate.calls.empty());
    manager.onPointerButton(at(9), BTN_LEFT, false);
}

TEST_F(InputTest, ASurfaceMappedUnderAStillPointerIsEntered)
{
    base::EventLoop *loop = base::EventLoop::current();
    ASSERT_NE(loop, nullptr);
    FakePointerDelegate delegate;
    Pointer pointer(&delegate, &seat);
    InputManager manager(&seat);
    manager.setBounds(base::Size(800, 600));
    manager.onPointerMotionAbsolute(at(0), {100, 100});
    ASSERT_TRUE(delegate.enters.empty());

    auto surface = compositor.createSurface();
    map(surface.get(), base::Point(0, 0), base::Size(400, 300));
    manager.synthesizeMotion();
    manager.synthesizeMotion();
    EXPECT_TRUE(delegate.enters.empty());
    loop->dispatch();
    ASSERT_EQ(1u, delegate.enters.size());
    EXPECT_EQ(surface.get(), delegate.enters[0].surface);
    EXPECT_EQ(base::PointF(100, 100), delegate.enters[0].location);
    EXPECT_TRUE(delegate.motions.empty());

    manager.onPointerButton(at(1), BTN_LEFT, true);
    auto above = compositor.createSurface();
    map(above.get(), base::Point(0, 0), base::Size(400, 300));
    manager.synthesizeMotion();
    loop->dispatch();
    EXPECT_EQ(1u, delegate.enters.size());
    manager.onPointerButton(at(2), BTN_LEFT, false);
}

TEST_F(InputTest, PointerStartsAtThePrimaryDisplaysCentre)
{
    InputManager manager(&seat);
    manager.setTopology({base::Rect(-200, 0, 200, 100), base::Rect(0, 0, 300, 200)}, base::Rect(0, 0, 300, 200));
    EXPECT_EQ(manager.pointerPosition(), base::PointF(150, 100));
    manager.warpPointer(base::PointF(-100, 50));
    manager.setTopology({base::Rect(-200, 0, 200, 100), base::Rect(0, 0, 400, 300)}, base::Rect(0, 0, 400, 300));
    EXPECT_EQ(manager.pointerPosition(), base::PointF(-100, 50));
}

TEST_F(InputTest, PointerKeepsItsSpotOnADisplayThatChangesScale)
{
    InputManager manager(&seat);
    manager.setTopology({base::Rect(0, 0, 2160, 1440)});
    EXPECT_EQ(manager.pointerPosition(), base::PointF(1080, 720));
    manager.setTopology({});
    manager.setTopology({base::Rect(0, 0, 1440, 960)});
    EXPECT_EQ(manager.pointerPosition(), base::PointF(720, 480));
    manager.warpPointer(base::PointF(1200, 60));
    manager.setTopology({base::Rect(0, 0, 1080, 720)});
    EXPECT_EQ(manager.pointerPosition(), base::PointF(900, 45));
    manager.setTopology({});
    manager.setTopology({base::Rect(0, 0, 1080, 720)});
    EXPECT_EQ(manager.pointerPosition(), base::PointF(900, 45));
}

TEST_F(InputTest, PointerProjectsOntoLogicalTopologyAndCrossesSharedEdges)
{
    InputManager manager(&seat);
    manager.setTopology({base::Rect(-200, 0, 200, 100), base::Rect(0, 40, 300, 200)});
    manager.warpPointer(base::PointF(-10, 50));

    manager.onPointerMotion(at(1), base::PointF(20, 0));
    EXPECT_EQ(manager.pointerPosition(), base::PointF(10, 50));

    manager.warpPointer(base::PointF(-10, 10));
    manager.onPointerMotion(at(2), base::PointF(20, 0));
    EXPECT_EQ(manager.pointerPosition(), base::PointF(-1, 10));

    manager.warpPointer(base::PointF(150, 500));
    EXPECT_EQ(manager.pointerPosition(), base::PointF(150, 239));
}

TEST_F(InputTest, LogicalTopologyDoesNotApplyOneOutputsDeviceScaleToRelativeMotion)
{
    InputManager manager(&seat);
    manager.setDeviceScale(2);
    manager.setTopology({base::Rect(0, 0, 100, 100), base::Rect(100, 0, 100, 100)});
    manager.warpPointer(base::PointF(50, 50));
    manager.onPointerMotion(at(1), base::PointF(25, 0));
    EXPECT_EQ(manager.pointerPosition(), base::PointF(75, 50));
}

TEST_F(InputTest, AbsolutePointerClicksUseCurrentResolutionRatherThanStartupMode)
{
    InputManager manager(&seat);
    manager.setDeviceBounds({1280, 800});
    manager.setDeviceScale(1);
    for (const base::Rect desktop : {base::Rect(0, 0, 1280, 800), base::Rect(0, 0, 1920, 1200),
                                base::Rect(0, 0, 960, 600), base::Rect(0, 0, 1280, 800)}) {
        manager.setTopology({desktop});
        const base::Point target(desktop.width() * 3 / 4, desktop.height() * 3 / 4);
        auto surface = compositor.createSurface();
        map(surface.get(), target - base::Point(10, 10), {20, 20});
        FakePointerDelegate delegate;
        delegate.acceptable = {surface.get()};
        Pointer pointer(&delegate, &seat);
        manager.onPointerMotionNormalized(at(1), {0.75, 0.75});
        EXPECT_EQ(manager.pointerPosition(), base::PointF(target));
        ASSERT_FALSE(delegate.enters.empty());
        EXPECT_EQ(delegate.enters.back().location, base::PointF(10, 10));
        manager.onPointerButton(at(2), BTN_LEFT, true);
        manager.onPointerButton(at(3), BTN_LEFT, false);
        ASSERT_EQ(delegate.buttons.size(), 2u);
        EXPECT_TRUE(delegate.buttons.front().second);
        EXPECT_FALSE(delegate.buttons.back().second);
    }
}

TEST_F(InputTest, NormalizedAbsolutePointerUsesLogicalScaleAndNegativeDesktopOrigin)
{
    InputManager manager(&seat);
    manager.setDeviceBounds({1920, 1200});
    manager.setDeviceScale(2);
    manager.setTopology({base::Rect(-960, 0, 960, 600), base::Rect(0, 0, 960, 600)});
    manager.onPointerMotionNormalized(at(1), {0.25, 0.5});
    EXPECT_EQ(manager.pointerPosition(), base::PointF(-480, 300));
    manager.onPointerMotionNormalized(at(2), {0.75, 0.5});
    EXPECT_EQ(manager.pointerPosition(), base::PointF(480, 300));
    manager.onPointerMotionNormalized(at(3), {1, 1});
    EXPECT_EQ(manager.pointerPosition(), base::PointF(959, 599));
}

TEST_F(InputTest, CursorPresentationSurvivesConsumedMotionAndHonorsHideWhileIdle)
{
    auto surface = compositor.createSurface();
    auto cursor = compositor.createSurface();
    auto replacement = compositor.createSurface();
    map(surface.get(), {0, 0}, {200, 200});
    map(cursor.get(), {}, {24, 24});
    map(replacement.get(), {}, {16, 16});
    FakePointerDelegate delegate;
    delegate.acceptable = {surface.get()};
    Pointer pointer(&delegate, &seat);
    InputManager manager(&seat);
    auto* fallback =
        cursorContainer->addChild(std::make_unique<scene::ColorNode>(render::Color {1, 1, 1, 1}));
    fallback->setGeometry({0, 0, 14, 14});
    manager.setFallbackCursor(fallback, {});
    manager.onPointerMotionAbsolute(at(1), {50, 50});
    seat.setFocusedSurface(surface.get());
    const auto generation = seat.selection()->generation();
    const auto recipient = seat.selection()->recipient();
    int repaint = 0;
    scene.root()->setChangeCallback([&] {
        ++repaint;
    });
    auto connection = compositor.repaintNeeded.connect([&](bool) {
        ++repaint;
    });
    pointer.setCursor(cursor.get(), {4, 5});
    compositor.updateTextures(renderer);
    auto checkCursor = [&](compositor::Surface* expected) {
        renderer.calls.clear();
        cursorContainer->render(renderer);
        ASSERT_EQ(renderer.calls.size(), 1);
        EXPECT_EQ(renderer.calls.front().texture, expected->node()->texture());
        EXPECT_FALSE(renderer.calls.front().rect.isEmpty());
        EXPECT_TRUE(expected->node()->isEffectivelyVisible());
        EXPECT_EQ(expected->node()->parent(), cursorContainer);
        ASSERT_NE(expected->node()->texture(), nullptr);
        EXPECT_EQ(expected->node()->absolutePosition() + pointer.hotspot(),
                  manager.pointerPosition().toPoint());
        EXPECT_FALSE(fallback->isEffectivelyVisible());
    };
    checkCursor(cursor.get());
    EXPECT_GT(repaint, 0);

    struct ConsumingSink : EventSink {
        bool onPointerMotion(Timestamp, const base::PointF&) override { return true; }
    } sink;

    manager.setEventSink(&sink);
    const auto events = delegate.calls.size();
    repaint = 0;
    manager.onPointerMotionAbsolute(at(2), {300, 300});
    checkCursor(cursor.get());
    EXPECT_GT(repaint, 0);
    EXPECT_EQ(pointer.focusedSurface(), surface.get());
    EXPECT_EQ(delegate.calls.size(), events);
    repaint = 0;
    manager.onPointerMotionAbsolute(at(3), {300, 300});
    pointer.setCursor(cursor.get(), {4, 5});
    compositor.updateTextures(renderer);
    checkCursor(cursor.get());
    EXPECT_EQ(repaint, 0);
    pointer.setCursor(replacement.get(), {2, 3});
    compositor.updateTextures(renderer);
    checkCursor(replacement.get());
    replacement->attach(nullptr, {});
    replacement->commit();
    compositor.updateTextures(renderer);
    renderer.calls.clear();
    cursorContainer->render(renderer);
    EXPECT_TRUE(renderer.calls.empty());
    EXPECT_FALSE(fallback->isEffectivelyVisible());
    map(replacement.get(), {}, {16, 16});
    pointer.setCursor(replacement.get(), {3, 4});
    compositor.updateTextures(renderer);
    checkCursor(replacement.get());
    EXPECT_EQ(cursor->node()->parent(), nullptr);
    EXPECT_GT(repaint, 0);
    repaint = 0;
    pointer.setCursor(nullptr, {});
    renderer.calls.clear();
    cursorContainer->render(renderer);
    EXPECT_TRUE(renderer.calls.empty());
    EXPECT_FALSE(fallback->isEffectivelyVisible());
    EXPECT_GT(repaint, 0);
    repaint = 0;
    pointer.setCursor(nullptr, {});
    manager.onPointerMotionAbsolute(at(4), {310, 310});
    EXPECT_FALSE(fallback->isEffectivelyVisible());
    EXPECT_EQ(repaint, 0);
    pointer.setCursor(replacement.get(), {2, 3});
    replacement.reset();
    EXPECT_FALSE(seat.hasClientCursorRequest());
    EXPECT_TRUE(fallback->isEffectivelyVisible());
    pointer.setCursor(cursor.get(), {4, 5});
    surface.reset();
    EXPECT_FALSE(pointer.focusedSurface());
    EXPECT_EQ(cursor->node()->parent(), nullptr);
    EXPECT_TRUE(fallback->isEffectivelyVisible());
    EXPECT_EQ(seat.selection()->generation(), generation);
    EXPECT_EQ(seat.selection()->recipient(), recipient);
    connection.reset();
    scene.root()->setChangeCallback({});
}

TEST_F(InputTest, ConsumedReleaseCompletesOnlyTheOriginalClientPress)
{
    auto mine = compositor.createSurface();
    auto other = compositor.createSurface();
    map(mine.get(), {0, 0}, {100, 100});
    map(other.get(), {200, 0}, {100, 100});
    FakePointerDelegate first, second;
    first.acceptable = {mine.get()};
    second.acceptable = {other.get()};
    Pointer firstPointer(&first, &seat), secondPointer(&second, &seat);
    InputManager manager(&seat);
    manager.onPointerMotionAbsolute(at(1), {50, 50});
    seat.setFocusedSurface(mine.get());
    manager.onPointerButton(at(2), BTN_LEFT, true);
    ASSERT_EQ(first.buttons.size(), 1u);
    const auto firstEvents = first.calls.size();
    const auto secondEvents = second.calls.size();
    const auto selectionGeneration = seat.selection()->generation();

    struct Sink : EventSink {
        Seat* seat = nullptr;

        bool onPointerButton(Timestamp, const base::PointF&, uint32_t button, bool pressed) override
        {
            if (!pressed)
                EXPECT_EQ(seat->pressedButtons() & buttonFlagFromEvdev(button), NoButton);
            return true;
        }
    } sink;

    sink.seat = &seat;
    manager.setEventSink(&sink);
    manager.warpPointer({250, 50});
    manager.onPointerButton(at(3), BTN_RIGHT, false);
    EXPECT_EQ(first.calls.size(), firstEvents);
    EXPECT_EQ(seat.pressedButtons(), LeftButton);
    manager.onPointerButton(at(4), BTN_LEFT, false);
    ASSERT_EQ(first.buttons.size(), 2u);
    EXPECT_EQ(first.buttons.back(), std::make_pair(ButtonFlags(LeftButton), false));
    EXPECT_EQ(second.calls.size(), secondEvents);
    EXPECT_EQ(firstPointer.focusedSurface(), mine.get());
    EXPECT_EQ(seat.focusedSurface(), mine.get());
    EXPECT_EQ(seat.selection()->generation(), selectionGeneration);
    EXPECT_EQ(seat.pressedButtons(), NoButton);
    manager.onPointerButton(at(5), BTN_LEFT, false);
    EXPECT_EQ(first.buttons.size(), 2u);

    manager.onPointerButton(at(6), BTN_LEFT, true);
    manager.onPointerButton(at(7), BTN_LEFT, false);
    EXPECT_EQ(first.buttons.size(), 2u);
    EXPECT_EQ(second.calls.size(), secondEvents);

    manager.setEventSink(nullptr);
    manager.onPointerMotionAbsolute(at(8), {50, 50});
    manager.onPointerButton(at(9), BTN_LEFT, true);
    manager.setEventSink(&sink);
    mine.reset();
    manager.onPointerButton(at(10), BTN_LEFT, false);
    EXPECT_EQ(seat.pressedButtons(), NoButton);
    EXPECT_EQ(second.calls.size(), secondEvents);
}

TEST_F(InputTest, PairedReleaseMayDestroyItsPointer)
{
    auto surface = compositor.createSurface();
    map(surface.get(), {}, {100, 100});
    std::unique_ptr<Pointer> pointer;

    struct DestroyingDelegate : FakePointerDelegate {
        std::unique_ptr<Pointer>* pointer;

        void onPointerButton(Timestamp, ButtonFlags, bool pressed) override
        {
            if (!pressed)
                pointer->reset();
        }
    } delegate;

    delegate.pointer = &pointer;
    pointer = std::make_unique<Pointer>(&delegate, &seat);
    seat.onPointerMotion(at(1), {50, 50});
    seat.onPointerButton(at(2), {50, 50}, BTN_LEFT, true);
    const auto frames = delegate.frames;
    seat.releasePointerButton(at(3), BTN_LEFT);
    EXPECT_FALSE(pointer);
    EXPECT_TRUE(delegate.destroying);
    EXPECT_EQ(delegate.frames, frames);
    EXPECT_EQ(seat.pressedButtons(), NoButton);
}

TEST_F(InputTest, FocusMovedWhileAKeyIsConsumedKeepsTheNewSurfaceConsistent)
{
    auto first = compositor.createSurface();
    auto second = compositor.createSurface();
    map(first.get(), base::Point(0, 0), base::Size(100, 100));
    map(second.get(), base::Point(200, 0), base::Size(100, 100));
    auto delegate = std::make_unique<FakeKeyboardDelegate>();
    FakeKeyboardDelegate* raw = delegate.get();
    Keyboard keyboard(std::move(delegate), &seat);
    seat.setFocusedSurface(first.get());
    raw->keys.clear();

    struct Sink : EventSink {
        Seat* seat = nullptr;
        compositor::Surface* target = nullptr;

        bool onKey(Timestamp, uint32_t code, bool pressed) override
        {
            if (code != KEY_A)
                return false;
            if (pressed)
                seat->setFocusedSurface(target);
            return true;
        }
    } sink;

    sink.seat = &seat;
    sink.target = second.get();
    InputManager manager(&seat);
    manager.setEventSink(&sink);
    manager.onKey(at(1), KEY_A, true);
    EXPECT_EQ(second.get(), keyboard.focusedSurface());
    ASSERT_EQ(1u, raw->leaves.size());
    ASSERT_EQ(2u, raw->enters.size());
    manager.onKey(at(2), KEY_A, false);
    manager.setEventSink(nullptr);

    size_t presses = 0, releases = 0;
    for (const auto& key : raw->keys) {
        if (key.code == KEY_A)
            ++(key.pressed ? presses : releases);
    }
    EXPECT_EQ(0u, presses);
    EXPECT_EQ(raw->enterKeys.count(KEY_A), releases);

    raw->keys.clear();
    manager.onKey(at(3), KEY_B, true);
    manager.onKey(at(4), KEY_B, false);
    ASSERT_EQ(2u, raw->keys.size());
    EXPECT_EQ(KEY_B, raw->keys[0].code);
    EXPECT_TRUE(raw->keys[0].pressed);
}
