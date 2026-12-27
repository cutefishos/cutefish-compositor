// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>
#include <linux/input-event-codes.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include "base/geometry.h"
#include "compositor/compositor.h"
#include "compositor/shm_pool.h"
#include "compositor/surface.h"
#include "decoration/decoration.h"
#include "decoration/decoration_theme.h"
#include "decoration/shadow_node.h"
#include "fake_renderer.h"
#include "input/input_manager.h"
#include "input/pointer.h"
#include "input/pointer_delegate.h"
#include "input/seat.h"
#include "input/touch.h"
#include "input/touch_delegate.h"
#include "render/renderer.h"
#include "render/rounded_shape.h"
#include "scene/node.h"
#include "scene/scene.h"
#include "scene/surface_node.h"
#include "scene/window_animation.h"
#include "shm_test_util.h"
#include "wm/activation.h"
#include "wm/resize_handles.h"
#include "wm/shadow_controller.h"
#include "wm/shell_surface.h"
#include "wm/toplevel_event_handler.h"
#include "wm/window.h"
#include "wm/window_manager.h"
#include "wm/window_visual_controller.h"
#include "wm/window_state.h"
#include "wm/wm_shadow_controller_delegate.h"

using namespace cutefish;
using namespace cutefish::wm;

namespace {

const base::Rect kOutput(0, 0, 1000, 800);

TEST(DecorationThemeTest, DarkModeSwapsThePaletteAndTellsObservers)
{
    struct Observer : decoration::ThemeObserver {
        int changes = 0;
        void onThemeChanged() override { ++changes; }
    } observer;
    decoration::Theme theme;
    theme.addObserver(&observer);
    const float lightTitleBar = theme.palette().titleBar.r;

    theme.setDarkMode(true);
    EXPECT_EQ(observer.changes, 1);
    EXPECT_LT(theme.palette().titleBar.r, lightTitleBar);
    EXPECT_GT(theme.captionColor(true).r, theme.palette().titleBar.r);

    theme.setDarkMode(true);
    EXPECT_EQ(observer.changes, 1);

    theme.removeObserver(&observer);
    theme.setDarkMode(false);
    EXPECT_EQ(observer.changes, 1);
    EXPECT_FLOAT_EQ(theme.palette().titleBar.r, lightTitleBar);
}

TEST(DecorationThemeTest, ReduceTransparencySetsTheModesOpaqueBackdrop)
{
    struct Observer : decoration::ThemeObserver {
        int changes = 0;
        void onThemeChanged() override { ++changes; }
    } observer;
    decoration::Theme theme;
    theme.addObserver(&observer);
    EXPECT_FALSE(render::opaqueBackdrop());

    theme.setReduceTransparency(true);
    EXPECT_EQ(observer.changes, 1);
    EXPECT_EQ(render::opaqueBackdrop(), theme.palette().opaqueBackdrop);
    const render::Color light = theme.palette().opaqueBackdrop;

    theme.setDarkMode(true);
    EXPECT_EQ(render::opaqueBackdrop(), theme.palette().opaqueBackdrop);
    EXPECT_LT(render::opaqueBackdrop()->r, light.r);

    theme.setReduceTransparency(true);
    EXPECT_EQ(observer.changes, 2);
    theme.setReduceTransparency(false);
    EXPECT_EQ(observer.changes, 3);
    EXPECT_FALSE(render::opaqueBackdrop());

    theme.setDarkMode(false);
    EXPECT_FALSE(render::opaqueBackdrop());
    theme.removeObserver(&observer);
}

TEST(DecorationThemeTest, SaverOverridesMaterialExemptionsWithoutChangingUserPreference)
{
    decoration::Theme theme;
    render::GlassParams dock;
    dock.ignoresOpaqueBackdrop = true;
    theme.setReduceTransparency(true);
    EXPECT_FALSE(render::usesOpaqueBackdrop(dock));
    const auto before = render::backdropPolicyRevision();
    theme.setPowerSaver(true);
    EXPECT_EQ(render::effectiveOpaqueBackdrop(dock), theme.palette().opaqueBackdrop);
    EXPECT_NE(render::backdropPolicyRevision(), before);
    const auto forced = render::backdropPolicyRevision();
    theme.setPowerSaver(true);
    EXPECT_EQ(render::backdropPolicyRevision(), forced);
    theme.setPowerSaver(false);
    EXPECT_TRUE(theme.reduceTransparency());
    EXPECT_FALSE(render::usesOpaqueBackdrop(dock));
    EXPECT_TRUE(render::usesOpaqueBackdrop({}));
    theme.setReduceTransparency(false);
}

TEST(DecorationRasterTest, WindowSilhouetteCornersAreContinuous)
{
    decoration::Image window({20, 20});
    decoration::fillContinuousRoundedRect(window, {0, 0, 20, 20}, 10, {1, 1, 1, 1});
    EXPECT_GT(window.bits()[(2 * 20 + 2) * 4 + 3], 240);
}

input::Timestamp at(int ms)
{
    return input::Timestamp(std::chrono::milliseconds(ms));
}

class RecordingPointerDelegate : public input::PointerDelegate
{
public:
    std::vector<compositor::Surface *> enters;
    std::vector<compositor::Surface *> leaves;
    int motions = 0;
    int buttons = 0;

    void onPointerDestroying(input::Pointer *) override { }

    bool canAcceptPointerEventsForSurface(compositor::Surface *) const override { return true; }

    void onPointerEnter(compositor::Surface *surface, const base::PointF &,
                        input::ButtonFlags) override
    {
        enters.push_back(surface);
    }

    void onPointerLeave(compositor::Surface *surface) override { leaves.push_back(surface); }

    void onPointerMotion(input::Timestamp, const base::PointF &) override { ++motions; }

    void onPointerButton(input::Timestamp, input::ButtonFlags, bool) override { ++buttons; }

    void onPointerScroll(input::Timestamp, const base::PointF &, bool) override { }

    void onFingerScrollStop(input::Timestamp) override { }

    void onPointerFrame() override { }
};

class RecordingTouchDelegate : public input::TouchDelegate
{
public:
    std::vector<std::string> calls;

    void onTouchDestroying(input::Touch *) override { }

    bool canAcceptTouchEventsForSurface(compositor::Surface *) const override { return true; }

    void onTouchDown(compositor::Surface *, input::Timestamp, int32_t,
                     const base::PointF &) override
    {
        calls.push_back("down");
    }

    void onTouchUp(input::Timestamp, int32_t) override { calls.push_back("up"); }

    void onTouchMotion(input::Timestamp, int32_t, const base::PointF &) override
    {
        calls.push_back("motion");
    }

    void onTouchFrame() override { }

    void onTouchCancel() override { calls.push_back("cancel"); }
};

struct Recorder {
    std::vector<ShellSurface::ConfigureState> configures;
    std::vector<uint32_t> serials;
    int closes = 0;
    uint32_t nextSerial = 1;

    ShellSurface::ConfigureState last() const { return configures.back(); }
};

class DecorationTest : public testing::Test
{
protected:
    scene::Scene scene;
    scene::Node *surfaceContainer =
            scene.root()->addChild(std::make_unique<scene::Node>("surfaces"));
    scene::Node *cursorContainer =
            scene.root()->addChild(std::make_unique<scene::Node>("cursor"));
    compositor::Compositor compositor {surfaceContainer};
    testsupport::FakeRenderer renderer;
    input::Seat seat {&compositor};
    input::InputManager input {&seat};
    WindowManager manager {&compositor, &seat};
    decoration::Theme theme;
    decoration::DecorationProvider provider {&theme};
    decoration::ShadowProvider shadowProvider {&theme};
    WmShadowControllerDelegate shadowDelegate;
    ShadowController shadowController {&manager, &shadowProvider, &shadowDelegate};

    std::vector<std::unique_ptr<compositor::Surface>> surfaces;
    std::vector<std::unique_ptr<ShellSurface>> shells;
    std::vector<std::unique_ptr<Recorder>> recorders;
    std::shared_ptr<compositor::ShmPool> pool = testsupport::makePool(8 << 20);

    void SetUp() override
    {
        scene.setSize(kOutput.size());
        seat.setCursorContainer(cursorContainer);
        manager.setOutputBounds(kOutput);
        manager.setFrameProvider(&provider);
        input.setBounds(kOutput.size());
        input.setEventSink(&manager);
    }

    void TearDown() override
    {
        shells.clear();
        seat.shutdown();
    }

    Insets insets() const { return theme.metrics().insets(); }

    compositor::Surface *makeSurface()
    {
        surfaces.push_back(compositor.createSurface());
        return surfaces.back().get();
    }

    void attach(compositor::Surface *surface, const base::Size &size)
    {
        auto buffer = pool->createBuffer(size, 0, size.width() * 4,
                                         render::PixelFormat::Bgrx8888,
                                         nullptr);
        surface->attach(buffer, {});
        surface->damage(base::Rect(base::Point(), size));
    }

    ShellSurface *makeShell(Recorder **recorderOut = nullptr)
    {
        recorders.push_back(std::make_unique<Recorder>());
        Recorder *recorder = recorders.back().get();
        shells.push_back(std::make_unique<ShellSurface>(&manager, makeSurface()));
        ShellSurface *shell = shells.back().get();

        shell->setConfigureCallback([recorder](const ShellSurface::ConfigureState &state) {
            recorder->configures.push_back(state);
            recorder->serials.push_back(recorder->nextSerial);
            return recorder->nextSerial++;
        });
        shell->setCloseCallback([recorder] {
            ++recorder->closes;
        });

        if (recorderOut)
            *recorderOut = recorder;
        return shell;
    }

    // The decoration is negotiated before the first buffer, as the protocol requires.
    ShellSurface *makeToplevel(const base::Size &size, bool serverSide = true,
                               Recorder **recorderOut = nullptr)
    {
        Recorder *recorder = nullptr;
        ShellSurface *shell = makeShell(&recorder);
        shell->setToplevel();
        shell->setHasDecorationObject(true);
        shell->setRequestedDecorationMode(serverSide ? ShellSurface::DecorationMode::ServerSide
                                                     : ShellSurface::DecorationMode::ClientSide);
        shell->rootSurface()->commit();
        EXPECT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
        attach(shell->rootSurface(), size);
        shell->rootSurface()->commit();
        compositor.updateTextures(renderer);
        if (recorderOut)
            *recorderOut = recorder;
        return shell;
    }

    ShellSurface *makeUndecoratedToplevel(const base::Size &size, Recorder **recorderOut = nullptr)
    {
        Recorder *recorder = nullptr;
        ShellSurface *shell = makeShell(&recorder);
        shell->setToplevel();
        shell->rootSurface()->commit();
        EXPECT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
        attach(shell->rootSurface(), size);
        shell->rootSurface()->commit();
        compositor.updateTextures(renderer);
        if (recorderOut)
            *recorderOut = recorder;
        return shell;
    }

    decoration::Decoration *frameOf(Window *window)
    {
        return static_cast<decoration::Decoration *>(window->frame());
    }

    // Output coordinates of a point in the window's frame.
    base::PointF onFrame(Window *window, const base::Point &framePoint)
    {
        return base::PointF(window->bounds().topLeft() + framePoint);
    }

    base::PointF onTitleBar(Window *window)
    {
        return onFrame(window,
                       base::Point(window->bounds().width() / 2, theme.metrics().titleBarHeight / 2));
    }

    void press(const base::PointF &location)
    {
        input.warpPointer(location);
        input.onPointerButton(at(1), BTN_LEFT, true);
    }

    void release(const base::PointF &location)
    {
        input.warpPointer(location);
        input.onPointerButton(at(2), BTN_LEFT, false);
    }

    // The touchscreen spans the output: libinput's coordinates are normalized.
    static base::PointF normalized(const base::PointF &location)
    {
        return base::PointF(location.x() / kOutput.width(), location.y() / kOutput.height());
    }

    void touchDown(int ms, int32_t id, const base::PointF &location)
    {
        input.onTouchDown(at(ms), id, normalized(location));
        input.onTouchFrame(at(ms));
    }

    void touchMotion(int ms, int32_t id, const base::PointF &location)
    {
        input.onTouchMotion(at(ms), id, normalized(location));
        input.onTouchFrame(at(ms));
    }

    void touchUp(int ms, int32_t id)
    {
        input.onTouchUp(at(ms), id);
        input.onTouchFrame(at(ms));
    }
};

TEST_F(DecorationTest, TheFrameSitsOutsideTheClientArea)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    ASSERT_NE(nullptr, window);
    ASSERT_NE(nullptr, window->frame());

    EXPECT_EQ(insets(), window->frameInsets());
    EXPECT_EQ(base::Size(400, 300), window->contentBounds().size());
    EXPECT_EQ(insets().outset(base::Size(400, 300)), window->bounds().size());
    EXPECT_EQ(window->bounds().topLeft() + insets().topLeft(), window->contentBounds().topLeft());
    EXPECT_EQ(window->contentBounds().topLeft(), shell->rootSurface()->node()->absolutePosition());
}

TEST_F(DecorationTest, TheCaptionIsMadeAgainOnceRenderResourcesAreReleased)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    shell->setTitle("Caption");
    Window *window = shell->window();
    ASSERT_NE(nullptr, window);
    scene::Node *node = nullptr;
    for (scene::Node *child : window->visualNode()->children()) {
        if (child->name() == "decoration")
            node = child;
    }
    ASSERT_NE(nullptr, node);

    node->render(renderer);
    const int created = renderer.createdTextures;
    ASSERT_GT(created, 0);
    node->render(renderer);
    EXPECT_EQ(created, renderer.createdTextures);

    node->releaseRenderResources();
    node->render(renderer);
    EXPECT_EQ(created + 1, renderer.createdTextures);
}

TEST_F(DecorationTest, TheConfigureSizeDescribesTheClientAreaAndNotTheFrame)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeToplevel(base::Size(400, 300), true, &recorder);
    EXPECT_EQ(base::Size(400, 300), shell->window()->contentBounds().size());

    shell->window()->requestBounds(base::Rect(100, 100, 500, 400));
    EXPECT_EQ(insets().inset(base::Size(500, 400)), recorder->last().size);
}

TEST_F(DecorationTest, AClientDecoratedWindowKeepsItsOwnGeometry)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300), /*serverSide=*/false);
    Window *window = shell->window();

    EXPECT_EQ(nullptr, window->frame());
    EXPECT_TRUE(window->frameInsets().isNull());
    EXPECT_EQ(base::Size(400, 300), window->bounds().size());
    EXPECT_EQ(window->bounds(), window->contentBounds());
}

TEST_F(DecorationTest, AClientThatNeverNegotiatesIsNotDecorated)
{
    ShellSurface *shell = makeUndecoratedToplevel(base::Size(400, 300));
    EXPECT_EQ(ShellSurface::DecorationMode::ClientSide, shell->decorationMode());
    EXPECT_EQ(nullptr, shell->window()->frame());
    EXPECT_EQ(base::Size(400, 300), shell->window()->bounds().size());
}

TEST_F(DecorationTest, TurningTheFrameOnKeepsTheClientAreaWhereItIs)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300), /*serverSide=*/false);
    Window *window = shell->window();
    const base::Rect content = window->contentBounds();

    shell->setRequestedDecorationMode(ShellSurface::DecorationMode::ServerSide);

    ASSERT_NE(nullptr, window->frame());
    EXPECT_EQ(content, window->contentBounds());
    EXPECT_EQ(insets().outset(content), window->bounds());
}

TEST_F(DecorationTest, TurningTheFrameOffGivesTheOuterBoundsBackToTheClient)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    const base::Rect content = window->contentBounds();

    shell->setRequestedDecorationMode(ShellSurface::DecorationMode::ClientSide);

    EXPECT_EQ(nullptr, window->frame());
    EXPECT_EQ(content, window->bounds());
    EXPECT_EQ(content, window->contentBounds());
}

TEST_F(DecorationTest, AMaximizedWindowFillsTheWorkAreaAndTheClientGetsWhatIsLeft)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeToplevel(base::Size(400, 300), true, &recorder);
    Window *window = shell->window();

    window->maximize();

    EXPECT_EQ(manager.workAreaFor(window), window->bounds());
    const Insets maximizedInsets {0, insets().top, 0, 0};
    EXPECT_EQ(maximizedInsets.inset(manager.workAreaFor(window)), window->contentBounds());
    EXPECT_EQ(maximizedInsets.inset(kOutput.size()), recorder->last().size);
    EXPECT_EQ(maximizedInsets, window->frameInsets());
}

TEST_F(DecorationTest, RestoringComesBackToTheOuterBoundsItLeft)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    const base::Rect bounds = window->bounds();

    window->maximize();
    window->restore();

    EXPECT_EQ(bounds, window->bounds());
    EXPECT_EQ(insets().inset(bounds), window->contentBounds());
}

TEST_F(DecorationTest, FullscreenTakesTheFrameAwayAndLeavingItBringsItBack)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeToplevel(base::Size(400, 300), true, &recorder);
    Window *window = shell->window();
    const base::Rect bounds = window->bounds();

    window->setFullscreen(true);

    EXPECT_EQ(kOutput, window->bounds());
    EXPECT_TRUE(window->frameInsets().isNull());
    EXPECT_EQ(kOutput, window->contentBounds());
    EXPECT_EQ(kOutput.size(), recorder->last().size);
    EXPECT_NE(nullptr, window->frame());

    window->setFullscreen(false);

    EXPECT_EQ(bounds, window->bounds());
    EXPECT_EQ(insets(), window->frameInsets());
    EXPECT_EQ(insets().inset(bounds), window->contentBounds());
}

TEST_F(DecorationTest, TheMinimumSizeCoversTheFrameAsWellAsTheClientArea)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    shell->setMinimumSize(base::Size(200, 150));
    shell->rootSurface()->commit();

    Window *window = shell->window();
    EXPECT_EQ(base::Size(200, 150), window->minimumSize());
    EXPECT_EQ(insets().outset(base::Size(200, 150)), window->minimumOuterSize());
}

TEST_F(DecorationTest, TheFrameOwnsItsTitleBarButNotTheClientArea)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();

    FrameArea area = FrameArea::None;
    EXPECT_EQ(window, manager.frameAt(onTitleBar(window), &area));
    EXPECT_EQ(FrameArea::TitleBar, area);

    EXPECT_EQ(nullptr, manager.frameAt(base::PointF(wm::centerPixel(window->contentBounds()))));
}

TEST_F(DecorationTest, EveryEdgeAndCornerResolvesToItsResizeEdge)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    decoration::Decoration *frame = frameOf(window);
    const base::Rect bounds = window->bounds();

    struct Case {
        base::Point point;
        ResizeEdge edge;
    };

    const int right = bounds.width() - 1;
    const int bottom = bounds.height() - 1;
    const Case cases[] = {
            {base::Point(bounds.width() / 2, 0), ResizeEdge::Top},
            {base::Point(bounds.width() / 2, bottom), ResizeEdge::Bottom},
            {base::Point(0, bounds.height() / 2), ResizeEdge::Left},
            {base::Point(right, bounds.height() / 2), ResizeEdge::Right},
            {base::Point(0, 0), ResizeEdge::TopLeft},
            {base::Point(right, 0), ResizeEdge::TopRight},
            {base::Point(0, bottom), ResizeEdge::BottomLeft},
            {base::Point(right, bottom), ResizeEdge::BottomRight},
    };

    for (const Case &testCase : cases) {
        EXPECT_EQ(FrameArea::ResizeBorder, frame->areaAt(onFrame(window, testCase.point)))
                << toString(testCase.edge);

        press(onFrame(window, testCase.point));
        EXPECT_TRUE(manager.eventHandler()->isDragging()) << toString(testCase.edge);
        EXPECT_EQ(testCase.edge, manager.eventHandler()->draggedEdge()) << toString(testCase.edge);
        manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Revert);
    }
}

TEST_F(DecorationTest, TheResizeGripReachesOutsideTheWindow)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    const base::Point outside = window->bounds().bottomRight() - base::Point(1, 1) + base::Point(2, 2);

    EXPECT_EQ(FrameArea::ResizeBorder, frameOf(window)->areaAt(base::PointF(outside)));
    EXPECT_EQ(window, manager.frameAt(base::PointF(outside)));
}

TEST_F(DecorationTest, TheResizeBorderFollowsTheRoundedCorner)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    decoration::Decoration *frame = frameOf(window);
    const decoration::Metrics metrics;
    const auto visual = wm::WindowVisualController::evaluate(*window);
    ASSERT_GT(visual.shape.radius, metrics.resizeMargin);
    const render::RoundedShape shape {base::RectF(base::SizeF(window->bounds().width(), window->bounds().height())),
                                      visual.shape.radius};

    const base::Rect close = frame->buttons()[0].geometry();
    bool beyondTheSquareBorder = false;
    for (int i = 0; i < 20; ++i) {
        const base::Point point(i, i);
        const bool border =
                shape.distance(base::PointF(point.x() + 0.5, point.y() + 0.5)) > -metrics.resizeMargin;
        beyondTheSquareBorder |= border && i >= metrics.resizeMargin;
        const FrameArea inside = close.contains(point) ? FrameArea::CaptionButton : FrameArea::TitleBar;
        EXPECT_EQ(border ? FrameArea::ResizeBorder : inside,
                  frame->areaAt(onFrame(window, point)))
                << i;
        if (!border)
            continue;
        press(onFrame(window, point));
        EXPECT_EQ(ResizeEdge::TopLeft, manager.eventHandler()->draggedEdge()) << i;
        manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Revert);
    }
    EXPECT_TRUE(beyondTheSquareBorder);

    const int corner = std::max(
            metrics.resizeCorner,
            int(std::ceil(render::cornerExtent(shape.radius, shape.bounds.width() / 2)))
                    + metrics.resizeMargin);
    ASSERT_GT(corner, metrics.resizeCorner);
    press(onFrame(window, base::Point(corner - 1, 0)));
    EXPECT_EQ(ResizeEdge::TopLeft, manager.eventHandler()->draggedEdge());
    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Revert);
    press(onFrame(window, base::Point(corner, 0)));
    EXPECT_EQ(ResizeEdge::Top, manager.eventHandler()->draggedEdge());
    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Revert);
}

TEST_F(DecorationTest, ACaptionButtonIsNotTheTitleBar)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    decoration::Decoration *frame = frameOf(window);

    ASSERT_EQ(3u, frame->buttons().size());
    for (const decoration::CaptionButton &button : frame->buttons()) {
        EXPECT_EQ(FrameArea::CaptionButton,
                  frame->areaAt(
                          onFrame(window, wm::centerPixel(button.geometry()))));
    }
}

TEST_F(DecorationTest, TheButtonsCentreInTheTitleBarAtItsStart)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    decoration::Decoration *frame = frameOf(shell->window());
    const auto &metrics = theme.metrics();

    const auto &buttons = frame->buttons();
    ASSERT_EQ(3u, buttons.size());
    EXPECT_EQ(decoration::CaptionButtonType::Close, buttons[0].type());
    EXPECT_EQ(decoration::CaptionButtonType::Minimize, buttons[1].type());
    EXPECT_EQ(decoration::CaptionButtonType::Maximize, buttons[2].type());
    const int top = (metrics.titleBarHeight - metrics.buttonSize) / 2;
    EXPECT_EQ(top, buttons.front().geometry().left());
    for (size_t index = 0; index < buttons.size(); ++index) {
        const base::Rect geometry = buttons[index].geometry();
        EXPECT_EQ(base::Size(metrics.buttonSize, metrics.buttonSize), geometry.size());
        EXPECT_EQ(top, geometry.top());
        if (index > 0)
            EXPECT_EQ(metrics.buttonSpacing,
                      geometry.left() - buttons[index - 1].geometry().right());
    }
}

TEST_F(DecorationTest, ColoredWindowControlsSitCloser)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    decoration::Decoration *frame = frameOf(shell->window());
    const auto gap = [frame] { return frame->buttons()[1].geometry().left() - frame->buttons()[0].geometry().right(); };
    EXPECT_EQ(int(ui::window_controls::kSpacing), gap());
    theme.setColoredWindowControls(true);
    EXPECT_EQ(int(ui::window_controls::kColoredSpacing), gap());
    theme.setColoredWindowControls(false);
    EXPECT_EQ(int(ui::window_controls::kSpacing), gap());
}

TEST_F(DecorationTest, TheDebugBoundsAreTheFrameInOutputCoordinates)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    decoration::Decoration *frame = frameOf(window);
    const base::Point origin = window->bounds().topLeft();

    EXPECT_EQ(base::Rect(origin, base::Size(window->bounds().width(), theme.metrics().titleBarHeight)),
              frame->titleBarBounds());
    const std::vector<base::Rect> bounds = frame->captionButtonBounds();
    ASSERT_EQ(frame->buttons().size(), bounds.size());
    for (size_t index = 0; index < bounds.size(); ++index)
        EXPECT_EQ(frame->buttons()[index].geometry().translated(origin),
                  bounds[index]);
}

TEST_F(DecorationTest, AWindowUnderAnotherOneDoesNotGetTheFrameHit)
{
    ShellSurface *lower = makeToplevel(base::Size(400, 300));
    lower->window()->setBounds(base::Rect(100, 100, 402, 332));
    ShellSurface *upper = makeToplevel(base::Size(400, 300));
    upper->window()->setBounds(base::Rect(100, 100, 402, 332));
    manager.raise(upper->window());

    EXPECT_EQ(upper->window(), manager.frameAt(onTitleBar(upper->window())));
}

TEST_F(DecorationTest, PressingTheTitleBarStartsAMove)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    const base::Rect bounds = window->bounds();

    press(onTitleBar(window));
    ASSERT_TRUE(manager.eventHandler()->isDragging());
    EXPECT_EQ(window, manager.eventHandler()->draggedWindow());
    EXPECT_EQ(ResizeEdge::None, manager.eventHandler()->draggedEdge());

    input.onPointerMotion(at(2), base::PointF(40, 30));
    EXPECT_EQ(bounds.translated(40, 30), window->bounds());

    release(onTitleBar(window));
    EXPECT_FALSE(manager.eventHandler()->isDragging());
}

TEST_F(DecorationTest, TheClientNeverSeesInputOverTheFrame)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();

    RecordingPointerDelegate delegate;
    input::Pointer pointer(&delegate, &seat);

    input.warpPointer(base::PointF(wm::centerPixel(window->contentBounds())));
    input.onPointerMotion(at(1), base::PointF(0, 0));
    ASSERT_EQ(1u, delegate.enters.size());
    EXPECT_EQ(shell->rootSurface(), delegate.enters.front());
    const int motions = delegate.motions;

    input.warpPointer(onTitleBar(window));
    input.onPointerMotion(at(2), base::PointF(0, 0));
    EXPECT_EQ(1u, delegate.leaves.size());
    EXPECT_EQ(motions, delegate.motions);

    input.onPointerButton(at(3), BTN_LEFT, true);
    EXPECT_EQ(0, delegate.buttons);
    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Revert);
}

TEST_F(DecorationTest, ADragFromTheClientAreaKeepsThePointerOverTheFrame)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();

    RecordingPointerDelegate delegate;
    input::Pointer pointer(&delegate, &seat);

    input.warpPointer(base::PointF(wm::centerPixel(window->contentBounds())));
    input.onPointerMotion(at(1), base::PointF(0, 0));
    input.onPointerButton(at(2), BTN_LEFT, true);
    ASSERT_EQ(1, delegate.buttons);
    const int motions = delegate.motions;

    input.warpPointer(onTitleBar(window));
    input.onPointerMotion(at(3), base::PointF(0, 0));
    input.warpPointer(base::PointF(900, 700));
    input.onPointerMotion(at(4), base::PointF(0, 0));
    EXPECT_TRUE(delegate.leaves.empty());
    EXPECT_EQ(motions + 2, delegate.motions);
    EXPECT_FALSE(manager.eventHandler()->isDragging());

    input.onPointerButton(at(5), BTN_LEFT, false);
    EXPECT_EQ(2, delegate.buttons);
}

TEST_F(DecorationTest, TheCloseButtonAsksTheClientToClose)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeToplevel(base::Size(400, 300), true, &recorder);
    Window *window = shell->window();
    const base::Rect close = frameOf(window)->buttons()[0].geometry();

    press(onFrame(window, wm::centerPixel(close)));
    EXPECT_TRUE(frameOf(window)->isTrackingPress());
    EXPECT_EQ(0, recorder->closes);

    release(onFrame(window, wm::centerPixel(close)));
    EXPECT_EQ(1, recorder->closes);
    EXPECT_FALSE(manager.windows().empty());
}

TEST_F(DecorationTest, APressThatWandersOffItsButtonDoesNothing)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeToplevel(base::Size(400, 300), true, &recorder);
    Window *window = shell->window();
    const base::Rect close = frameOf(window)->buttons()[0].geometry();

    press(onFrame(window, wm::centerPixel(close)));
    release(onTitleBar(window));

    EXPECT_EQ(0, recorder->closes);
    EXPECT_FALSE(frameOf(window)->isTrackingPress());
    EXPECT_FALSE(manager.eventHandler()->isDragging());
}

TEST_F(DecorationTest, TheMinimizeButtonMinimizes)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    const base::Rect minimize = frameOf(window)->buttons()[1].geometry();

    press(onFrame(window, wm::centerPixel(minimize)));
    release(onFrame(window, wm::centerPixel(minimize)));

    EXPECT_EQ(WindowStateType::Minimized, window->stateType());
    EXPECT_FALSE(window->isVisible());
}

TEST_F(DecorationTest, TheMaximizeButtonMaximizesAndThenRestores)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeToplevel(base::Size(400, 300), true, &recorder);
    Window *window = shell->window();
    const base::Rect maximize = frameOf(window)->buttons()[2].geometry();

    press(onFrame(window, wm::centerPixel(maximize)));
    release(onFrame(window, wm::centerPixel(maximize)));
    EXPECT_EQ(WindowStateType::Maximized, window->stateType());
    EXPECT_TRUE(frameOf(window)->isRestoreButton());

    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), window->contentBounds().size());
    shell->rootSurface()->commit();
    const base::Rect restore = frameOf(window)->buttons()[2].geometry();
    press(onFrame(window, wm::centerPixel(restore)));
    release(onFrame(window, wm::centerPixel(restore)));
    EXPECT_EQ(WindowStateType::Normal, window->stateType());
}

TEST_F(DecorationTest, DoubleClickingTheTitleBarTogglesMaximize)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();

    const base::PointF point = onTitleBar(window);
    input.warpPointer(point);
    input.onPointerButton(at(0), BTN_LEFT, true);
    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Revert);
    input.onPointerButton(at(0), BTN_LEFT, false);
    input.onPointerButton(at(100), BTN_LEFT, true);

    EXPECT_EQ(WindowStateType::Maximized, window->stateType());
}

TEST_F(DecorationTest, AFingerOnTheTitleBarDragsTheWindow)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    const base::Rect bounds = window->bounds();
    const base::PointF start = onTitleBar(window);

    touchDown(1, 1, start);
    ASSERT_TRUE(manager.eventHandler()->isTouchDrag());
    EXPECT_EQ(window, manager.eventHandler()->draggedWindow());

    touchMotion(2, 1, start + base::PointF(40, 30));
    EXPECT_EQ(bounds.translated(40, 30), window->bounds());

    input.onPointerMotion(at(3), base::PointF(100, 100));
    input.onPointerButton(at(3), BTN_LEFT, true);
    input.onPointerButton(at(3), BTN_LEFT, false);
    touchDown(3, 2, base::PointF(900, 700));
    touchMotion(3, 2, base::PointF(800, 600));
    touchUp(3, 2);
    EXPECT_TRUE(manager.eventHandler()->isDragging());
    EXPECT_EQ(bounds.translated(40, 30), window->bounds());

    touchUp(4, 1);
    EXPECT_FALSE(manager.eventHandler()->isDragging());
    EXPECT_EQ(bounds.translated(40, 30), window->bounds());
}

TEST_F(DecorationTest, AFingerOnAResizeBorderResizes)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    const base::Rect bounds = window->bounds();
    const base::PointF left = onFrame(window, {-2, 100});

    touchDown(1, 1, left);
    ASSERT_TRUE(manager.eventHandler()->isTouchDrag());
    EXPECT_EQ(ResizeEdge::Left, manager.eventHandler()->draggedEdge());
    touchMotion(2, 1, left - base::PointF(30, 0));
    EXPECT_EQ(bounds.adjusted(-30, 0, 0, 0), window->bounds());
    touchUp(3, 1);
    EXPECT_FALSE(manager.eventHandler()->isDragging());
}

class ServerResizeTest : public DecorationTest
{
protected:
    Window *makeWindow(bool serverResize = true)
    {
        ShellSurface *shell = makeToplevel(base::Size(400, 300), /*serverSide=*/false);
        shell->rootSurface()->setServerResize(serverResize);
        Window *window = shell->window();
        window->setBounds(base::Rect(100, 100, 400, 300));
        return window;
    }

    ResizeEdge edgeAt(const base::PointF &location, bool touch = false)
    {
        ResizeEdge edge = ResizeEdge::None;
        manager.resizeHandleAt(location, touch, &edge);
        return edge;
    }
};

TEST_F(ServerResizeTest, OnlyAWindowThatAsksGetsEdgeHandles)
{
    Window *window = makeWindow(/*serverResize=*/false);
    const base::PointF right(window->bounds().right() + 2, wm::centerPixel(window->bounds()).y());

    press(right);
    EXPECT_FALSE(manager.eventHandler()->isDragging());
    release(right);

    window->rootSurface()->setServerResize(true);
    press(right);
    ASSERT_TRUE(manager.eventHandler()->isDragging());
    EXPECT_EQ(window, manager.eventHandler()->draggedWindow());
    EXPECT_EQ(ResizeEdge::Right, manager.eventHandler()->draggedEdge());
    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Revert);
}

TEST_F(ServerResizeTest, TheHandlesReachOutsideAndOnePixelIn)
{
    Window *window = makeWindow();
    const base::Rect bounds = window->bounds();
    const int y = wm::centerPixel(bounds).y();

    EXPECT_EQ(ResizeEdge::Right, edgeAt(base::PointF(bounds.right() - 1 + kResizeOutsideBoundsSize, y)));
    EXPECT_EQ(ResizeEdge::None, edgeAt(base::PointF(bounds.right() + kResizeOutsideBoundsSize, y)));
    EXPECT_EQ(ResizeEdge::Right, edgeAt(base::PointF(bounds.right() - 1, y)));
    EXPECT_EQ(ResizeEdge::None, edgeAt(base::PointF(bounds.right() - 2, y)));
    EXPECT_EQ(ResizeEdge::Left, edgeAt(base::PointF(bounds.left() - 1, y)));
    EXPECT_EQ(ResizeEdge::Top, edgeAt(base::PointF(wm::centerPixel(bounds).x(), bounds.top() - 1)));
    EXPECT_EQ(ResizeEdge::Bottom, edgeAt(base::PointF(wm::centerPixel(bounds).x(), bounds.bottom())));
    EXPECT_EQ(ResizeEdge::Left, edgeAt(base::PointF(bounds.left() - 20, y), /*touch=*/true));
}

TEST_F(ServerResizeTest, TheCornersFollowTheRoundedOutline)
{
    Window *window = makeWindow();
    const base::Rect bounds = window->bounds();

    EXPECT_EQ(ResizeEdge::TopLeft, edgeAt(base::PointF(bounds.topLeft() + base::Point(1, 1))));
    EXPECT_EQ(ResizeEdge::TopLeft, edgeAt(base::PointF(bounds.topLeft() - base::Point(3, 3))));
    EXPECT_EQ(ResizeEdge::BottomRight, edgeAt(base::PointF(bounds.bottomRight() + base::Point(2, 2))));
    EXPECT_EQ(ResizeEdge::TopRight,
              edgeAt(base::PointF(bounds.right() - kResizeAreaCornerSize, bounds.top() - 1)));
    EXPECT_EQ(ResizeEdge::None, edgeAt(base::PointF(wm::centerPixel(bounds))));
}

TEST_F(ServerResizeTest, AWindowThatDoesNotAskStillGetsTheRoundedCorners)
{
    Window *window = makeWindow(/*serverResize=*/false);
    const base::Rect bounds = window->bounds();

    EXPECT_EQ(ResizeEdge::TopLeft, edgeAt(base::PointF(bounds.topLeft() - base::Point(3, 3))));
    EXPECT_EQ(ResizeEdge::BottomRight, edgeAt(base::PointF(bounds.bottomRight() + base::Point(2, 2))));
    EXPECT_EQ(ResizeEdge::None, edgeAt(base::PointF(bounds.topLeft() + base::Point(8, 8))));
    EXPECT_EQ(ResizeEdge::None, edgeAt(base::PointF(bounds.right() + 2, wm::centerPixel(bounds).y())));
    EXPECT_EQ(ResizeEdge::None, edgeAt(base::PointF(wm::centerPixel(bounds).x(), bounds.top())));
}

TEST_F(ServerResizeTest, TheClientLosesThePointerOverAHandle)
{
    Window *window = makeWindow();

    RecordingPointerDelegate delegate;
    input::Pointer pointer(&delegate, &seat);

    input.warpPointer(base::PointF(wm::centerPixel(window->bounds())));
    input.onPointerMotion(at(1), base::PointF(0, 0));
    ASSERT_EQ(1u, delegate.enters.size());

    input.warpPointer(base::PointF(window->bounds().right() - 1, wm::centerPixel(window->bounds()).y()));
    input.onPointerMotion(at(2), base::PointF(0, 0));
    EXPECT_EQ(1u, delegate.leaves.size());

    input.onPointerButton(at(3), BTN_LEFT, true);
    EXPECT_EQ(0, delegate.buttons);
    EXPECT_EQ(ResizeEdge::Right, manager.eventHandler()->draggedEdge());
    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Revert);
}

TEST_F(ServerResizeTest, AFingerOnAHandleResizes)
{
    Window *window = makeWindow();
    const base::Rect bounds = window->bounds();
    const base::PointF left(bounds.left() - 20, wm::centerPixel(bounds).y());

    touchDown(1, 1, left);
    ASSERT_TRUE(manager.eventHandler()->isTouchDrag());
    EXPECT_EQ(ResizeEdge::Left, manager.eventHandler()->draggedEdge());
    touchMotion(2, 1, left - base::PointF(30, 0));
    EXPECT_EQ(bounds.adjusted(-30, 0, 0, 0), window->bounds());
    touchUp(3, 1);
    EXPECT_FALSE(manager.eventHandler()->isDragging());
}

TEST_F(ServerResizeTest, AWindowAboveCoversTheHandles)
{
    Window *lower = makeWindow();
    ShellSurface *upper = makeToplevel(base::Size(100, 100), /*serverSide=*/false);
    upper->window()->setBounds(base::Rect(lower->bounds().right() - 51, 300, 100, 100));
    manager.raise(upper->window());

    EXPECT_EQ(ResizeEdge::None, edgeAt(base::PointF(lower->bounds().right() + 2, 350)));
    EXPECT_EQ(ResizeEdge::Right, edgeAt(base::PointF(lower->bounds().right() + 2, 150)));
}

TEST_F(ServerResizeTest, AWindowAboveCoversTheHandlesOnlyWhereItTakesInput)
{
    Window *lower = makeWindow();
    ShellSurface *upper = makeToplevel(base::Size(600, 100), /*serverSide=*/false);
    upper->window()->setBounds(base::Rect(0, lower->bounds().bottom() - 20, 600, 100));
    upper->rootSurface()->setInputRegion(base::Region(base::Rect(250, 0, 100, 100)));
    upper->rootSurface()->commit();
    manager.raise(upper->window());

    const base::Rect bounds = lower->bounds();
    EXPECT_EQ(ResizeEdge::BottomLeft, edgeAt(base::PointF(bounds.left(), bounds.bottom() - 1)));
    EXPECT_EQ(ResizeEdge::BottomRight, edgeAt(base::PointF(bounds.right() - 1, bounds.bottom() - 1)));
    EXPECT_EQ(ResizeEdge::Bottom, edgeAt(base::PointF(200, bounds.bottom() + 2)));
    EXPECT_EQ(ResizeEdge::None, edgeAt(base::PointF(300, bounds.bottom() + 2)));
}

TEST_F(ServerResizeTest, AMaximizedWindowKeepsItsHandles)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeToplevel(base::Size(400, 300), /*serverSide=*/false, &recorder);
    shell->rootSurface()->setServerResize(true);
    Window *window = shell->window();
    window->maximize();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), window->bounds().size());
    shell->rootSurface()->commit();

    const base::Rect bounds = window->bounds();
    EXPECT_EQ(ResizeEdge::TopLeft, edgeAt(base::PointF(bounds.topLeft())));
    EXPECT_EQ(ResizeEdge::Top, edgeAt(base::PointF(wm::centerPixel(bounds).x(), bounds.top())));

    window->setFullscreen(true);
    EXPECT_EQ(ResizeEdge::None, edgeAt(base::PointF(window->bounds().topLeft())));
}

TEST_F(ServerResizeTest, AMaximizedWindowGetsHandlesWithoutAsking)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeToplevel(base::Size(400, 300), /*serverSide=*/false, &recorder);
    Window *window = shell->window();
    ASSERT_FALSE(shell->rootSurface()->serverResize());
    window->maximize();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), window->bounds().size());
    shell->rootSurface()->commit();

    const base::Rect bounds = window->bounds();
    EXPECT_EQ(ResizeEdge::BottomRight, edgeAt(base::PointF(bounds.right() - 1, bounds.bottom() - 1)));

    window->restore();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), window->bounds().size());
    shell->rootSurface()->commit();
    EXPECT_EQ(ResizeEdge::None,
              edgeAt(base::PointF(wm::centerPixel(window->bounds()).x(), window->bounds().top())));
}

TEST_F(DecorationTest, TappingTheCloseButtonAsksTheClientToClose)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeToplevel(base::Size(400, 300), true, &recorder);
    Window *window = shell->window();
    const base::Rect close = frameOf(window)->buttons()[0].geometry();

    touchDown(1, 1, onFrame(window, wm::centerPixel(close)));
    touchMotion(2, 1, onTitleBar(window));
    touchUp(3, 1);
    EXPECT_EQ(0, recorder->closes);
    EXPECT_FALSE(manager.eventHandler()->isDragging());

    touchDown(4, 1, onFrame(window, wm::centerPixel(close)));
    EXPECT_FALSE(frameOf(window)->isTrackingPress());
    EXPECT_EQ(0, recorder->closes);
    touchUp(5, 1);
    EXPECT_EQ(1, recorder->closes);
}

TEST_F(DecorationTest, DoubleTappingTheTitleBarTogglesMaximize)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    const base::PointF point = onTitleBar(window);

    touchDown(0, 1, point);
    touchUp(50, 1);
    touchDown(150, 1, point + base::PointF(12, 5));

    EXPECT_EQ(WindowStateType::Maximized, window->stateType());
    EXPECT_FALSE(manager.eventHandler()->isDragging());
    touchUp(200, 1);
}

TEST_F(DecorationTest, AClientMovesItsWindowWithTheFingerItWasTouched)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300), false);
    Window *window = shell->window();
    const base::Rect bounds = window->bounds();
    RecordingTouchDelegate delegate;
    input::Touch touch(&delegate, &seat);

    EXPECT_FALSE(shell->startMove(true));

    const base::PointF start = base::PointF(window->contentBounds().topLeft()) + base::PointF(100, 10);
    touchDown(1, 1, start);
    touchMotion(2, 1, start + base::PointF(2, 0));
    ASSERT_EQ((std::vector<std::string>{"down", "motion"}), delegate.calls);

    ASSERT_TRUE(shell->startMove(true));
    EXPECT_TRUE(manager.eventHandler()->isTouchDrag());
    EXPECT_EQ("cancel", delegate.calls.back());

    touchMotion(3, 1, start + base::PointF(52, 40));
    EXPECT_EQ(bounds.translated(50, 40), window->bounds());
    touchUp(4, 1);
    EXPECT_FALSE(manager.eventHandler()->isDragging());
    EXPECT_EQ((std::vector<std::string>{"down", "motion", "cancel"}), delegate.calls);
}

TEST_F(DecorationTest, TheDeviceCancellingItsPointsEndsATouchDrag)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    const base::Rect bounds = window->bounds();

    touchDown(1, 1, onTitleBar(window));
    touchMotion(2, 1, onTitleBar(window) + base::PointF(20, 20));
    input.onTouchCancel(at(3));
    EXPECT_FALSE(manager.eventHandler()->isDragging());
    EXPECT_EQ(bounds.translated(20, 20), window->bounds());
}

TEST_F(DecorationTest, PressingTheFrameActivatesTheWindow)
{
    ShellSurface *lower = makeToplevel(base::Size(400, 300));
    ShellSurface *upper = makeToplevel(base::Size(400, 300));
    upper->window()->setBounds(base::Rect(500, 400, 402, 332));
    ASSERT_TRUE(upper->window()->isActive());

    press(onTitleBar(lower->window()));
    EXPECT_TRUE(lower->window()->isActive());
    EXPECT_FALSE(upper->window()->isActive());
    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Revert);
}

TEST_F(DecorationTest, APopupIsPlacedAgainstTheClientAreaAndIsNeverDecorated)
{
    ShellSurface *parent = makeToplevel(base::Size(400, 300));
    Window *window = parent->window();

    ShellSurface *popup = makeShell();
    ASSERT_TRUE(popup->setPopup(parent, base::Rect(10, 20, 120, 90)));
    attach(popup->rootSurface(), base::Size(120, 90));
    popup->rootSurface()->commit();

    // Popup coordinates are relative to the parent's window geometry, which starts inside the frame.
    EXPECT_EQ(window->contentBounds().topLeft() + base::Point(10, 20), popup->absoluteOrigin());
    EXPECT_EQ(popup->absoluteOrigin(), popup->rootSurface()->node()->absolutePosition());
    ASSERT_NE(nullptr, popup->window());
    EXPECT_TRUE(popup->window()->isPopup());
    EXPECT_FALSE(popup->window()->isDecorated());
    EXPECT_EQ(nullptr, popup->window()->frame());
    EXPECT_EQ(window, popup->ownerWindow());
    EXPECT_EQ(nullptr, manager.frameAt(base::PointF(popup->absoluteOrigin() + base::Point(60, 45))));
}

TEST_F(DecorationTest, ATransientToplevelKeepsItsParentAndItsFrame)
{
    ShellSurface *parent = makeToplevel(base::Size(400, 300));
    ShellSurface *child = makeShell();
    child->setToplevel();
    child->setHasDecorationObject(true);
    ASSERT_TRUE(child->setTransientParent(parent));
    child->rootSurface()->commit();
    EXPECT_TRUE(child->acknowledgeConfigure(1));
    attach(child->rootSurface(), base::Size(200, 150));
    child->rootSurface()->commit();

    ASSERT_NE(nullptr, child->window());
    EXPECT_NE(nullptr, child->window()->frame());
    EXPECT_EQ(parent->window(), child->window()->transientParent());
    EXPECT_EQ(base::Size(200, 150), child->window()->contentBounds().size());
}

TEST_F(DecorationTest, TheFrameFollowsActivation)
{
    ShellSurface *first = makeToplevel(base::Size(400, 300));
    EXPECT_TRUE(frameOf(first->window())->isActive());

    ShellSurface *second = makeToplevel(base::Size(400, 300));
    EXPECT_FALSE(frameOf(first->window())->isActive());
    EXPECT_TRUE(frameOf(second->window())->isActive());

    manager.activation()->activate(first->window());
    EXPECT_TRUE(frameOf(first->window())->isActive());
    EXPECT_FALSE(frameOf(second->window())->isActive());
}

TEST_F(DecorationTest, TheFrameIsSceneContentOfItsOwn)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();

    scene::Node *windowNode = window->node();
    ASSERT_NE(nullptr, windowNode);
    EXPECT_EQ(window->bounds(), windowNode->geometry());
    ASSERT_EQ(2u, windowNode->children().size());
    EXPECT_EQ("shadow", windowNode->children()[0]->name());
    EXPECT_EQ("decoration", window->visualNode()->children()[0]->name());
    EXPECT_EQ(shell->rootSurface()->node(), window->visualNode()->children().back());

    renderer.calls.clear();
    scene.render(renderer);
    EXPECT_FALSE(renderer.calls.empty());
}

TEST_F(DecorationTest, OrdinaryClientCommitsDoNotInvalidateTheFrame)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeToplevel({400, 300}, true, &recorder);
    Window *window = shell->window();
    scene::Node *frameNode = window->visualNode()->children().front();
    ASSERT_EQ(frameNode->name(), "decoration");
    const auto revision = frameNode->revision();
    for (int i = 0; i < 120; ++i) {
        shell->rootSurface()->damage(base::Rect(1, 1, 1, 1));
        shell->rootSurface()->commit();
        compositor.updateTextures(renderer);
    }
    EXPECT_EQ(frameNode->revision(), revision);
    shell->setTitle("Changed title");
    EXPECT_GT(frameNode->revision(), revision);
    const auto titleRevision = frameNode->revision();
    window->setSurfaceOrigin(base::Point(7, 9));
    EXPECT_EQ(frameNode->geometry(), window->presentedBounds());
    EXPECT_GT(frameNode->revision(), titleRevision);
    const auto oldSize = frameNode->geometry().size();
    window->setBounds(base::Rect(window->bounds().topLeft(),
                                insets().outset(base::Size(440, 330))));
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    const auto beforeNewSize = frameNode->revision();
    attach(shell->rootSurface(), {440, 330});
    shell->rootSurface()->commit();
    compositor.updateTextures(renderer);
    EXPECT_EQ(frameNode->geometry(), window->presentedBounds());
    EXPECT_NE(frameNode->geometry().size(), oldSize);
    EXPECT_GT(frameNode->revision(), beforeNewSize);
}

TEST_F(DecorationTest, ArtworkAndStateChangesStillInvalidateTheFrame)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeToplevel({400, 300}, true, &recorder);
    Window *window = shell->window();
    scene::Node *frameNode = window->visualNode()->children().front();
    ASSERT_EQ(frameNode->name(), "decoration");
    auto *other = makeToplevel({300, 200})->window();
    ASSERT_TRUE(other->isActive());
    ASSERT_FALSE(window->isActive());
    auto revision = frameNode->revision();
    manager.activation()->activate(window);
    EXPECT_TRUE(frameOf(window)->isActive());
    EXPECT_GT(frameNode->revision(), revision);

    const auto frameGeometry = frameNode->geometry();
    revision = frameNode->revision();
    theme.setCaptionPointSize(28);
    EXPECT_EQ(frameNode->geometry(), frameGeometry);
    EXPECT_GT(frameNode->revision(), revision);

    revision = frameNode->revision();
    window->maximize();
    EXPECT_TRUE(frameOf(window)->isRestoreButton());
    EXPECT_GT(frameNode->revision(), revision);
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), window->contentBounds().size());
    shell->rootSurface()->commit();
    compositor.updateTextures(renderer);

    revision = frameNode->revision();
    ASSERT_TRUE(manager.eventHandler()->beginMove(window, base::PointF(500, 10)));
    manager.eventHandler()->onPointerMotion(base::PointF(500, 300));
    EXPECT_TRUE(window->isRestoringFromDrag());
    EXPECT_GT(frameNode->revision(), revision);
    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Revert);

    revision = frameNode->revision();
    window->restore();
    EXPECT_FALSE(frameOf(window)->isRestoreButton());
    EXPECT_GT(frameNode->revision(), revision);
    revision = frameNode->revision();
    window->setFullscreen(true);
    EXPECT_FALSE(frameNode->isVisible());
    EXPECT_GT(frameNode->revision(), revision);
    revision = frameNode->revision();
    window->setFullscreen(false);
    EXPECT_TRUE(frameNode->isVisible());
    EXPECT_GT(frameNode->revision(), revision);

    shell->setRequestedDecorationMode(ShellSurface::DecorationMode::ClientSide);
    EXPECT_EQ(window->frame(), nullptr);
    shell->setRequestedDecorationMode(ShellSurface::DecorationMode::ServerSide);
    ASSERT_NE(window->frame(), nullptr);
    frameNode = window->visualNode()->children().front();
    ASSERT_EQ(frameNode->name(), "decoration");
    EXPECT_TRUE(frameNode->isVisible());
    EXPECT_EQ(frameNode->geometry(), window->presentedBounds());
}

TEST_F(DecorationTest, CaptionButtonsAreDrawnOneTexelPerPixelOnTheirGeometry)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    decoration::Decoration *frame = frameOf(window);

    for (const double scale : {1.0, 1.5}) {
        renderer.setRasterScale(scale);
        renderer.calls.clear();
        scene.render(renderer);

        const int margin = int(ui::window_controls::kShadowMargin);
        const int side = base::roundToInt((theme.metrics().buttonSize + 2 * margin) * scale);
        std::vector<testsupport::FakeRenderer::Call> controls;
        for (const auto &call : renderer.calls) {
            if (call.kind == "texture" && call.texture && call.texture->size() == base::Size(side, side))
                controls.push_back(call);
        }

        ASSERT_EQ(frame->buttons().size(), controls.size()) << scale;
        for (size_t i = 0; i < controls.size(); ++i) {
            EXPECT_EQ(frame->buttons()[i]
                              .geometry()
                              .translated(window->bounds().topLeft())
                              .adjusted(-margin, -margin, margin, margin),
                      controls[i].rect);
            EXPECT_TRUE(controls[i].mapping.isIdentity());
        }
    }
}

TEST_F(DecorationTest, HoveringTheButtonRowRedrawsEveryButton)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    decoration::Decoration *frame = frameOf(window);
    const auto &buttons = frame->buttons();
    ASSERT_EQ(3u, buttons.size());

    const base::Point gap(buttons[0].geometry().right(), buttons[0].geometry().center().y());
    frame->onPointerMotion({}, onFrame(window, gap));
    EXPECT_TRUE(frame->isControlsHovered());
    for (const auto &button : buttons)
        EXPECT_FALSE(button.isHovered());

    frame->onPointerMotion({}, onTitleBar(window));
    EXPECT_FALSE(frame->isControlsHovered());
    frame->onPointerMotion({}, onFrame(window, wm::centerPixel(buttons[2].geometry())));
    EXPECT_TRUE(frame->isControlsHovered());
    frame->onPointerLeave();
    EXPECT_FALSE(frame->isControlsHovered());
}

TEST_F(DecorationTest, AMinimizedWindowHidesItsFrameWithIt)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    scene::Node *decorationNode = window->visualNode()->children()[0];

    ASSERT_TRUE(decorationNode->isEffectivelyVisible());
    window->minimize();
    EXPECT_FALSE(decorationNode->isEffectivelyVisible());
    window->restore();
    EXPECT_TRUE(decorationNode->isEffectivelyVisible());
}

TEST_F(DecorationTest, AFullscreenWindowDrawsNoFrame)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    scene::Node *decorationNode = window->visualNode()->children()[0];

    window->setFullscreen(true);
    EXPECT_FALSE(decorationNode->isEffectivelyVisible());
    EXPECT_EQ(FrameArea::None, frameOf(window)->areaAt(base::PointF(wm::centerPixel(window->bounds()))));

    window->setFullscreen(false);
    EXPECT_TRUE(decorationNode->isEffectivelyVisible());
}

TEST_F(DecorationTest, TheFrameGoesWithTheWindow)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    scene::Node *windowNode = window->node();
    compositor::Surface *surface = shell->rootSurface();

    surface->attach(nullptr, {});
    surface->commit();

    EXPECT_EQ(nullptr, shell->window());
    EXPECT_TRUE(manager.windows().empty());
    EXPECT_NE(nullptr, surface->node());
    EXPECT_NE(windowNode, surface->node()->parent());
    EXPECT_EQ(surfaceContainer, surface->node()->parent());
}

TEST_F(DecorationTest, ADecorationTornDownFromInsideItsOwnCallbackIsSurvivable)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();
    const base::Rect close = frameOf(window)->buttons()[0].geometry();

    shell->setCloseCallback([this, shell] {
        shell->rootSurface()->attach(nullptr, {});
        shell->rootSurface()->commit();
        makeToplevel(base::Size(200, 100));
    });

    press(onFrame(window, wm::centerPixel(close)));
    release(onFrame(window, wm::centerPixel(close)));

    EXPECT_EQ(nullptr, shell->window());
    EXPECT_EQ(1u, manager.windows().size());
}

TEST_F(DecorationTest, DestroyingTheShellSurfaceUnderAHoveredFrameIsSurvivable)
{
    ShellSurface *shell = makeToplevel(base::Size(400, 300));
    Window *window = shell->window();

    input.warpPointer(onTitleBar(window));
    input.onPointerMotion(at(1), base::PointF(0, 0));

    auto it = std::find_if(shells.begin(), shells.end(),
                           [shell](const std::unique_ptr<ShellSurface> &owned) {
                               return owned.get() == shell;
                           });
    shells.erase(it);

    EXPECT_TRUE(manager.windows().empty());
    input.onPointerMotion(at(2), base::PointF(5, 5));
}

} // namespace

TEST_F(DecorationTest, ShadowPolicyGeometryStackingAndLifetime)
{
    auto *shell = makeToplevel({500, 350});
    auto *window = shell->window();
    window->setBounds(base::Rect(base::Point(100, 150), insets().outset(base::Size(500, 350))));
    window->activate();
    const base::Rect content = window->contentBounds();
    const base::Rect inputBounds = frameOf(window)->inputBounds();
    const auto paint = [&] {
        renderer.calls.clear();
        scene.render(renderer);
    };
    const auto exteriorCount = [&] {
        int count = 0;
        for (const auto &call : renderer.calls) {
            if (call.kind == "texture" && !window->bounds().contains(call.rect))
                ++count;
        }
        return count;
    };
    paint();
    EXPECT_EQ(exteriorCount(), 8);
    const auto misses = renderer.textureCacheMisses();
    EXPECT_EQ(window->contentBounds(), content);
    EXPECT_EQ(frameOf(window)->inputBounds(), inputBounds);
    EXPECT_EQ(frameOf(window)->areaAt(window->bounds().topLeft() - base::Point(20, 20)),
              FrameArea::None);
    window->setBounds(window->bounds().translated(30, 20));
    paint();
    EXPECT_EQ(renderer.textureCacheMisses(), misses);
    window->maximize();
    paint();
    EXPECT_EQ(exteriorCount(), 0);
    window->restore();
    paint();
    EXPECT_EQ(exteriorCount(), 8);
    window->setFullscreen(true);
    paint();
    EXPECT_EQ(exteriorCount(), 0);
    window->setFullscreen(false);
    window->minimize();
    paint();
    EXPECT_EQ(exteriorCount(), 0);
    window->restore();
    paint();
    EXPECT_EQ(exteriorCount(), 8);

    const base::Rect beforeSwitch = window->contentBounds();
    for (int i = 0; i < 3; ++i) {
        window->setDecorated(false);
        paint();
        EXPECT_EQ(exteriorCount(), 8);
        EXPECT_EQ(window->contentBounds(), beforeSwitch);
        window->setDecorated(true);
        paint();
        EXPECT_EQ(exteriorCount(), 8);
        EXPECT_EQ(window->contentBounds(), beforeSwitch);
    }
    auto *transient = makeToplevel({300, 200})->window();
    ASSERT_TRUE(transient->setTransientParent(window));
    transient->activate();
    paint();
    EXPECT_FALSE(window->isActive());
    EXPECT_TRUE(transient->isActive());
    const auto &siblings = window->node()->parent()->children();
    EXPECT_LT(std::find(siblings.begin(), siblings.end(), window->node()),
              std::find(siblings.begin(), siblings.end(), transient->node()));
    EXPECT_EQ(window->node()->children().front()->name(), "shadow");
    EXPECT_EQ(window->visualNode()->children()[0]->name(), "decoration");
    EXPECT_EQ(transient->node()->children().front()->name(), "shadow");
    EXPECT_EQ(transient->visualNode()->children()[0]->name(), "decoration");
    EXPECT_GE(renderer.textureCacheMisses(), misses + 1);
    window->setCloseCallback([&] {
        shells.clear();
    });
    window->requestClose();
    EXPECT_TRUE(manager.windows().empty());
    paint();
    for (const auto &call : renderer.calls)
        EXPECT_NE(call.kind, "texture");
}

TEST_F(DecorationTest, ShadowCallbacksCanRetireOtherDecoratedWindows)
{
    struct RetireOther : WindowObserver {
        WindowManager *manager = nullptr;
        Window *victim = nullptr;
        bool onActivation = false;
        bool onState = false;
        int retirements = 0;

        void retire()
        {
            auto *removing = victim;
            victim = nullptr;
            if (removing) {
                ++retirements;
                manager->destroyWindow(removing);
            }
        }

        void onWindowActivationChanged(Window *, bool active) override
        {
            if (onActivation && active)
                retire();
        }

        void onWindowStateTypeChanged(Window *, WindowStateType) override
        {
            if (onState)
                retire();
        }

        void onWindowDestroying(Window *) override { retire(); }
    } observer;

    observer.manager = &manager;
    auto *window = makeToplevel({400, 300})->window();
    window->addObserver(&observer);
    observer.victim = makeToplevel({250, 180})->window();
    scene.render(renderer);
    observer.onActivation = true;
    window->activate();
    EXPECT_EQ(observer.retirements, 1);
    observer.onActivation = false;
    observer.victim = makeToplevel({260, 190})->window();
    observer.onState = true;
    window->maximize();
    EXPECT_EQ(observer.retirements, 2);
    window->restore();
    observer.victim = makeToplevel({270, 200})->window();
    scene.render(renderer);
    manager.destroyWindow(window);
    EXPECT_EQ(observer.retirements, 3);
    EXPECT_TRUE(manager.windows().empty());
    renderer.calls.clear();
    scene.render(renderer);
    for (const auto &call : renderer.calls)
        EXPECT_NE(call.kind, "texture");
}

TEST_F(DecorationTest, ShadowCoverageDoesNotStealUnderlyingInput)
{
    auto *lower = makeToplevel({600, 440})->window();
    lower->setBounds(base::Rect(base::Point(80, 80), insets().outset(base::Size(600, 440))));
    auto *upper = makeToplevel({300, 200})->window();
    upper->setBounds(base::Rect(base::Point(240, 180), insets().outset(base::Size(300, 200))));
    upper->activate();
    scene.render(renderer);
    const base::Point below(wm::centerPixel(upper->bounds()).x(), upper->bounds().bottom() + 10);
    EXPECT_EQ(manager.windowAt(below), lower);
    EXPECT_EQ(manager.frameAt(below), nullptr);
    upper->setBounds(base::Rect(base::Point(240, -145), upper->bounds().size()));
    scene.render(renderer);
    EXPECT_EQ(manager.frameAt({390, 100}), lower);
}

TEST_F(DecorationTest, ResizeCursorTracksEdgesAndDragOverrideEndsOnCancel)
{
    auto *shell = makeToplevel(base::Size(400, 300));
    auto *window = shell->window();
    const auto left = onFrame(window, {-2, 100});
    input.onPointerMotionAbsolute(at(1), left);
    EXPECT_EQ(seat.compositorCursorShape(), input::CursorShape::EwResize);
    input.onPointerMotionAbsolute(at(2), onFrame(window, {-2, -2}));
    EXPECT_EQ(seat.compositorCursorShape(), input::CursorShape::NwseResize);
    ASSERT_TRUE(manager.eventHandler()->beginResize(window, ResizeEdge::TopRight, left));
    EXPECT_EQ(seat.cursorOverride(), input::CursorShape::NeswResize);
    input.onPointerMotionAbsolute(at(3), {600, 500});
    EXPECT_EQ(seat.cursorOverride(), input::CursorShape::NeswResize);
    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Revert);
    EXPECT_FALSE(seat.cursorOverride());
    ASSERT_TRUE(manager.eventHandler()->beginMove(window, onTitleBar(window)));
    EXPECT_EQ(seat.cursorOverride(), input::CursorShape::Grabbing);
    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Success);
    EXPECT_FALSE(seat.cursorOverride());
}

TEST_F(DecorationTest, UnicodeCaptionFitsAndRefreshesAfterTitleAndWidthChanges)
{
    auto *shell = makeToplevel({500, 300});
    auto *window = shell->window();
    shell->setTitle("\u6587\u4ef6\u7ba1\u7406\u5668 — العربية — a long document title for elision");
    auto paintCaption = [&] {
        renderer.calls.clear();
        scene.render(renderer);
        const base::Rect area = static_cast<decoration::Decoration *>(frameOf(window))
                                        ->captionArea()
                                        .translated(window->bounds().topLeft());
        bool found = false;
        for (const auto &call : renderer.calls) {
            if (call.kind == "texture" && call.rect.width() > 40
                && call.rect.height() < theme.metrics().titleBarHeight
                && call.rect.top() >= area.top() && call.rect.top() < area.bottom() - 1) {
                EXPECT_TRUE(area.contains(call.rect));
                found = true;
            }
        }
        EXPECT_TRUE(found);
    };
    paintCaption();
    const auto textures = renderer.createdTextures;
    paintCaption();
    EXPECT_EQ(renderer.createdTextures, textures);
    shell->setTitle("\u53e6\u4e00\u4e2a\u6807\u9898 — another document");
    paintCaption();
    EXPECT_GT(renderer.createdTextures, textures);
    window->setBounds(base::Rect(window->bounds().topLeft(), base::Size(280, 330)));
    paintCaption();
}

TEST_F(DecorationTest, CaptionTexelsMatchPhysicalPixelsAndEachScaleKeepsItsOwn)
{
    auto *shell = makeToplevel({500, 300});
    auto *window = shell->window();
    shell->setTitle("Fractional caption");
    const auto caption = [&] {
        renderer.calls.clear();
        scene.render(renderer);
        const base::Rect area = static_cast<decoration::Decoration *>(frameOf(window))
                                        ->captionArea()
                                        .translated(window->bounds().topLeft());
        for (const auto &call : renderer.calls) {
            if (call.kind == "texture" && call.rect.width() > 40
                && call.rect.top() >= area.top() && call.rect.top() < area.bottom() - 1)
                return call;
        }
        ADD_FAILURE() << "no caption";
        return testsupport::FakeRenderer::Call {};
    };
    int textures = 0;
    for (const double scale : {1.25, 2.0, 1.25, 2.0}) {
        renderer.setRasterScale(scale);
        const auto call = caption();
        ASSERT_NE(call.texture, nullptr);
        EXPECT_EQ(call.texture->size(),
                  base::Size(base::roundToInt(call.rect.width() * scale),
                             base::roundToInt(call.rect.height() * scale)))
                << scale;
        EXPECT_TRUE(call.mapping.isIdentity());
        if (!textures)
            textures = renderer.createdTextures;
    }
    EXPECT_EQ(renderer.createdTextures,
              textures + 1 + int(frameOf(window)->buttons().size()));
}

TEST_F(DecorationTest, CaptionChangesDamageTheFrame)
{
    auto *shell = makeToplevel({500, 300});
    auto *window = shell->window();
    static_cast<scene::WindowAnimation *>(window->node())->finish();
    scene::DamageTracker tracker;
    tracker.update(*scene.root(), kOutput);
    ASSERT_TRUE(tracker.update(*scene.root(), kOutput).isEmpty());
    shell->setTitle("Updated caption");
    EXPECT_FALSE(tracker.update(*scene.root(), kOutput).isEmpty());
}
