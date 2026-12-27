// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>
#include <filesystem>
#include <linux/input-event-codes.h>
#include <wayland-server-core.h>

#include "base/file.h"
#include "base/geometry.h"
#include "base/json.h"
#include "base/strings.h"
#include "compositor/compositor.h"
#include "compositor/output.h"
#include "compositor/surface.h"
#include "core/main_loop.h"
#include "cursor/cursor.h"
#include "display/callback_native_display_delegate.h"
#include "display/display_configuration_controller.h"
#include "display/display_runtime.h"
#include "backend/session/session.h"
#include "core/idle_display_controller.h"
#include "wayland/idle_inhibition.h"
#include "display/display_topology_coordinator.h"
#include "fake_renderer.h"
#include "input/input_manager.h"
#include "input/pointer.h"
#include "input/pointer_delegate.h"
#include "input/seat.h"
#include "loop_test_util.h"
#include "scene/scene.h"
#include "scene/screen_transition_node.h"
#include "session/session_controller.h"
#include "shm_test_util.h"
#include "wayland/protocols/wl_output.h"
#include "wm/window.h"
#include "wm/window_manager.h"
#include "wm/window_resizer.h"

using namespace cutefish;

namespace {

template<typename... Args>
class Spy
{
public:
    explicit Spy(base::Signal<Args...> &signal)
        : m_subscription(signal.connect([this](Args... values) { calls.emplace_back(values...); }))
    {
    }

    bool wait(int milliseconds)
    {
        const size_t count = calls.size();
        return test::runUntil([&] { return calls.size() > count; },
                              std::chrono::milliseconds(milliseconds));
    }

    size_t size() const { return calls.size(); }
    bool isEmpty() const { return calls.empty(); }
    template<size_t I>
    const auto &first() const { return std::get<I>(calls.front()); }
    template<size_t I>
    const auto &last() const { return std::get<I>(calls.back()); }

    std::vector<std::tuple<std::decay_t<Args>...>> calls;

private:
    base::Subscription m_subscription;
};

class PointerRecorder : public input::PointerDelegate
{
public:
    compositor::Surface *target = nullptr;
    compositor::Surface *entered = nullptr;
    base::PointF local;
    std::vector<bool> buttons;

    void onPointerDestroying(input::Pointer *) override { }

    bool canAcceptPointerEventsForSurface(compositor::Surface *surface) const override
    {
        return surface == target;
    }

    void onPointerEnter(compositor::Surface *surface, const base::PointF &point,
                        input::ButtonFlags) override
    {
        entered = surface;
        local = point;
    }

    void onPointerLeave(compositor::Surface *) override { }

    void onPointerMotion(input::Timestamp, const base::PointF &point) override { local = point; }

    void onPointerButton(input::Timestamp, input::ButtonFlags, bool pressed) override
    {
        buttons.push_back(pressed);
    }

    void onPointerScroll(input::Timestamp, const base::PointF &, bool) override { }

    void onFingerScrollStop(input::Timestamp) override { }

    void onPointerFrame() override { }
};

class IdleTestSeat final : public backend::Session
{
public:
    std::string seatName() const override { return "seat0"; }
    bool isActive() const override { return active; }
    int openDevice(const std::string &, int *) override { return -1; }
    void closeDevice(int) override { }
    void switchSession(int) override { }
    bool active = true;
};

class DisplayRuntimeTest : public testing::Test
{
protected:
    scene::Scene scene;
    compositor::Compositor compositor {scene.root()};
    input::Seat seat {&compositor};
    input::InputManager input {&seat};
    wm::WindowManager wm {&compositor, &seat};
    cursor::Cursor cursor {seat, *scene.root()};
    display::DisplayManager manager;
    compositor::Output first;
    compositor::Output second;
    wl_display *server = wl_display_create();
    std::vector<wl_global *> globals {nullptr, nullptr};
    wl_global *primaryGlobal = nullptr;
    bool updating = false;
    bool failCommit = false;
    base::file::TemporaryDirectory directory {std::filesystem::temp_directory_path().string()};

    std::string filePath(const std::string &name) const { return directory.path() + '/' + name; }
    std::unique_ptr<display::DisplayRuntime> runtime;
    std::unique_ptr<display::CallbackNativeDisplayDelegate> delegate;
    std::unique_ptr<display::DisplayConfigurationController> controller;
    testsupport::FakeRenderer renderer;
    std::shared_ptr<compositor::ShmPool> pool = testsupport::makePool(1 << 20);
    std::vector<std::unique_ptr<compositor::Surface>> surfaces;

    void SetUp() override
    {
        first.name = "Virtual-1";
        second.name = "Virtual-2";
        first.model = first.name;
        second.model = second.name;
        first.physicalSizeMm = second.physicalSizeMm = {0, 0};
        first.pixelSize = second.pixelSize = {1920, 1080};
        first.refreshMilliHz = second.refreshMilliHz = 60000;
        second.position = {1920, 0};
        wm.setDisplayManager(&manager);
        display::DisplayRuntime::initialize(manager, nullptr, {&first, &second}, "runtime-test",
                                            compositor, input);
        ASSERT_TRUE(manager.applied());
        runtime = std::make_unique<display::DisplayRuntime>(
                manager, nullptr, std::vector<compositor::Output *> {&first, &second}, globals,
                primaryGlobal, server, compositor, input, wm, scene, cursor, nullptr, updating);
        delegate = std::make_unique<display::CallbackNativeDisplayDelegate>(
                *manager.hardware(),
                [this](const auto &request, auto mode) {
                    if (failCommit && mode == display::NativeDisplayDelegate::ConfigureMode::Commit)
                        return display::ConfigurationResult {
                                false,
                                false,
                                {display::DisplayErrorCode::CommitFailed,
                                 "Injected commit failure",
                                 {}},
                                std::nullopt};
                    return runtime->configure(request, mode);
                },
                [this](const auto &ids, auto state) {
                    return runtime->setPower(ids, state);
                });
        makeController(filePath("display.json"));
    }

    void makeController(const std::string &path)
    {
        controller = std::make_unique<display::DisplayConfigurationController>(
                &manager, delegate.get(), display::DisplayPreferences(path));
    }

    base::Subscription bindPowerLayoutAuthority()
    {
        return controller->powerAuthorityChanged.connect([this] {
            runtime->setPowerLayoutStable(controller->powerLayoutStable());
        });
    }

    bool replaceTestHardware(display::HardwareSnapshot hardware)
    {
        auto applied = *manager.applied();
        ++hardware.topologyGeneration;
        applied.topologyGeneration = hardware.topologyGeneration;
        applied.physicalDisplays = hardware.displays;
        if (!manager.installHardware(hardware) || !manager.installApplied(applied))
            return false;
        delegate->setSnapshot(hardware);
        return true;
    }

    void TearDown() override
    {
        controller.reset();
        delegate.reset();
        runtime.reset();
        seat.shutdown();
        for (auto *global : globals)
            wayland::removeOutputGlobal(global);
        wl_display_destroy(server);
    }

    display::DisplayConfiguration
    request(int modeIndex = 0, int numerator = 120,
            display::DisplayRotation rotation = display::DisplayRotation::Normal)
    {
        display::DisplayConfiguration result;
        result.base = {manager.hardware()->compositorInstanceId,
                       manager.hardware()->topologyGeneration, manager.applied()->revision};
        for (const auto &physical : manager.hardware()->displays)
            result.displays.push_back({physical.sessionId, true, physical.modes.at(modeIndex),
                                    *compositor::OutputScale::fromNumerator(numerator), rotation});
        result.primary = result.displays.front().display;
        result.placements = {
                {result.displays.back().display, result.primary, display::LayoutEdge::Left, -40}};
        return result;
    }

    display::ConfigurationResult apply(const display::DisplayConfiguration &request)
    {
        Spy completed(controller->operationFinished);
        const auto token = controller->apply(request, "internal", 0);
        EXPECT_TRUE(completed.isEmpty());
        if (!completed.wait(2000)) {
            ADD_FAILURE() << "No asynchronous operation completion";
            return {};
        }
        EXPECT_EQ(completed.size(), 1);
        EXPECT_EQ(completed.first<0>(), token);
        return completed.first<1>();
    }

    void expectPublished()
    {
        ASSERT_TRUE(manager.applied());
        const std::vector<compositor::Output *> models {&first, &second};
        std::vector<base::Rect> topology;
        for (size_t i = 0; i < models.size(); ++i) {
            const auto id = manager.hardware()->displays.at(i).sessionId;
            const auto *logical = manager.display(id);
            ASSERT_NE(logical, nullptr);
            EXPECT_EQ(models[i]->position, logical->bounds.topLeft());
            EXPECT_EQ(models[i]->logicalSize(), logical->bounds.size());
            const auto transform = manager.transformFor(id);
            ASSERT_TRUE(transform);
            EXPECT_EQ(transform->nativeSize(), models[i]->pixelSize);
            EXPECT_EQ(transform->logicalBounds(), logical->bounds);
            topology.push_back(logical->bounds);
            EXPECT_NE(globals[i], nullptr);
        }
        EXPECT_EQ(input.topology(), topology);
        EXPECT_EQ(wm.outputBounds(), manager.desktopBounds());
        EXPECT_EQ(scene.size(), manager.desktopBounds().size());
        EXPECT_FALSE(updating);
    }

    wm::Window *window(base::Rect bounds)
    {
        auto surface = compositor.createSurface();
        auto buffer = pool->createBuffer(bounds.size(), 0, bounds.width() * 4,
                                         render::PixelFormat::Bgrx8888, nullptr);
        surface->attach(buffer, {});
        surface->damage(base::Rect(base::Point(), bounds.size()));
        surface->commit();
        compositor.updateTextures(renderer);
        auto *window = wm.createWindow(surface.get(), {.requestedSize = bounds.size()});
        window->setBounds(bounds);
        surfaces.push_back(std::move(surface));
        return window;
    }
};

TEST_F(DisplayRuntimeTest, TransitionsCoverTheWholeDesktopAcrossLayoutChanges)
{
    const auto addTransition = [this] {
        return static_cast<scene::ScreenTransitionNode *>(
                scene.root()->addChild(std::make_unique<scene::ScreenTransitionNode>()));
    };
    auto *cover = addTransition();
    auto *rotation = addTransition();
    runtime->setStartupCover(cover, {});
    runtime->setScreenTransition(rotation, {});

    for (auto edge : {display::LayoutEdge::Left, display::LayoutEdge::Top,
                      display::LayoutEdge::Right}) {
        auto config = request();
        config.placements.front().edge = edge;
        config.placements.front().offset = 0;
        config.displays.back().scale = *compositor::OutputScale::fromNumerator(150);
        ASSERT_TRUE(apply(config).succeeded);
        const auto bounds = manager.desktopBounds();
        if (edge == display::LayoutEdge::Left)
            ASSERT_LT(bounds.x(), 0);
        if (edge == display::LayoutEdge::Top)
            ASSERT_LT(bounds.y(), 0);
        EXPECT_EQ(cover->absolutePaintBounds(), bounds);
        EXPECT_EQ(rotation->absolutePaintBounds(), bounds);
    }
}

TEST_F(DisplayRuntimeTest, ATransitionDoesNotRepaintTheOtherDisplay)
{
    int64_t now = 0;
    auto *transition = static_cast<scene::ScreenTransitionNode *>(
            scene.root()->addChild(std::make_unique<scene::ScreenTransitionNode>([&] {
                return now;
            })));
    runtime->setScreenTransition(transition, {});
    const uint8_t pixel[4] = {};

    for (auto *active : {&first, &second}) {
        auto *idle = active == &first ? &second : &first;
        scene::ScreenTransitionNode::Outputs outputs;
        outputs[active->name] = {renderer.createTexture({1, 1}, pixel, 4, render::PixelFormat::Bgrx8888),
                                 90};
        transition->start(std::move(outputs), {}, {}, 0);
        auto config = request();
        config.placements.front().offset = 0;
        config.displays.back().scale = *compositor::OutputScale::fromNumerator(150);
        ASSERT_TRUE(apply(config).succeeded);
        const auto context = [](const compositor::Output &output) {
            return render::OutputRenderContext {output.name,
                                                {output.position, output.logicalSize()},
                                                output.pixelSize, output.scale.value(), 0, 0, {}};
        };
        const auto rotating = context(*active);
        const auto stationary = context(*idle);
        renderer.setOutputContext(stationary);
        scene.render(renderer);
        renderer.setOutputContext(rotating);
        scene.render(renderer);
        now += 16;
        EXPECT_TRUE(scene.hasDamage(rotating));
        EXPECT_TRUE(scene.requiresFullRepaint(rotating.logicalViewport));
        EXPECT_FALSE(scene.hasDamage(stationary));
        EXPECT_FALSE(scene.requiresFullRepaint(stationary.logicalViewport));
    }
}

TEST_F(DisplayRuntimeTest, ConsecutiveChangesPublishBeforeObserversAndDeliverAbsoluteClicks)
{
    int notifications = 0;
    const auto published =
            manager.displaysChanged.connect([this, &notifications](uint64_t, uint64_t) {
        ++notifications;
        expectPublished();
    });
    int step = 0;
    for (auto rotation : {display::DisplayRotation::Normal, display::DisplayRotation::Rotate90,
                          display::DisplayRotation::Rotate180, display::DisplayRotation::Rotate270,
                          display::DisplayRotation::Normal}) {
        ASSERT_TRUE(apply(request(step % 3, step % 2 ? 180 : 120, rotation)).succeeded);
        expectPublished();
        const auto id = manager.hardware()->displays.back().sessionId;
        const auto *logical = manager.display(id);
        ASSERT_LT(logical->bounds.x(), 0);
        const base::Point centre = logical->bounds.center();
        const base::PointF target = centre;
        const base::Rect desktop = manager.desktopBounds();
        auto *client = window(base::Rect(centre - base::Point(10, 10), base::Size(20, 20)));
        PointerRecorder recorder;
        recorder.target = client->rootSurface();
        input::Pointer pointer(&recorder, &seat);
        input.onPointerMotionNormalized(input::Timestamp {},
                                        {(target.x() - desktop.x()) / desktop.width(),
                                         (target.y() - desktop.y()) / desktop.height()});
        EXPECT_TRUE(base::fuzzyCompare(input.pointerPosition(), target)) << input.pointerPosition();
        EXPECT_EQ(recorder.entered, recorder.target);
        EXPECT_TRUE(base::fuzzyCompare(recorder.local, base::PointF(10, 10))) << recorder.local;
        input.onPointerButton(input::Timestamp {}, BTN_LEFT, true);
        input.onPointerButton(input::Timestamp {}, BTN_LEFT, false);
        EXPECT_EQ(recorder.buttons, (std::vector<bool> {true, false}));
        const auto native = manager.transformFor(id)->globalToNative(target);
        EXPECT_EQ(manager.transformFor(id)->nativeToGlobal(native), target);
        EXPECT_EQ(manager.outputLocalToGlobal(
                          id, *manager.globalToOutputLocal(id, target)),
                  target);
        ++step;
    }
    EXPECT_EQ(notifications, 5);
    EXPECT_EQ(manager.hardware()->displays.front().currentMode->pixelSize, base::Size(1920, 1080));
}

TEST_F(DisplayRuntimeTest, PublicationReportsTheLargestScaleForXwayland)
{
    std::vector<double> reported;
    runtime->maximumScaleChanged = [&](double scale) {
        reported.push_back(scale);
    };
    auto mixed = request();
    ASSERT_GE(mixed.displays.size(), 2);
    mixed.displays.back().scale = *compositor::OutputScale::fromNumerator(150);
    ASSERT_TRUE(apply(mixed).succeeded);
    ASSERT_FALSE(reported.empty());
    EXPECT_DOUBLE_EQ(reported.back(), 1.25);
    ASSERT_TRUE(apply(request()).succeeded);
    EXPECT_DOUBLE_EQ(reported.back(), 1.0);
}

TEST_F(DisplayRuntimeTest, PublicationKeepsScanoutGeometryCoherentAcrossTopologyChanges)
{
    // Headless publication is the same model update used by the DRM binding;
    // hardware commits themselves are tested in drm_output_test.
    const auto eligible = [&](const compositor::Output &model) {
        return manager.allowsDirectScanout(display::DisplayId(model.displayId), model.pixelSize);
    };
    const auto exactModel = [&](const compositor::Output &model) {
        const auto mapping = manager.mappingFor(display::DisplayId(model.displayId));
        ASSERT_TRUE(mapping);
        EXPECT_EQ(mapping->logicalBounds, base::Rect(model.position, model.logicalSize()));
        EXPECT_EQ(mapping->nativeContent, model.nativeContentRect);
        EXPECT_DOUBLE_EQ(mapping->renderScale, model.renderScale);
        EXPECT_EQ(model.nativeContentRect, base::Rect(model.pixelSize));
    };

    ASSERT_TRUE(apply(request(0, 180)).succeeded); // 1920x1080 at 1.5x, exact on both.
    EXPECT_TRUE(eligible(first));
    EXPECT_TRUE(eligible(second));
    EXPECT_LT(second.position.x(), first.position.x());
    exactModel(first);
    exactModel(second);

    auto mirror = request(0, 180);
    mirror.placements.clear();
    mirror.mirrorGroups = {{mirror.primary, mirror.displays.back().display}};
    ASSERT_TRUE(apply(mirror).succeeded);
    EXPECT_FALSE(eligible(first));
    EXPECT_FALSE(eligible(second));

    auto mixed = request();
    mixed.displays.back().rotation = display::DisplayRotation::Rotate180;
    ASSERT_TRUE(apply(mixed).succeeded);
    EXPECT_TRUE(eligible(first));
    EXPECT_FALSE(eligible(second));
    exactModel(first);
    ASSERT_TRUE(apply(request()).succeeded);
    EXPECT_TRUE(eligible(first));
    EXPECT_TRUE(eligible(second));
    exactModel(first);
    exactModel(second);
}

TEST_F(DisplayRuntimeTest, FirstMinimizeResolvesDockAfterDisplayPublication)
{
    auto *client = window({100, 100, 300, 200});
    auto *dock = window({400, 900, 300, 80});
    const base::Rect icon(30, 10, 48, 48);
    client->setMinimizedGeometry(dock, icon);
    ASSERT_TRUE(apply(request(2, 180, display::DisplayRotation::Rotate90)).succeeded);
    const base::Rect bounds = manager.applied()->logicalDisplays.back().bounds;
    dock->setBounds(base::Rect(bounds.bottomLeft() - base::Point(0, 80), base::Size(300, 80)));
    client->minimize();
    EXPECT_EQ(client->minimizedGeometry(), icon.translated(dock->contentBounds().topLeft()));
    client->restore();
    wm.destroyWindow(dock);
    EXPECT_TRUE(client->minimizedGeometry().isEmpty());
}

TEST_F(DisplayRuntimeTest, CommitFailurePreservesPublishedRevisionAndPreferences)
{
    ASSERT_TRUE(apply(request(1)).succeeded);
    const auto before = *manager.applied();
    const std::string savedPath = filePath("display.json");
    const auto bytes = base::file::read(savedPath);
    ASSERT_TRUE(bytes);
    failCommit = true;
    const auto result = apply(request(2, 180));
    EXPECT_FALSE(result.succeeded);
    EXPECT_EQ(result.error.code, display::DisplayErrorCode::CommitFailed);
    EXPECT_EQ(manager.applied()->revision, before.revision);
    expectPublished();
    EXPECT_EQ(base::file::read(savedPath), bytes);
}

TEST_F(DisplayRuntimeTest, PersistenceFailureCompletesOnlyAfterRuntimeRollback)
{
    const auto before = *manager.applied();
    const std::string blockerPath = filePath("blocker");
    ASSERT_TRUE(base::file::writeAtomically(blockerPath, ""));
    makeController(blockerPath + "/display.json");
    const auto result = apply(request(2, 180));
    EXPECT_FALSE(result.succeeded);
    EXPECT_EQ(manager.applied()->revision, before.revision + 2);
    EXPECT_EQ(manager.applied()->physicalDisplays.front().currentMode->pixelSize,
              before.physicalDisplays.front().currentMode->pixelSize);
    EXPECT_EQ(manager.desktopBounds(), base::Rect(0, 0, 3840, 1080));
    expectPublished();
}

TEST_F(DisplayRuntimeTest, TemporaryPowerPreservesDisabledOutputsAndSavedModeIntent)
{
    auto candidate = request(1);
    candidate.displays.back().enabled = false;
    candidate.placements.clear();
    ASSERT_TRUE(apply(candidate).succeeded);
    const auto power = [this](display::NativeDisplayDelegate::PowerState state) {
        const auto revision = manager.applied()->revision;
        Spy completed(controller->operationFinished);
        controller->setPower({}, state);
        EXPECT_TRUE(completed.isEmpty());
        ASSERT_TRUE(completed.wait(2000));
        ASSERT_TRUE(completed.first<1>().succeeded);
        EXPECT_EQ(manager.applied()->revision, revision);
        EXPECT_EQ(manager.applied()->logicalDisplays.size(), 1);
        EXPECT_EQ(globals.back(), nullptr);
    };
    power(display::NativeDisplayDelegate::PowerState::Off);
    candidate = request(2, 180);
    candidate.displays.back().enabled = false;
    candidate.placements.clear();
    ASSERT_TRUE(apply(candidate).succeeded);
    power(display::NativeDisplayDelegate::PowerState::On);
    display::DisplayPreferences preferences(filePath("display.json"));
    const auto saved = preferences.restore(*manager.hardware(), manager.applied()->revision);
    ASSERT_TRUE(saved);
    EXPECT_FALSE(saved->displays.back().enabled);
    EXPECT_EQ(saved->displays.front().mode.pixelSize, base::Size(1280, 720));
    EXPECT_EQ(first.pixelSize, base::Size(1280, 720));
    EXPECT_FALSE(manager.applied()->physicalDisplays.back().currentMode);
}

TEST_F(DisplayRuntimeTest, LastDisplayPowerOffRequestsLockBeforePowerChange)
{
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    int requests = 0;
    runtime->lockRequested = [&] {
        ++requests;
        EXPECT_FALSE(runtime->isPoweredOff(secondId));
        runtime->setSecureScanout(true);
    };
    ASSERT_TRUE(runtime->setPower({firstId}, display::NativeDisplayDelegate::PowerState::Off)
                        .succeeded);
    EXPECT_EQ(requests, 0);
    ASSERT_TRUE(runtime->setPower({secondId}, display::NativeDisplayDelegate::PowerState::Off)
                        .succeeded);
    EXPECT_EQ(requests, 1);
    EXPECT_TRUE(runtime->isSecureScanout());
    ASSERT_TRUE(runtime->setPower({}, display::NativeDisplayDelegate::PowerState::On).succeeded);
    EXPECT_EQ(requests, 1);
    EXPECT_TRUE(runtime->isSecureScanout());
    ASSERT_TRUE(runtime->setPower({}, display::NativeDisplayDelegate::PowerState::Off).succeeded);
    EXPECT_EQ(requests, 2);
    input.onPointerMotion({}, base::PointF(1, 0));
    EXPECT_FALSE(runtime->isPoweredOff(firstId));
    EXPECT_FALSE(runtime->isPoweredOff(secondId));
    EXPECT_TRUE(runtime->isSecureScanout());
    EXPECT_EQ(requests, 2);
}

TEST_F(DisplayRuntimeTest, GlobalPowerOffWakesOnPhysicalInputWithoutChangingLayout)
{
    const auto revision = manager.applied()->revision;
    const auto bounds = manager.desktopBounds();
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    ASSERT_TRUE(runtime->setPower({}, display::NativeDisplayDelegate::PowerState::Off).succeeded);
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_TRUE(runtime->isPoweredOff(secondId));
    input.warpPointer(base::PointF(20, 20));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    input.onPointerMotion(input::Timestamp {}, base::PointF(1, 0));
    EXPECT_FALSE(runtime->isPoweredOff(firstId));
    EXPECT_FALSE(runtime->isPoweredOff(secondId));
    EXPECT_EQ(manager.applied()->revision, revision);
    EXPECT_EQ(manager.desktopBounds(), bounds);
    ASSERT_TRUE(runtime->setPower({}, display::NativeDisplayDelegate::PowerState::Off).succeeded);
    input.onKey(input::Timestamp {}, 30, true);
    EXPECT_FALSE(runtime->isPoweredOff(firstId));
}

TEST_F(DisplayRuntimeTest, WakeDoesNotUndoAnExplicitlyPoweredOffLidDisplay)
{
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    ASSERT_TRUE(runtime->setPower({firstId}, display::NativeDisplayDelegate::PowerState::Off)
                        .succeeded);
    ASSERT_TRUE(runtime->setPower({}, display::NativeDisplayDelegate::PowerState::Off).succeeded);
    input.onPointerMotion(input::Timestamp {}, base::PointF(1, 0));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_FALSE(runtime->isPoweredOff(secondId));
}

TEST_F(DisplayRuntimeTest, InternalIdlePowerOwnsOnlyPreviouslyOnActiveDestinations)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using Origin = display::DisplayRuntime::PowerOrigin;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    ASSERT_TRUE(runtime->setPower({firstId}, State::Off).succeeded);
    EXPECT_EQ(runtime->poweredOnDestinations(), std::vector<display::DisplayId> {secondId});
    EXPECT_FALSE(runtime->setPower({}, State::Off, Origin::Idle).succeeded);
    EXPECT_FALSE(runtime->setPower({firstId}, State::Off, Origin::Idle).succeeded);
    ASSERT_TRUE(runtime->setPower({secondId}, State::Off, Origin::Idle).succeeded);
    EXPECT_EQ(runtime->autoWakeDestinations(), std::vector<display::DisplayId> {secondId});
    input.onPointerMotion(input::Timestamp {}, base::PointF(1, 0));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_FALSE(runtime->isPoweredOff(secondId));
}

TEST_F(DisplayRuntimeTest, ExplicitSuspendOfAnAlreadyIdleOffDisplayRemovesItsWakeOwnership)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using Origin = display::DisplayRuntime::PowerOrigin;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    ASSERT_TRUE(runtime->setPower(runtime->poweredOnDestinations(), State::Off, Origin::Idle).succeeded);
    ASSERT_TRUE(runtime->setPower({firstId}, State::Suspend).succeeded);
    EXPECT_EQ(runtime->autoWakeDestinations(), std::vector<display::DisplayId> {secondId});
    input.onPointerMotion(input::Timestamp {}, base::PointF(1, 0));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_FALSE(runtime->isPoweredOff(secondId));
}

TEST_F(DisplayRuntimeTest, DisabledDestinationLosesAutoWakeButNotExplicitPowerOff)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using Origin = display::DisplayRuntime::PowerOrigin;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    ASSERT_TRUE(runtime->setPower({firstId}, State::Off).succeeded);
    ASSERT_TRUE(runtime->setPower({secondId}, State::Off, Origin::Idle).succeeded);
    auto disabled = request();
    disabled.displays.back().enabled = false;
    disabled.placements.clear();
    ASSERT_TRUE(apply(disabled).succeeded);
    EXPECT_TRUE(runtime->autoWakeDestinations().empty());
    EXPECT_FALSE(runtime->isPoweredOff(secondId));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    ASSERT_TRUE(apply(request()).succeeded);
    EXPECT_FALSE(runtime->isPoweredOff(secondId));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
}

TEST_F(DisplayRuntimeTest, UnpublishedAndEmptyRecoveryBaselinePreserveIdleOwnership)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using Origin = display::DisplayRuntime::PowerOrigin;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    auto republished = *manager.applied();
    auto hardware = *manager.hardware();
    ASSERT_TRUE(runtime->setPower({firstId}, State::Off).succeeded);
    ASSERT_TRUE(runtime->setPower({secondId}, State::Off, Origin::Idle).succeeded);

    const auto authority = bindPowerLayoutAuthority();
    controller->setTopologyPending(true);
    manager.clearApplied(hardware.topologyGeneration);
    EXPECT_FALSE(runtime->hasAuthoritativePowerLayout());
    EXPECT_TRUE(runtime->hasAutoWakeDestinations());
    EXPECT_TRUE(runtime->autoWakeDestinations().empty());
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_TRUE(runtime->isPoweredOff(secondId));

    ++hardware.topologyGeneration;
    ASSERT_TRUE(manager.installHardware(hardware));
    display::AppliedConfiguration empty;
    empty.compositorInstanceId = hardware.compositorInstanceId;
    empty.topologyGeneration = hardware.topologyGeneration;
    empty.revision = ++republished.revision;
    empty.physicalDisplays = hardware.displays;
    for (auto &physical : empty.physicalDisplays)
        physical.currentMode.reset();
    ASSERT_TRUE(manager.installApplied(empty));
    EXPECT_FALSE(runtime->hasAuthoritativePowerLayout());
    EXPECT_TRUE(runtime->hasAutoWakeDestinations());
    EXPECT_TRUE(runtime->isPoweredOff(secondId));

    republished.topologyGeneration = hardware.topologyGeneration;
    ++republished.revision;
    ASSERT_TRUE(manager.installApplied(republished));
    EXPECT_FALSE(runtime->hasAuthoritativePowerLayout());
    EXPECT_TRUE(runtime->hasAutoWakeDestinations());
    controller->finishTopologyReconciliation(true);
    EXPECT_TRUE(runtime->hasAuthoritativePowerLayout());
    EXPECT_EQ(runtime->autoWakeDestinations(), std::vector<display::DisplayId> {secondId});
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_TRUE(runtime->isPoweredOff(secondId));
}

TEST_F(DisplayRuntimeTest, ConfirmedOutputRemovalPrunesAutoButPreservesManualPower)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using Origin = display::DisplayRuntime::PowerOrigin;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    auto hardware = *manager.hardware();
    auto republished = *manager.applied();
    ASSERT_TRUE(runtime->setPower({firstId}, State::Off).succeeded);
    ASSERT_TRUE(runtime->setPower({secondId}, State::Off, Origin::Idle).succeeded);
    ++hardware.topologyGeneration;
    std::erase_if(hardware.displays, [&](const auto &physical) { return physical.sessionId == secondId; });
    ASSERT_TRUE(manager.installHardware(hardware));
    // Publication absence alone did not prove a logical disable.
    EXPECT_TRUE(runtime->hasAutoWakeDestinations());
    republished.topologyGeneration = hardware.topologyGeneration;
    ++republished.revision;
    republished.physicalDisplays = hardware.displays;
    std::erase_if(republished.logicalDisplays, [&](const auto &logical) {
        return logical.hasDestination(secondId);
    });
    republished.placements.clear();
    ASSERT_TRUE(manager.installApplied(republished));
    EXPECT_FALSE(runtime->hasAutoWakeDestinations());
    EXPECT_FALSE(runtime->isPoweredOff(secondId));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
}

TEST_F(DisplayRuntimeTest, ProvisionalLogicalDisablePrunesIdleOwnershipOnlyOnReconcileSuccess)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using Origin = display::DisplayRuntime::PowerOrigin;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    auto provisional = *manager.applied();
    ASSERT_TRUE(runtime->setPower({firstId}, State::Off).succeeded);
    ASSERT_TRUE(runtime->setPower({secondId}, State::Off, Origin::Idle).succeeded);
    const auto authority = bindPowerLayoutAuthority();
    controller->setTopologyPending(true);
    ++provisional.revision;
    for (auto &physical : provisional.physicalDisplays)
        if (physical.sessionId == secondId)
            physical.currentMode.reset();
    std::erase_if(provisional.logicalDisplays, [&](const auto &logical) {
        return logical.hasDestination(secondId);
    });
    provisional.placements.clear();
    ASSERT_TRUE(manager.installApplied(provisional));
    EXPECT_TRUE(runtime->hasAutoWakeDestinations());
    EXPECT_TRUE(runtime->isPoweredOff(secondId));
    controller->finishTopologyReconciliation(false);
    EXPECT_FALSE(runtime->hasAuthoritativePowerLayout());
    EXPECT_TRUE(runtime->hasAutoWakeDestinations());
    EXPECT_TRUE(runtime->isPoweredOff(secondId));

    controller->setTopologyPending(true);
    ++provisional.revision;
    ASSERT_TRUE(manager.installApplied(provisional));
    controller->finishTopologyReconciliation(true);
    EXPECT_TRUE(runtime->hasAuthoritativePowerLayout());
    EXPECT_FALSE(runtime->hasAutoWakeDestinations());
    EXPECT_FALSE(runtime->isPoweredOff(secondId));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
}

TEST_F(DisplayRuntimeTest, GuardedInternalPowerDoesNotReenterWhenLastOutputLocks)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using Origin = display::DisplayRuntime::PowerOrigin;
    int locks = 0, nested = 0;
    runtime->lockRequested = [&] {
        ++locks;
        EXPECT_FALSE(controller->tryInternalPower([&] {
            ++nested;
            return display::ConfigurationResult {true, false, {}, manager.applied()};
        }));
    };
    const auto result = controller->tryInternalPower([&] {
        return runtime->setPower(runtime->poweredOnDestinations(), State::Off, Origin::Idle);
    });
    ASSERT_TRUE(result);
    EXPECT_TRUE(result->succeeded);
    EXPECT_EQ(locks, 1);
    EXPECT_EQ(nested, 0);
}

TEST_F(DisplayRuntimeTest, BusyAutoWakeRetriesAfterAvailabilityWithoutAnotherInput)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using Origin = display::DisplayRuntime::PowerOrigin;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    ASSERT_TRUE(runtime->setPower({firstId}, State::Off).succeeded);
    ASSERT_TRUE(runtime->setPower({secondId}, State::Off, Origin::Idle).succeeded);
    IdleTestSeat fakeSeat;
    session::SecureContainer secure(scene.root()->addChild(std::make_unique<scene::Node>()));
    session::SessionController session(&secure);
    wayland::IdleInhibition inhibition;
    core::IdleDisplayController idle(*runtime, *controller, manager, fakeSeat, session, inhibition,
                                    std::chrono::hours(1));
    Spy previewOperation(controller->operationFinished);
    controller->apply(request(), "idle-preview", 5000);
    ASSERT_TRUE(previewOperation.wait(2000));
    ASSERT_TRUE(previewOperation.first<1>().succeeded);
    const auto token = controller->previewToken();
    ASSERT_FALSE(token.empty());
    input.onPointerMotion(input::Timestamp {}, base::PointF(1, 0));
    test::runFor(std::chrono::milliseconds(30));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_TRUE(runtime->isPoweredOff(secondId));
    // No more input: the controller availability signal is enough.
    controller->confirm(token, "idle-preview");
    ASSERT_TRUE(test::runUntil([&] { return !runtime->isPoweredOff(secondId); },
                               std::chrono::milliseconds(1000)));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_TRUE(runtime->autoWakeDestinations().empty());
}

TEST_F(DisplayRuntimeTest, InputDuringUnpublishedRecoveryWakesOnlyOwnedOutputAfterRealPublication)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using Origin = display::DisplayRuntime::PowerOrigin;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    auto republished = *manager.applied();
    auto hardware = *manager.hardware();
    ASSERT_TRUE(runtime->setPower({firstId}, State::Off).succeeded);
    ASSERT_TRUE(runtime->setPower({secondId}, State::Off, Origin::Idle).succeeded);
    const auto authority = bindPowerLayoutAuthority();
    IdleTestSeat fakeSeat;
    session::SecureContainer secure(scene.root()->addChild(std::make_unique<scene::Node>()));
    session::SessionController session(&secure);
    wayland::IdleInhibition inhibition;
    core::IdleDisplayController idle(*runtime, *controller, manager, fakeSeat, session, inhibition,
                                    std::chrono::hours(1));
    controller->setTopologyPending(true);
    manager.clearApplied(hardware.topologyGeneration);
    input.onPointerMotion(input::Timestamp {}, base::PointF(1, 0));
    test::runFor(std::chrono::milliseconds(30));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_TRUE(runtime->isPoweredOff(secondId));
    EXPECT_TRUE(runtime->hasAutoWakeDestinations());

    ++hardware.topologyGeneration;
    ASSERT_TRUE(manager.installHardware(hardware));
    display::AppliedConfiguration empty;
    empty.compositorInstanceId = hardware.compositorInstanceId;
    empty.topologyGeneration = hardware.topologyGeneration;
    empty.revision = ++republished.revision;
    empty.physicalDisplays = hardware.displays;
    for (auto &physical : empty.physicalDisplays)
        physical.currentMode.reset();
    ASSERT_TRUE(manager.installApplied(empty));
    // Failed reconciliation leaves a placeholder with no authority. A guard
    // availability signal does not consume the pending wake or run native ops.
    controller->finishTopologyReconciliation(false);
    int probed = 0;
    EXPECT_FALSE(controller->tryInternalPower([&] {
        ++probed;
        return display::ConfigurationResult {true, false, {}, manager.applied()};
    }));
    EXPECT_EQ(probed, 0);
    test::runFor(std::chrono::milliseconds(30));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_TRUE(runtime->isPoweredOff(secondId));
    EXPECT_TRUE(runtime->hasAutoWakeDestinations());

    controller->setTopologyPending(true);
    republished.topologyGeneration = hardware.topologyGeneration;
    ++republished.revision;
    ASSERT_TRUE(manager.installApplied(republished));
    EXPECT_FALSE(runtime->hasAuthoritativePowerLayout());
    test::runFor(std::chrono::milliseconds(30));
    EXPECT_TRUE(runtime->isPoweredOff(secondId)); // Still guarded.
    controller->finishTopologyReconciliation(false); // Candidate publication then failure.
    EXPECT_FALSE(runtime->hasAuthoritativePowerLayout());
    test::runFor(std::chrono::milliseconds(30));
    EXPECT_TRUE(runtime->isPoweredOff(secondId));
    EXPECT_TRUE(runtime->hasAutoWakeDestinations());
    EXPECT_FALSE(controller->tryInternalPower([&] {
        ++probed;
        return display::ConfigurationResult {true, false, {}, manager.applied()};
    }));
    EXPECT_EQ(probed, 0);
    controller->setTopologyPending(true);
    ++republished.revision;
    ASSERT_TRUE(manager.installApplied(republished));
    controller->finishTopologyReconciliation(true);
    // One input received during the gap suffices, with no second input.
    ASSERT_TRUE(test::runUntil([&] { return !runtime->isPoweredOff(secondId); },
                               std::chrono::milliseconds(1000)));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_FALSE(runtime->hasAutoWakeDestinations());
}

TEST_F(DisplayRuntimeTest, FailedRealTopologyAttemptKeepsWakeIntentUntilNextSuccessfulAttempt)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using Origin = display::DisplayRuntime::PowerOrigin;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    ASSERT_TRUE(runtime->setPower({firstId}, State::Off).succeeded);
    ASSERT_TRUE(runtime->setPower({secondId}, State::Off, Origin::Idle).succeeded);
    const auto authority = bindPowerLayoutAuthority();
    IdleTestSeat fakeSeat;
    session::SecureContainer secure(scene.root()->addChild(std::make_unique<scene::Node>()));
    session::SessionController session(&secure);
    wayland::IdleInhibition inhibition;
    core::IdleDisplayController idle(*runtime, *controller, manager, fakeSeat, session, inhibition,
                                    std::chrono::hours(1));
    display::DisplayTopologyCoordinator topology(
            &manager, delegate.get(), controller.get(),
            [&] {
                auto hardware = *manager.hardware();
                ++hardware.topologyGeneration;
                return std::optional(hardware);
            }, display::DisplayPreferences(filePath("display.json")));
    Spy reconciled(topology.reconciled);
    failCommit = true;
    topology.invalidate();
    EXPECT_FALSE(controller->powerTopologyStable());
    input.onPointerMotion(input::Timestamp {}, base::PointF(1, 0));
    ASSERT_TRUE(reconciled.wait(2000));
    EXPECT_FALSE(reconciled.first<0>());
    EXPECT_FALSE(controller->powerTopologyStable());
    EXPECT_FALSE(runtime->hasAuthoritativePowerLayout());
    EXPECT_TRUE(runtime->hasAutoWakeDestinations());
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_TRUE(runtime->isPoweredOff(secondId));

    failCommit = false;
    topology.invalidate();
    ASSERT_TRUE(test::runUntil([&] { return reconciled.size() == 2; },
                              std::chrono::milliseconds(2000)));
    EXPECT_TRUE(reconciled.last<0>());
    EXPECT_TRUE(controller->powerTopologyStable());
    ASSERT_TRUE(test::runUntil([&] { return !runtime->isPoweredOff(secondId); },
                              std::chrono::milliseconds(1000)));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_FALSE(runtime->hasAutoWakeDestinations());
}

TEST_F(DisplayRuntimeTest, PreviewDisableRevertAndTimeoutKeepOneInputWakeForOwnedHead)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using Origin = display::DisplayRuntime::PowerOrigin;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    ASSERT_TRUE(runtime->setPower({firstId}, State::Off).succeeded);
    const auto authority = bindPowerLayoutAuthority();
    IdleTestSeat fakeSeat;
    session::SecureContainer secure(scene.root()->addChild(std::make_unique<scene::Node>()));
    session::SessionController session(&secure);
    wayland::IdleInhibition inhibition;
    core::IdleDisplayController idle(*runtime, *controller, manager, fakeSeat, session, inhibition,
                                    std::chrono::hours(1));
    for (bool timeout : {false, true}) {
        SCOPED_TRACE(timeout);
        ASSERT_TRUE(runtime->setPower({secondId}, State::Off, Origin::Idle).succeeded);
        auto candidate = request();
        candidate.displays.back().enabled = false;
        candidate.placements.clear();
        Spy completed(controller->operationFinished);
        controller->apply(candidate, "idle-preview", timeout ? 250 : 5000);
        ASSERT_TRUE(completed.wait(2000));
        ASSERT_TRUE(completed.first<1>().succeeded);
        ASSERT_FALSE(controller->previewToken().empty());
        EXPECT_FALSE(controller->powerLayoutStable());
        EXPECT_FALSE(runtime->hasAuthoritativePowerLayout());
        EXPECT_EQ(manager.display(secondId), nullptr);
        EXPECT_TRUE(runtime->hasAutoWakeDestinations());
        EXPECT_TRUE(runtime->isPoweredOff(secondId));
        input.onPointerMotion(input::Timestamp {}, base::PointF(1, 0));
        if (!timeout) {
            test::runFor(std::chrono::milliseconds(30));
            EXPECT_TRUE(runtime->hasAutoWakeDestinations());
            EXPECT_TRUE(runtime->isPoweredOff(secondId));
            controller->revert(controller->previewToken(), "idle-preview");
        }
        ASSERT_TRUE(test::runUntil([&] { return completed.size() == 2; },
                                   std::chrono::milliseconds(2000)));
        ASSERT_TRUE(completed.last<1>().succeeded);
        EXPECT_TRUE(controller->previewToken().empty());
        EXPECT_TRUE(controller->powerLayoutStable());
        ASSERT_NE(manager.display(secondId), nullptr);
        ASSERT_TRUE(test::runUntil([&] { return !runtime->isPoweredOff(secondId); },
                                   std::chrono::milliseconds(1000)));
        EXPECT_TRUE(runtime->isPoweredOff(firstId));
        EXPECT_FALSE(runtime->hasAutoWakeDestinations());
    }
}

TEST_F(DisplayRuntimeTest, PreviewConfirmDisablePrunesIdleOwnerOnlyAfterPersistence)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using Origin = display::DisplayRuntime::PowerOrigin;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    ASSERT_TRUE(runtime->setPower({firstId}, State::Off).succeeded);
    ASSERT_TRUE(runtime->setPower({secondId}, State::Off, Origin::Idle).succeeded);
    const auto authority = bindPowerLayoutAuthority();
    IdleTestSeat fakeSeat;
    session::SecureContainer secure(scene.root()->addChild(std::make_unique<scene::Node>()));
    session::SessionController session(&secure);
    wayland::IdleInhibition inhibition;
    core::IdleDisplayController idle(*runtime, *controller, manager, fakeSeat, session, inhibition,
                                    std::chrono::hours(1));
    auto candidate = request();
    candidate.displays.back().enabled = false;
    candidate.placements.clear();
    Spy completed(controller->operationFinished);
    controller->apply(candidate, "idle-preview", 5000);
    ASSERT_TRUE(completed.wait(2000));
    ASSERT_TRUE(completed.first<1>().succeeded);
    EXPECT_FALSE(controller->powerLayoutStable());
    EXPECT_TRUE(runtime->hasAutoWakeDestinations());
    EXPECT_TRUE(runtime->isPoweredOff(secondId));
    input.onPointerMotion(input::Timestamp {}, base::PointF(1, 0));
    test::runFor(std::chrono::milliseconds(30));
    EXPECT_TRUE(runtime->hasAutoWakeDestinations());
    EXPECT_TRUE(runtime->isPoweredOff(secondId));
    controller->confirm(controller->previewToken(), "idle-preview");
    ASSERT_EQ(completed.size(), 2);
    ASSERT_TRUE(completed.last<1>().succeeded);
    EXPECT_TRUE(controller->powerLayoutStable());
    EXPECT_FALSE(runtime->hasAutoWakeDestinations());
    EXPECT_FALSE(runtime->isPoweredOff(secondId));
    EXPECT_EQ(manager.display(secondId), nullptr);
    test::runFor(std::chrono::milliseconds(30));
    EXPECT_TRUE(runtime->isPoweredOff(firstId)); // No all-display wake.
    EXPECT_EQ(manager.display(secondId), nullptr);
}

TEST_F(DisplayRuntimeTest, ZeroTimeoutGuardsExternalGlobalOffWakeDuringPreview)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using namespace std::chrono_literals;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    const auto authority = bindPowerLayoutAuthority();
    IdleTestSeat fakeSeat;
    session::SecureContainer secure(scene.root()->addChild(std::make_unique<scene::Node>()));
    session::SessionController session(&secure);
    wayland::IdleInhibition inhibition;
    core::IdleDisplayController wake(*runtime, *controller, manager, fakeSeat, session, inhibition,
                                    0s);
    Spy power(controller->operationFinished);
    controller->setPower({firstId}, State::Off);
    ASSERT_TRUE(power.wait(2000));
    ASSERT_TRUE(power.last<1>().succeeded);

    // The same zero-timeout controller handles the ordinary wake and all
    // preview outcomes. External all-Off owns only the just-powered-off head.
    for (int outcome = 0; outcome < 4; ++outcome) {
        SCOPED_TRACE(outcome);
        controller->setPower({}, State::Off);
        ASSERT_TRUE(power.wait(2000));
        ASSERT_TRUE(power.last<1>().succeeded);
        EXPECT_EQ(runtime->autoWakeDestinations(), std::vector<display::DisplayId>{secondId});
        if (outcome == 0) {
            // A screen-position warp is not user input.
            input.warpPointer(base::PointF(20, 20));
            EXPECT_TRUE(runtime->isPoweredOff(secondId));
            input.onPointerMotion(input::Timestamp {}, base::PointF(1, 0));
        } else {
            auto candidate = request();
            if (outcome != 3) {
                candidate.displays.back().enabled = false;
                candidate.placements.clear();
            }
            controller->apply(candidate, "wake-only-preview", outcome == 2 ? 250 : 5000);
            ASSERT_TRUE(power.wait(2000));
            ASSERT_TRUE(power.last<1>().succeeded);
            ASSERT_FALSE(controller->previewToken().empty());
            EXPECT_FALSE(runtime->hasAuthoritativePowerLayout());
            EXPECT_TRUE(runtime->hasAutoWakeDestinations());
            input.onPointerMotion(input::Timestamp {}, base::PointF(1, 0));
            test::runFor(30ms);
            EXPECT_TRUE(runtime->isPoweredOff(secondId));
            EXPECT_TRUE(runtime->isPoweredOff(firstId));
            if (outcome == 1)
                controller->revert(controller->previewToken(), "wake-only-preview");
            else if (outcome == 3)
                controller->confirm(controller->previewToken(), "wake-only-preview");
            // outcome 2 expires naturally. None needs a second input event.
            ASSERT_TRUE(test::runUntil([&] { return controller->previewToken().empty(); },
                                       2000ms));
        }
        ASSERT_TRUE(test::runUntil([&] { return !runtime->isPoweredOff(secondId); }, 1000ms));
        EXPECT_TRUE(runtime->isPoweredOff(firstId));
        EXPECT_TRUE(runtime->hasAuthoritativePowerLayout());
        EXPECT_FALSE(runtime->hasAutoWakeDestinations());
    }
}

TEST_F(DisplayRuntimeTest, ZeroTimeoutConfirmDisableDoesNotWakeAnExplicitlyOffDestination)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using namespace std::chrono_literals;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    const auto authority = bindPowerLayoutAuthority();
    IdleTestSeat fakeSeat;
    session::SecureContainer secure(scene.root()->addChild(std::make_unique<scene::Node>()));
    session::SessionController session(&secure);
    wayland::IdleInhibition inhibition;
    core::IdleDisplayController wake(*runtime, *controller, manager, fakeSeat, session, inhibition,
                                    0s);
    Spy power(controller->operationFinished);
    controller->setPower({firstId}, State::Off);
    ASSERT_TRUE(power.wait(2000));
    ASSERT_TRUE(power.last<1>().succeeded);
    controller->setPower({}, State::Off);
    ASSERT_TRUE(power.wait(2000));
    ASSERT_TRUE(power.last<1>().succeeded);
    auto candidate = request();
    candidate.displays.back().enabled = false;
    candidate.placements.clear();
    controller->apply(candidate, "wake-only-confirm", 5000);
    ASSERT_TRUE(power.wait(2000));
    ASSERT_TRUE(power.last<1>().succeeded);
    ASSERT_FALSE(controller->previewToken().empty());
    input.onPointerMotion(input::Timestamp {}, base::PointF(1, 0));
    test::runFor(30ms);
    EXPECT_TRUE(runtime->isPoweredOff(secondId));
    EXPECT_TRUE(runtime->hasAutoWakeDestinations());
    controller->confirm(controller->previewToken(), "wake-only-confirm");
    ASSERT_TRUE(runtime->hasAuthoritativePowerLayout());
    ASSERT_TRUE(power.last<1>().succeeded);
    EXPECT_FALSE(runtime->hasAutoWakeDestinations());
    EXPECT_EQ(manager.display(secondId), nullptr);
    test::runFor(30ms);
    EXPECT_TRUE(runtime->isPoweredOff(firstId));

    // Lost ownership must not leave a stale wake that later turns on a newly
    // powered-off head after it has been enabled again.
    ASSERT_TRUE(apply(request()).succeeded);
    ASSERT_NE(manager.display(secondId), nullptr);
    controller->setPower({}, State::Off);
    ASSERT_TRUE(power.wait(2000));
    ASSERT_TRUE(power.last<1>().succeeded);
    test::runFor(30ms);
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_TRUE(runtime->isPoweredOff(secondId));
    EXPECT_EQ(runtime->autoWakeDestinations(), std::vector<display::DisplayId>{secondId});
}

TEST_F(DisplayRuntimeTest, GreeterCanWakeExternalGlobalOffButCannotIdleBlank)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using namespace std::chrono_literals;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    const auto authority = bindPowerLayoutAuthority();
    IdleTestSeat fakeSeat;
    session::SecureContainer secure(scene.root()->addChild(std::make_unique<scene::Node>()));
    session::SessionController session(&secure, nullptr, session::SessionState::Login);
    wayland::IdleInhibition inhibition;
    core::IdleDisplayController wake(*runtime, *controller, manager, fakeSeat, session, inhibition,
                                    1s);
    // Greeter suppresses automatic idle blanking even if given a positive
    // session timeout, but its ordinary external wake must still work.
    test::runFor(1100ms);
    EXPECT_FALSE(runtime->isPoweredOff(firstId));
    EXPECT_FALSE(runtime->isPoweredOff(secondId));
    Spy power(controller->operationFinished);
    controller->setPower({}, State::Off);
    ASSERT_TRUE(power.wait(2000));
    ASSERT_TRUE(power.last<1>().succeeded);
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_TRUE(runtime->isPoweredOff(secondId));
    input.onPointerMotion(input::Timestamp {}, base::PointF(1, 0));
    ASSERT_TRUE(test::runUntil([&] {
        return !runtime->isPoweredOff(firstId) && !runtime->isPoweredOff(secondId);
    }, 1000ms));
    EXPECT_EQ(session.state(), session::SessionState::Login);
}

TEST_F(DisplayRuntimeTest, FailedPreviewRollbackRetainsOwnershipAndPendingWakeUntilConfirmedLayout)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using Origin = display::DisplayRuntime::PowerOrigin;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    ASSERT_TRUE(runtime->setPower({firstId}, State::Off).succeeded);
    ASSERT_TRUE(runtime->setPower({secondId}, State::Off, Origin::Idle).succeeded);
    const auto authority = bindPowerLayoutAuthority();
    IdleTestSeat fakeSeat;
    session::SecureContainer secure(scene.root()->addChild(std::make_unique<scene::Node>()));
    session::SessionController session(&secure);
    wayland::IdleInhibition inhibition;
    core::IdleDisplayController idle(*runtime, *controller, manager, fakeSeat, session, inhibition,
                                    std::chrono::hours(1));
    auto candidate = request();
    candidate.displays.back().enabled = false;
    candidate.placements.clear();
    Spy completed(controller->operationFinished);
    controller->apply(candidate, "idle-preview", 5000);
    ASSERT_TRUE(completed.wait(2000));
    ASSERT_TRUE(completed.first<1>().succeeded);
    input.onPointerMotion(input::Timestamp {}, base::PointF(1, 0));
    failCommit = true;
    controller->revert(controller->previewToken(), "idle-preview");
    ASSERT_TRUE(test::runUntil([&] { return completed.size() == 2; },
                               std::chrono::milliseconds(2000)));
    EXPECT_FALSE(completed.last<1>().succeeded);
    EXPECT_EQ(completed.last<1>().error.code, display::DisplayErrorCode::RevertFailed);
    EXPECT_TRUE(controller->previewToken().empty());
    EXPECT_FALSE(controller->powerLayoutStable());
    EXPECT_TRUE(runtime->hasAutoWakeDestinations());
    EXPECT_TRUE(runtime->isPoweredOff(secondId));
    test::runFor(std::chrono::milliseconds(30));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_TRUE(runtime->isPoweredOff(secondId));

    failCommit = false;
    ASSERT_TRUE(apply(request()).succeeded);
    EXPECT_TRUE(controller->powerLayoutStable());
    ASSERT_TRUE(test::runUntil([&] { return !runtime->isPoweredOff(secondId); },
                               std::chrono::milliseconds(1000)));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_FALSE(runtime->hasAutoWakeDestinations());
}

TEST_F(DisplayRuntimeTest, RevertToUnconfirmedEarlierPreviewDoesNotCreatePowerAuthority)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using Origin = display::DisplayRuntime::PowerOrigin;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    ASSERT_TRUE(runtime->setPower({firstId}, State::Off).succeeded);
    const auto authority = bindPowerLayoutAuthority();
    IdleTestSeat fakeSeat;
    session::SecureContainer secure(scene.root()->addChild(std::make_unique<scene::Node>()));
    session::SessionController session(&secure);
    wayland::IdleInhibition inhibition;
    core::IdleDisplayController idle(*runtime, *controller, manager, fakeSeat, session, inhibition,
                                    std::chrono::hours(1));
    for (bool timeout : {false, true}) {
        SCOPED_TRACE(timeout);
        ASSERT_TRUE(runtime->setPower({secondId}, State::Off, Origin::Idle).succeeded);
        auto a = request();
        a.displays.back().enabled = false;
        a.placements.clear();
        Spy firstPreview(controller->operationFinished);
        controller->apply(a, "preview-a", 5000);
        ASSERT_TRUE(firstPreview.wait(2000));
        ASSERT_TRUE(firstPreview.first<1>().succeeded);
        input.onPointerMotion(input::Timestamp {}, base::PointF(1, 0));
        failCommit = true;
        controller->revert(controller->previewToken(), "preview-a");
        ASSERT_TRUE(test::runUntil([&] { return firstPreview.size() == 2; },
                                   std::chrono::milliseconds(2000)));
        EXPECT_FALSE(firstPreview.last<1>().succeeded);
        EXPECT_FALSE(controller->powerLayoutStable());
        EXPECT_EQ(manager.display(secondId), nullptr);
        EXPECT_TRUE(runtime->isPoweredOff(secondId));
        EXPECT_TRUE(runtime->hasAutoWakeDestinations());

        // B is based on a published but never confirmed A. Its successful
        // revert can restore A natively but cannot confirm A for idle power.
        failCommit = false;
        Spy secondPreview(controller->operationFinished);
        controller->apply(request(), "preview-b", timeout ? 250 : 5000);
        ASSERT_TRUE(secondPreview.wait(2000));
        ASSERT_TRUE(secondPreview.first<1>().succeeded);
        EXPECT_FALSE(controller->powerLayoutStable());
        EXPECT_NE(manager.display(secondId), nullptr);
        EXPECT_TRUE(runtime->isPoweredOff(secondId));
        if (!timeout)
            controller->revert(controller->previewToken(), "preview-b");
        ASSERT_TRUE(test::runUntil([&] { return secondPreview.size() == 2; },
                                   std::chrono::milliseconds(2000)));
        EXPECT_TRUE(secondPreview.last<1>().succeeded);
        EXPECT_FALSE(controller->powerLayoutStable());
        EXPECT_EQ(manager.display(secondId), nullptr);
        EXPECT_TRUE(runtime->isPoweredOff(secondId));
        EXPECT_TRUE(runtime->hasAutoWakeDestinations());
        test::runFor(std::chrono::milliseconds(30));
        EXPECT_TRUE(runtime->isPoweredOff(secondId));

        // C is explicitly persisted. The one earlier input now wakes the
        // owned head, without granting the manually powered-off head wake.
        ASSERT_TRUE(apply(request()).succeeded);
        EXPECT_TRUE(controller->powerLayoutStable());
        ASSERT_TRUE(test::runUntil([&] { return !runtime->isPoweredOff(secondId); },
                                   std::chrono::milliseconds(1000)));
        EXPECT_TRUE(runtime->isPoweredOff(firstId));
        EXPECT_FALSE(runtime->hasAutoWakeDestinations());
    }
}

TEST_F(DisplayRuntimeTest, ConfirmAuthorityAndPreviewNotificationsCannotReenterApply)
{
    const auto authority = bindPowerLayoutAuthority();
    Spy preview(controller->operationFinished);
    controller->apply(request(), "confirm-owner", 5000);
    ASSERT_TRUE(preview.wait(2000));
    ASSERT_TRUE(preview.first<1>().succeeded);
    ASSERT_FALSE(controller->powerLayoutStable());
    const auto token = controller->previewToken();
    int rejected = 0;
    const auto tryApply = [&] {
        Spy nested(controller->operationFinished);
        const auto operation = controller->apply(request(), "reentrant", 0);
        ASSERT_EQ(nested.size(), 1);
        EXPECT_EQ(nested.first<0>(), operation);
        EXPECT_EQ(nested.first<1>().error.code, display::DisplayErrorCode::Busy);
        ++rejected;
    };
    const auto power = controller->powerAuthorityChanged.connect([&] {
        if (controller->powerLayoutStable())
            tryApply();
    });
    const auto changed = controller->previewChanged.connect([&](const std::string &previewToken, int64_t) {
        if (previewToken.empty())
            tryApply();
    });
    controller->confirm(token, "confirm-owner");
    EXPECT_EQ(rejected, 2);
    ASSERT_EQ(preview.size(), 4); // Preview apply, two rejected nested, confirmation.
    EXPECT_TRUE(preview.last<1>().succeeded);
    EXPECT_TRUE(controller->powerLayoutStable());
    EXPECT_FALSE(controller->busy());
}

TEST_F(DisplayRuntimeTest, PersistenceFailureAndActualRollbackPreserveIdleOwnershipThroughPublication)
{
    using State = display::NativeDisplayDelegate::PowerState;
    using Origin = display::DisplayRuntime::PowerOrigin;
    const auto firstId = manager.applied()->physicalDisplays.front().sessionId;
    const auto secondId = manager.applied()->physicalDisplays.back().sessionId;
    const auto blockerPath = filePath("idle-blocker");
    ASSERT_TRUE(base::file::writeAtomically(blockerPath, ""));
    makeController(blockerPath + "/display.json");
    ASSERT_TRUE(runtime->setPower({firstId}, State::Off).succeeded);
    ASSERT_TRUE(runtime->setPower({secondId}, State::Off, Origin::Idle).succeeded);
    const auto authority = bindPowerLayoutAuthority();
    IdleTestSeat fakeSeat;
    session::SecureContainer secure(scene.root()->addChild(std::make_unique<scene::Node>()));
    session::SessionController session(&secure);
    wayland::IdleInhibition inhibition;
    core::IdleDisplayController idle(*runtime, *controller, manager, fakeSeat, session, inhibition,
                                    std::chrono::hours(1));
    int tentative = 0;
    const auto publication = manager.displaysChanged.connect([&](uint64_t, uint64_t) {
        if (manager.display(secondId))
            return;
        ++tentative;
        EXPECT_FALSE(controller->powerLayoutStable());
        EXPECT_TRUE(runtime->hasAutoWakeDestinations());
        EXPECT_TRUE(runtime->isPoweredOff(secondId));
        // The user's one input occurs inside the tentative publication.
        input.onPointerMotion(input::Timestamp {}, base::PointF(1, 0));
    });
    auto candidate = request();
    candidate.displays.back().enabled = false;
    candidate.placements.clear();
    const auto failed = apply(candidate);
    EXPECT_FALSE(failed.succeeded);
    EXPECT_EQ(tentative, 1);
    EXPECT_TRUE(controller->powerLayoutStable());
    ASSERT_NE(manager.display(secondId), nullptr);
    ASSERT_TRUE(test::runUntil([&] { return !runtime->isPoweredOff(secondId); },
                               std::chrono::milliseconds(1000)));
    EXPECT_TRUE(runtime->isPoweredOff(firstId));
    EXPECT_FALSE(runtime->hasAutoWakeDestinations());
}

TEST_F(DisplayRuntimeTest, PublicationRejectsReentrantConfigurationWithoutReplacingState)
{
    bool rejected = false;
    const auto started = manager.displayChangeStarted.connect([this, &rejected] {
        auto nested = *manager.applied();
        nested.revision += 100;
        display::DisplayError error;
        rejected = !manager.installApplied(nested, &error);
        EXPECT_EQ(error.code, display::DisplayErrorCode::Busy);
    });
    ASSERT_TRUE(apply(request(1)).succeeded);
    EXPECT_TRUE(rejected);
    EXPECT_EQ(manager.applied()->revision, 2u);
    expectPublished();
}

TEST_F(DisplayRuntimeTest, HotplugRestoresSavedMirrorAfterPrimaryRemovalAndZeroOutputs)
{
    auto mirror = request(1, 180);
    mirror.primary = mirror.displays.back().display;
    mirror.placements.clear();
    mirror.mirrorGroups = {{mirror.primary, mirror.displays.front().display}};
    ASSERT_TRUE(apply(mirror).succeeded);
    const auto original = *manager.hardware();
    const std::string savedPath = filePath("display.json");
    const auto bytes = base::file::read(savedPath);
    ASSERT_TRUE(bytes);
    std::vector<display::DisplaySnapshot> source = original.displays;
    display::DisplayTopologyCoordinator coordinator(
            &manager, delegate.get(), controller.get(),
            [&] {
                std::vector<compositor::Output *> models;
                for (const auto &physical : source) {
                    auto *model = physical.connectorName == first.name ? &first
                                                                                         : &second;
                    model->displayId = physical.sessionId.value();
                    models.push_back(model);
                }
                runtime->replaceOutputs(models);
                return std::optional(display::HardwareSnapshot {
                        original.compositorInstanceId, original.seatId,
                        manager.hardware()->topologyGeneration + 1, source});
            },
            display::DisplayPreferences(savedPath));
    const auto change = [&] {
        Spy done(coordinator.reconciled);
        coordinator.invalidate();
        ASSERT_TRUE(done.wait(2000));
        ASSERT_TRUE(done.last<0>());
    };
    source.pop_back();
    change();
    ASSERT_EQ(manager.applied()->logicalDisplays.size(), 1);
    EXPECT_EQ(manager.primaryDisplay()->id, original.displays.front().sessionId);
    EXPECT_EQ(input.topology().size(), 1);
    source.clear();
    change();
    EXPECT_TRUE(manager.applied()->logicalDisplays.empty());
    EXPECT_TRUE(input.topology().empty());
    EXPECT_EQ(primaryGlobal, nullptr);
    source = original.displays;
    std::reverse(source.begin(), source.end());
    change();
    ASSERT_EQ(manager.applied()->logicalDisplays.size(), 1);
    EXPECT_EQ(manager.primaryDisplay()->id, mirror.primary);
    EXPECT_EQ(manager.primaryDisplay()->destinations, mirror.mirrorGroups.front());
    EXPECT_EQ(base::file::read(savedPath), bytes);
}

TEST_F(DisplayRuntimeTest, RotationFitsNormalAndRestoredWindowsOnTheirOwnDisplay)
{
    ASSERT_TRUE(apply(request()).succeeded);
    const auto origin = manager.primaryDisplay()->bounds.topLeft();
    const base::Rect before(origin + base::Point(950, 195), base::Size(500, 300));
    auto *normal = window(before);
    auto *maximized = window(before);
    maximized->maximize();
    auto *fixed = window({origin + base::Point(400, 100), base::Size(1200, 100)});
    fixed->setResizable(false);
    auto *limited = window(fixed->bounds());
    limited->setMinimumSize({1150, 80});

    ASSERT_TRUE(apply(request(0, 120, display::DisplayRotation::Rotate90)).succeeded);
    const auto bounds = manager.primaryDisplay()->bounds;
    ASSERT_EQ(bounds.width(), 1080);
    const base::Rect expected(bounds.right() - 500, bounds.y() + 195, 500, 300);
    EXPECT_EQ(normal->bounds(), expected);
    maximized->restore();
    EXPECT_EQ(maximized->bounds(), expected);
    EXPECT_EQ(fixed->bounds(), base::Rect(bounds.x(), bounds.y() + 100, 1200, 100));
    EXPECT_EQ(limited->bounds(), base::Rect(bounds.x(), bounds.y() + 100, 1150, 100));

    for (auto *client : {fixed, limited}) {
        const auto previous = client->bounds();
        wm::WindowResizer move(client, {100, 110}, wm::ResizeEdge::None, bounds);
        move.drag({100, 160});
        move.completeDrag();
        EXPECT_EQ(client->bounds(), previous.translated(0, 50));
    }
    wm::WindowResizer resize(limited, {0, 150}, wm::ResizeEdge::Left, bounds);
    resize.drag({100, 150});
    resize.completeDrag();
    EXPECT_EQ(limited->bounds().width(), 1150);
}

TEST_F(DisplayRuntimeTest, UnpluggingADisplayMovesItsWindowsWholeToThePrimary)
{
    ASSERT_TRUE(manager.applied());
    const auto original = *manager.hardware();
    const auto *unplugged = manager.display(original.displays.back().sessionId);
    ASSERT_NE(unplugged, nullptr);
    ASSERT_FALSE(unplugged->primary);
    const base::Rect primary = manager.primaryDisplay()->bounds;
    auto *client = window(base::Rect(unplugged->bounds.topLeft() + base::Point(600, 285),
                                     base::Size(760, 450)));
    ASSERT_EQ(manager.displayForRect(client->bounds())->id, unplugged->id);

    std::vector<display::DisplaySnapshot> source = original.displays;
    display::DisplayTopologyCoordinator coordinator(
            &manager, delegate.get(), controller.get(),
            [&] {
                std::vector<compositor::Output *> models;
                for (const auto &physical : source) {
                    auto *model = physical.connectorName == first.name ? &first : &second;
                    model->displayId = physical.sessionId.value();
                    models.push_back(model);
                }
                runtime->replaceOutputs(models);
                return std::optional(display::HardwareSnapshot {
                        original.compositorInstanceId, original.seatId,
                        manager.hardware()->topologyGeneration + 1, source});
            },
            display::DisplayPreferences(filePath("display.json")));
    Spy done(coordinator.reconciled);
    source.pop_back();
    coordinator.invalidate();
    ASSERT_TRUE(done.wait(2000));
    ASSERT_EQ(manager.applied()->logicalDisplays.size(), 1);
    EXPECT_EQ(client->bounds(),
              base::Rect(primary.topLeft() + base::Point(600, 285), base::Size(760, 450)));
}

// SDL2 cannot survive its only output being withdrawn and re-announced.
TEST_F(DisplayRuntimeTest, AReprobeKeepsTheOutputGlobalOfAConnectorThatStays)
{
    ASSERT_TRUE(apply(request()).succeeded);
    ASSERT_EQ(globals.size(), 2u);
    wl_global *const firstGlobal = globals[0];
    wl_global *const secondGlobal = globals[1];
    ASSERT_NE(firstGlobal, nullptr);
    ASSERT_NE(secondGlobal, nullptr);

    runtime->replaceOutputs({&second, &first});
    ASSERT_EQ(globals.size(), 2u);
    EXPECT_EQ(globals[0], secondGlobal);
    EXPECT_EQ(globals[1], firstGlobal);

    runtime->replaceOutputs({&first});
    ASSERT_EQ(globals.size(), 1u);
    EXPECT_EQ(globals[0], firstGlobal);

    compositor::Output other;
    other.name = "Virtual-3";
    other.model = other.name;
    runtime->replaceOutputs({&other, &first});
    ASSERT_EQ(globals.size(), 2u);
    EXPECT_EQ(globals[0], nullptr);
    EXPECT_EQ(globals[1], firstGlobal);
    runtime->replaceOutputs({&first, &second});
}

TEST_F(DisplayRuntimeTest, TheRecoveryBaselineKeepsTheOutputGlobals)
{
    ASSERT_TRUE(apply(request()).succeeded);
    wl_global *const firstGlobal = globals[0];
    wl_global *const secondGlobal = globals[1];
    ASSERT_NE(firstGlobal, nullptr);
    ASSERT_NE(secondGlobal, nullptr);

    const auto hardware = *manager.hardware();
    manager.clearApplied(hardware.topologyGeneration);
    EXPECT_FALSE(manager.applied());
    EXPECT_EQ(globals[0], firstGlobal);
    EXPECT_EQ(globals[1], secondGlobal);
    EXPECT_EQ(primaryGlobal, nullptr);

    display::AppliedConfiguration empty;
    empty.compositorInstanceId = hardware.compositorInstanceId;
    empty.topologyGeneration = hardware.topologyGeneration;
    empty.revision = 1000;
    empty.physicalDisplays = hardware.displays;
    for (auto &physical : empty.physicalDisplays)
        physical.currentMode.reset();
    ASSERT_TRUE(manager.installApplied(empty));
    EXPECT_EQ(globals[0], firstGlobal);
    EXPECT_EQ(globals[1], secondGlobal);

    ASSERT_TRUE(apply(request()).succeeded);
    EXPECT_EQ(globals[0], firstGlobal);
    EXPECT_EQ(globals[1], secondGlobal);
    EXPECT_EQ(primaryGlobal, firstGlobal);
}

TEST_F(DisplayRuntimeTest, InvalidationCancelsQueuedCommitBeforeNativeExecution)
{
    int commits = 0;
    controller.reset();
    delegate = std::make_unique<display::CallbackNativeDisplayDelegate>(
            *manager.hardware(),
            [&](const auto &configuration, auto mode) {
                if (mode == display::NativeDisplayDelegate::ConfigureMode::Commit)
                    ++commits;
                else
                    core::mainLoop()->post([&] {
                        delegate->invalidateSnapshots();
                    });
                return runtime->configure(configuration, mode);
            },
            nullptr);
    makeController(filePath("display.json"));
    const auto revision = manager.applied()->revision;
    const auto result = apply(request(1));
    EXPECT_FALSE(result.succeeded);
    EXPECT_EQ(result.error.code, display::DisplayErrorCode::StaleConfiguration);
    EXPECT_EQ(commits, 0);
    EXPECT_EQ(manager.applied()->revision, revision);
}

TEST_F(DisplayRuntimeTest, TopologyWaitsForActiveOperationAndRecoversAfterProbeFailure)
{
    const auto original = *manager.hardware();
    int calls = 0;
    display::DisplayTopologyCoordinator coordinator(
            &manager, delegate.get(), controller.get(),
            [&]() -> std::optional<display::HardwareSnapshot> {
                EXPECT_FALSE(controller->busy());
                if (++calls == 1)
                    return std::nullopt;
                auto hardware = original;
                hardware.topologyGeneration = manager.hardware()->topologyGeneration + 1;
                return hardware;
            },
            display::DisplayPreferences(filePath("display.json")));
    Spy operation(controller->operationFinished);
    Spy done(coordinator.reconciled);
    controller->apply(request(1), "internal", 0);
    coordinator.invalidate();
    ASSERT_TRUE(done.wait(2000));
    EXPECT_TRUE(done.last<0>());
    EXPECT_EQ(calls, 2);
    ASSERT_GE(operation.size(), 2);
    EXPECT_FALSE(operation.first<1>().succeeded);
    EXPECT_FALSE(controller->busy());
    EXPECT_EQ(manager.hardware()->topologyGeneration, 2u);
}

TEST_F(DisplayRuntimeTest, StartGivesUnsavedDisplaysTheirRecommendedScale)
{
    auto hardware = *manager.hardware();
    for (auto &physical : hardware.displays) {
        physical.connectionType = display::DisplayConnectionType::Internal;
        physical.physicalSizeMm = {294, 165};
    }
    display::DisplayTopologyCoordinator coordinator(
            &manager, delegate.get(), controller.get(),
            [&] {
                auto next = hardware;
                next.topologyGeneration = manager.hardware()->topologyGeneration + 1;
                return std::optional(next);
            },
            display::DisplayPreferences(filePath("display.json")));
    Spy done(coordinator.reconciled);
    EXPECT_EQ(input.pointerPosition(), base::PointF(960, 540));
    coordinator.start();
    ASSERT_TRUE(done.wait(2000));
    ASSERT_TRUE(done.last<0>());
    ASSERT_EQ(manager.applied()->logicalDisplays.size(), 2);
    for (const auto &logical : manager.applied()->logicalDisplays)
        EXPECT_EQ(logical.scale.value(), 1.25);
    EXPECT_EQ(input.pointerPosition(), base::PointF(768, 432));
}

TEST_F(DisplayRuntimeTest, HotplugInsertionAndReorderingPreserveIdsAndRejectConcurrentRequests)
{
    const auto original = *manager.hardware();
    auto third = original.displays.front();
    third.sessionId = display::DisplayId("injected-third");
    third.portKey = "virtual/Virtual-3";
    third.persistentKey = "virtual:virtual/Virtual-3";
    third.connectorName = "Virtual-3";
    compositor::Output model;
    model.name = third.connectorName;
    model.displayId = third.sessionId.value();
    model.pixelSize = third.currentMode->pixelSize;
    bool rejected = false;
    display::DisplayTopologyCoordinator coordinator(
            &manager, delegate.get(), controller.get(),
            [&] {
                runtime->replaceOutputs({&second, &model, &first});
                core::mainLoop()->post([&] {
                    Spy completed(controller->operationFinished);
                    controller->setPower({}, display::NativeDisplayDelegate::PowerState::Off);
                    ASSERT_EQ(completed.size(), 1);
                    rejected = completed.first<1>()
                                       .error.code
                            == display::DisplayErrorCode::Busy;
                });
                return std::optional(display::HardwareSnapshot {
                        original.compositorInstanceId,
                        original.seatId,
                        manager.hardware()->topologyGeneration + 1,
                        {original.displays.back(), third, original.displays.front()}});
            },
            display::DisplayPreferences(filePath("display.json")));
    Spy done(coordinator.reconciled);
    coordinator.invalidate();
    ASSERT_TRUE(done.wait(2000));
    ASSERT_EQ(done.size(), 1);
    EXPECT_TRUE(done.first<0>());
    EXPECT_TRUE(rejected);
    ASSERT_EQ(manager.applied()->logicalDisplays.size(), 3);
    EXPECT_NE(manager.display(original.displays.front().sessionId), nullptr);
    EXPECT_NE(manager.display(original.displays.back().sessionId), nullptr);
    EXPECT_NE(manager.display(third.sessionId), nullptr);
    EXPECT_EQ(first.displayId, original.displays.front().sessionId.value());
    EXPECT_EQ(input.topology().size(), 3);
}

TEST_F(DisplayRuntimeTest, LegacyNativePreferencesRestoreWithoutRewritingTheFile)
{
    auto legacyHardware = *manager.hardware();
    for (auto &physical : legacyHardware.displays) {
        physical.persistentKey = "session:" + physical.model;
        physical.portKey = "port:" + physical.connectorName;
    }
    const std::string path = filePath("legacy.json");
    display::DisplayPreferences preferences(path);
    ASSERT_TRUE(preferences.save(legacyHardware, request(2, 180)));
    auto root = base::json::Value::parse(base::file::read(path).value_or("")).value();
    const auto profile = root["topologies"].toObject().front().second;
    std::vector<std::string> oldKeys;
    for (const auto &physical : legacyHardware.displays)
        oldKeys.push_back(physical.persistentKey + '@' + physical.portKey);
    std::sort(oldKeys.begin(), oldKeys.end());
    root.insert("topologies",
                base::json::Value::object({{base::strings::join(oldKeys, "|"), profile}}));
    const auto bytes = std::optional(root.serialize(false));
    ASSERT_TRUE(base::file::writeAtomically(path, *bytes));
    const auto restored = preferences.restore(*manager.hardware(), manager.applied()->revision);
    ASSERT_TRUE(restored);
    EXPECT_EQ(restored->displays.front().mode.pixelSize, base::Size(1280, 720));
    EXPECT_EQ(restored->displays.front().scale.numerator(), 180u);
    EXPECT_EQ(restored->primary, manager.hardware()->displays.front().sessionId);
    EXPECT_EQ(base::file::read(path), bytes);
}

TEST_F(DisplayRuntimeTest, InvalidationDuringPublicationDoesNotPersistTheCandidate)
{
    bool invalidated = false;
    const auto changed = manager.displaysChanged.connect([&](uint64_t, uint64_t) {
        if (!invalidated) {
            invalidated = true;
            delegate->invalidateSnapshots();
        }
    });
    const auto result = apply(request(1, 180));
    EXPECT_FALSE(result.succeeded);
    EXPECT_EQ(result.error.code, display::DisplayErrorCode::StaleConfiguration);
    EXPECT_FALSE(std::filesystem::exists(filePath("display.json")));
    EXPECT_FALSE(controller->busy());
}

TEST_F(DisplayRuntimeTest, ZeroOutputsParkMaximizedWindowsDuringPanelReservationRemoval)
{
    auto *client = window({100, 100, 300, 200});
    client->maximize();
    const auto parked = client->bounds();
    const auto previous = *manager.applied();
    manager.clearApplied(manager.hardware()->topologyGeneration);
    wm.setExclusiveZone(this, wm::ScreenEdge::Top, 24, first.name);
    wm.clearExclusiveZone(this);
    EXPECT_EQ(client->bounds(), parked);
    auto restored = previous;
    ++restored.revision;
    ASSERT_TRUE(manager.installApplied(restored));
    EXPECT_EQ(client->bounds(), parked);
    client->restore();
    EXPECT_EQ(client->bounds(), base::Rect(100, 100, 300, 200));
}

TEST_F(DisplayRuntimeTest, RecoveryFallbackPublishesSelectedModesAndPreservesSavedIntent)
{
    const auto savedRequest = request();
    ASSERT_TRUE(apply(savedRequest).succeeded);
    const std::string preferencesPath = filePath("display.json");
    const auto savedBytes = base::file::read(preferencesPath);
    ASSERT_TRUE(savedBytes);
    auto hardware = *manager.hardware();
    ++hardware.topologyGeneration;
    hardware.displays[0].connectionType = display::DisplayConnectionType::Internal;
    hardware.displays[1].connectionType = display::DisplayConnectionType::External;
    hardware.displays[1].baseConnectorKey = "DP-1";
    std::vector<display::DisplayConfiguration> tested;
    std::vector<display::DisplayConfiguration> committed;
    runtime->setNativeConfigureForTesting([&](const auto &candidate, auto phase) {
        if (phase == display::NativeDisplayDelegate::ConfigureMode::Commit) {
            committed.push_back(candidate);
            return display::ConfigurationResult {true, false, {}, std::nullopt};
        }
        tested.push_back(candidate);
        if (candidate.displays[1].mode.pixelSize.width() > 1600)
            return display::ConfigurationResult {false,
                                                 false,
                                                 {display::DisplayErrorCode::TestFailed,
                                                  "Injected combined link limit",
                                                  {candidate.displays[1].display}},
                                                 std::nullopt};
        return display::ConfigurationResult {true, false, {}, std::nullopt};
    });
    display::DisplayTopologyCoordinator topology(
            &manager, delegate.get(), controller.get(),
            [&]() -> std::optional<display::HardwareSnapshot> {
                return hardware;
            },
            display::DisplayPreferences(filePath("display.json")));
    Spy operations(controller->operationFinished);
    Spy reconciled(topology.reconciled);
    topology.invalidate();
    EXPECT_FALSE(controller->powerTopologyStable());
    ASSERT_TRUE(reconciled.wait(2000));
    ASSERT_TRUE(reconciled.first<0>());
    EXPECT_TRUE(controller->powerTopologyStable());
    ASSERT_EQ(tested.size(), 2);
    ASSERT_EQ(committed.size(), 1);
    EXPECT_EQ(committed.front().displays[0].mode.pixelSize, base::Size(1920, 1080));
    EXPECT_EQ(committed.front().displays[1].mode.pixelSize, base::Size(1600, 900));
    EXPECT_FALSE(committed.front().allowModeFallback);
    ASSERT_EQ(operations.size(), 1);
    const auto result = operations.first<1>();
    EXPECT_TRUE(result.succeeded);
    EXPECT_TRUE(result.degraded);
    EXPECT_NE(result.error.message.find("2 test rounds"), std::string::npos);
    EXPECT_EQ(manager.applied()->physicalDisplays[1].currentMode->pixelSize, base::Size(1600, 900));
    expectPublished();
    EXPECT_EQ(base::file::read(preferencesPath), savedBytes);
    auto intent = display::DisplayPreferences(preferencesPath)
                          .restore(hardware, manager.applied()->revision);
    ASSERT_TRUE(intent);
    EXPECT_EQ(intent->displays[1].mode.pixelSize, base::Size(1920, 1080));
}

TEST_F(DisplayRuntimeTest, ExhaustedCombinedModesUseOneBoundedSingleOutputRescue)
{
    auto hardware = *manager.hardware();
    for (auto &physical : hardware.displays)
        physical.connectionType = display::DisplayConnectionType::External;
    ASSERT_TRUE(replaceTestHardware(hardware));
    int tests = 0;
    runtime->setNativeConfigureForTesting([&](const auto &candidate, auto phase) {
        if (phase == display::NativeDisplayDelegate::ConfigureMode::Commit)
            return display::ConfigurationResult {true, false, {}, std::nullopt};
        ++tests;
        int active = 0;
        for (const auto &request : candidate.displays)
            active += request.enabled;
        return display::ConfigurationResult {active == 1,
                                             false,
                                             {active == 1 ? display::DisplayErrorCode::None
                                                          : display::DisplayErrorCode::TestFailed,
                                              "Combined resource limit",
                                              {}},
                                             std::nullopt};
    });
    Spy completed(controller->operationFinished);
    controller->apply(request(), "topology", -1);
    ASSERT_TRUE(completed.wait(2000));
    const auto result = completed.first<1>();
    EXPECT_TRUE(result.succeeded);
    EXPECT_TRUE(result.degraded);
    EXPECT_EQ(tests, 8);
    EXPECT_EQ(manager.applied()->logicalDisplays.size(), 1);
    EXPECT_EQ(result.error.affectedDisplays.size(), 1);
    EXPECT_FALSE(std::filesystem::exists(filePath("display.json")));
}

TEST_F(DisplayRuntimeTest, StableDevicePathReadsLegacyCardPortPreferencesWithoutRewriting)
{
    auto oldHardware = *manager.hardware();
    for (int i = 0; i < oldHardware.displays.size(); ++i) {
        auto &physical = oldHardware.displays[i];
        physical.devicePath = "/dev/dri/card" + std::to_string(i);
        physical.portKey = physical.devicePath + "/DP-1";
        physical.persistentKey = "port:" + physical.portKey;
    }
    display::DisplayPreferences preferences(filePath("display.json"));
    ASSERT_TRUE(preferences.save(oldHardware, request(1, 150)));
    const std::string jsonPath = filePath("display.json");
    const auto bytes = base::file::read(jsonPath);
    ASSERT_TRUE(bytes);
    auto hardware = oldHardware;
    for (int i = 0; i < hardware.displays.size(); ++i) {
        auto &physical = hardware.displays[i];
        physical.portKey = "/sys/devices/pci" + std::to_string(i) + "/DP-1";
        physical.persistentKey = "port:" + physical.portKey;
    }
    const auto restored = preferences.restore(hardware, manager.applied()->revision);
    ASSERT_TRUE(restored);
    EXPECT_EQ(restored->displays.front().mode.pixelSize, base::Size(1600, 900));
    EXPECT_EQ(restored->displays.front().scale.numerator(), 150);
    EXPECT_EQ(base::file::read(jsonPath), bytes);
}

TEST_F(DisplayRuntimeTest, FailedNativeCompensationUnpublishesAndKeepsSavedIntent)
{
    ASSERT_TRUE(apply(request()).succeeded);
    const std::string jsonPath = filePath("display.json");
    const auto saved = base::file::read(jsonPath);
    ASSERT_TRUE(saved);
    runtime->setNativeConfigureForTesting([](const auto &, auto phase) {
        if (phase == display::NativeDisplayDelegate::ConfigureMode::TestOnly)
            return display::ConfigurationResult {true, false, {}, std::nullopt};
        return display::ConfigurationResult {false,
                                             false,
                                             {display::DisplayErrorCode::RevertFailed,
                                              "A device compensation failed",
                                              {}},
                                             std::nullopt};
    });
    const auto result = apply(request(1));
    EXPECT_FALSE(result.succeeded);
    EXPECT_EQ(result.error.code, display::DisplayErrorCode::RevertFailed);
    EXPECT_FALSE(manager.applied());
    EXPECT_EQ(primaryGlobal, nullptr);
    EXPECT_TRUE(scene.size().isEmpty());
    EXPECT_FALSE(controller->busy());
    EXPECT_EQ(base::file::read(jsonPath), saved);
}

TEST_F(DisplayRuntimeTest, ExactUserRequestCannotOptIntoRecoveryFallback)
{
    int tests = 0;
    runtime->setNativeConfigureForTesting([&](const auto &, auto) {
        ++tests;
        return display::ConfigurationResult {
                false,
                false,
                {display::DisplayErrorCode::TestFailed, "Rejected exact mode", {}},
                std::nullopt};
    });
    auto requested = request();
    requested.allowModeFallback = true;
    const auto result = apply(requested);
    EXPECT_FALSE(result.succeeded);
    EXPECT_FALSE(result.degraded);
    EXPECT_EQ(tests, 1);
    EXPECT_FALSE(std::filesystem::exists(filePath("display.json")));
}

TEST_F(DisplayRuntimeTest, RecoveryFallbackStopsOnAllocationFailureAndBoundsTests)
{
    auto hardware = *manager.hardware();
    for (auto &physical : hardware.displays)
        physical.connectionType = display::DisplayConnectionType::External;
    ASSERT_TRUE(replaceTestHardware(hardware));
    auto requested = request();
    requested.allowModeFallback = true;
    int tests = 0;
    auto code = display::DisplayErrorCode::ResourceExhausted;
    runtime->setNativeConfigureForTesting([&](const auto &, auto) {
        ++tests;
        return display::ConfigurationResult {
                false, false, {code, "Injected failure", {}}, std::nullopt};
    });
    auto result =
            runtime->configure(requested, display::NativeDisplayDelegate::ConfigureMode::TestOnly);
    EXPECT_FALSE(result.succeeded);
    EXPECT_EQ(tests, 1);
    EXPECT_EQ(result.error.code, display::DisplayErrorCode::ResourceExhausted);
    code = display::DisplayErrorCode::TestFailed;
    tests = 0;
    result = runtime->configure(requested, display::NativeDisplayDelegate::ConfigureMode::TestOnly);
    EXPECT_FALSE(result.succeeded);
    EXPECT_EQ(tests, 8);
    EXPECT_FALSE(result.selected);
}

TEST_F(DisplayRuntimeTest, RecoveryInvalidationAfterSelectedTestPreventsCommit)
{
    auto hardware = *manager.hardware();
    hardware.displays[1].connectionType = display::DisplayConnectionType::External;
    ASSERT_TRUE(replaceTestHardware(hardware));
    int tests = 0, commits = 0;
    runtime->setNativeConfigureForTesting([&](const auto &candidate, auto phase) {
        if (phase == display::NativeDisplayDelegate::ConfigureMode::Commit) {
            ++commits;
            return display::ConfigurationResult {true, false, {}, std::nullopt};
        }
        ++tests;
        if (candidate.displays[1].mode.pixelSize.width() > 1600)
            return display::ConfigurationResult {false,
                                                 false,
                                                 {display::DisplayErrorCode::TestFailed,
                                                  "Link limit",
                                                  {candidate.displays[1].display}},
                                                 std::nullopt};
        delegate->invalidateSnapshots();
        return display::ConfigurationResult {true, false, {}, std::nullopt};
    });
    const auto revision = manager.applied()->revision;
    Spy operations(controller->operationFinished);
    controller->apply(request(), "topology", -1);
    ASSERT_TRUE(operations.wait(2000));
    const auto result = operations.first<1>();
    EXPECT_FALSE(result.succeeded);
    EXPECT_EQ(result.error.code, display::DisplayErrorCode::StaleConfiguration);
    EXPECT_EQ(tests, 2);
    EXPECT_EQ(commits, 0);
    EXPECT_EQ(manager.applied()->revision, revision);
}

TEST_F(DisplayRuntimeTest, RecoveryInvalidationDuringPublicationCannotReportSuccess)
{
    auto candidate = request();
    auto connection = manager.displaysChanged.connect([&](uint64_t, uint64_t) {
        delegate->invalidateSnapshots();
    });
    Spy operations(controller->operationFinished);
    controller->apply(candidate, "topology", -1);
    ASSERT_TRUE(operations.wait(2000));
    const auto result = operations.first<1>();
    EXPECT_FALSE(result.succeeded);
    EXPECT_EQ(result.error.code, display::DisplayErrorCode::StaleConfiguration);
    EXPECT_FALSE(controller->busy());
    EXPECT_FALSE(std::filesystem::exists(filePath("display.json")));
    connection.reset();
}

TEST_F(DisplayRuntimeTest, HardwareReplacementDuringFallbackStopsFurtherNativeTests)
{
    auto hardware = *manager.hardware();
    hardware.displays[1].connectionType = display::DisplayConnectionType::External;
    ASSERT_TRUE(replaceTestHardware(hardware));
    int tests = 0;
    runtime->setNativeConfigureForTesting([&](const auto &, auto) {
        ++tests;
        auto replacement = *manager.hardware();
        ++replacement.topologyGeneration;
        EXPECT_TRUE(manager.installHardware(replacement));
        return display::ConfigurationResult {
                false,
                false,
                {display::DisplayErrorCode::TestFailed, "Hotplug during ioctl", {}},
                std::nullopt};
    });
    auto candidate = request();
    candidate.allowModeFallback = true;
    const auto result =
            runtime->configure(candidate, display::NativeDisplayDelegate::ConfigureMode::TestOnly);
    EXPECT_FALSE(result.succeeded);
    EXPECT_EQ(result.error.code, display::DisplayErrorCode::StaleConfiguration);
    EXPECT_EQ(tests, 1);
    EXPECT_FALSE(result.selected);
}

TEST_F(DisplayRuntimeTest, RecoveryCommitFailureDoesNotPublishOrRetryLowerModes)
{
    auto hardware = *manager.hardware();
    hardware.displays[1].connectionType = display::DisplayConnectionType::External;
    ASSERT_TRUE(replaceTestHardware(hardware));
    int tests = 0, commits = 0;
    runtime->setNativeConfigureForTesting([&](const auto &candidate, auto phase) {
        if (phase == display::NativeDisplayDelegate::ConfigureMode::Commit) {
            ++commits;
            return display::ConfigurationResult {false,
                                                 false,
                                                 {display::DisplayErrorCode::CommitFailed,
                                                  "Commit rejected",
                                                  {}},
                                                 std::nullopt};
        }
        ++tests;
        const bool accepted = candidate.displays[1].mode.pixelSize.width() <= 1600;
        return display::ConfigurationResult {
                accepted,
                false,
                {accepted ? display::DisplayErrorCode::None : display::DisplayErrorCode::TestFailed,
                 "Combined test",
                 {candidate.displays[1].display}},
                std::nullopt};
    });
    const auto revision = manager.applied()->revision;
    Spy operations(controller->operationFinished);
    controller->apply(request(), "topology", -1);
    ASSERT_TRUE(operations.wait(2000));
    const auto result = operations.first<1>();
    EXPECT_FALSE(result.succeeded);
    EXPECT_EQ(result.error.code, display::DisplayErrorCode::CommitFailed);
    EXPECT_EQ(tests, 2);
    EXPECT_EQ(commits, 1);
    EXPECT_EQ(manager.applied()->revision, revision);
    EXPECT_FALSE(std::filesystem::exists(filePath("display.json")));
}

TEST(DisplayIdentity, ReorderPortMigrationDuplicatesMissingEdidAndVirtualModes)
{
    display::DisplayIdentity identity;
    display::DisplaySnapshot a;
    a.portKey = "card/DP-1";
    a.edidKey = "vendor-product-serial";
    a.connectionType = display::DisplayConnectionType::External;
    auto b = a;
    b.portKey = "card/DP-2";
    std::vector<display::DisplaySnapshot> pair {a, b};
    identity.assign(pair);
    const auto firstId = pair.front().sessionId;
    const auto firstKey = pair.front().persistentKey;
    const auto secondId = pair.back().sessionId;
    EXPECT_NE(firstId, secondId);
    EXPECT_NE(firstKey, pair.back().persistentKey);
    std::reverse(pair.begin(), pair.end());
    identity.assign(pair);
    EXPECT_EQ(pair.front().sessionId, firstId);
    pair.pop_back();
    identity.assign(pair);
    EXPECT_EQ(pair.front().persistentKey, firstKey);
    display::DisplayIdentity restarted;
    restarted.rememberPersistentKeys(std::vector<std::string> {firstKey});
    restarted.assign(pair);
    EXPECT_EQ(pair.front().persistentKey, firstKey);
    display::DisplayIdentity unique;
    pair = {a};
    unique.assign(pair);
    const auto portableId = pair.front().sessionId;
    const auto portableKey = pair.front().persistentKey;
    pair.front().portKey = "card/HDMI-A-1";
    unique.assign(pair);
    EXPECT_EQ(pair.front().sessionId, portableId);
    EXPECT_EQ(pair.front().persistentKey, portableKey);
    pair.front().edidKey.clear();
    unique.assign(pair);
    const auto noEdid = pair.front().sessionId;
    EXPECT_NE(noEdid, portableId);
    unique.assign(pair);
    EXPECT_EQ(pair.front().sessionId, noEdid);
    pair.front().connectionType = display::DisplayConnectionType::Virtual;
    unique.assign(pair);
    const auto virtualId = pair.front().sessionId;
    pair.front().edidKey = "changed-mode-dependent-edid";
    unique.assign(pair);
    EXPECT_EQ(pair.front().sessionId, virtualId);
}

} // namespace

TEST_F(DisplayRuntimeTest, SecureBarrierUsesPhysicalDisplayIdsForLockAndUnlock)
{
    session::SecureContainer secure(scene.root()->addChild(std::make_unique<scene::Node>()));
    session::SessionController session(&secure);
    session.setDisplayConfiguration(*manager.applied());
    ASSERT_NE(first.displayId, first.name);
    ASSERT_TRUE(session.requestLock());
    session.notifyOutputPresented(first.name);
    EXPECT_EQ(session.state(), session::SessionState::Locking);
    session.notifyOutputPresented(first.displayId);
    EXPECT_EQ(session.state(), session::SessionState::Locking);
    session.notifyOutputPresented(second.displayId);
    ASSERT_EQ(session.state(), session::SessionState::Locked);
    ASSERT_TRUE(session.requestUnlock());
    session.notifyOutputPresented(second.displayId);
    EXPECT_TRUE(session.isBlocked());
    session.notifyOutputPresented(first.displayId);
    EXPECT_EQ(session.state(), session::SessionState::Active);
}

TEST_F(DisplayRuntimeTest, MirroredSecureBarrierWaitsForEveryPhysicalDestination)
{
    auto mirror = request(1, 180);
    mirror.placements.clear();
    mirror.mirrorGroups = {{mirror.primary, mirror.displays.back().display}};
    ASSERT_TRUE(apply(mirror).succeeded);
    ASSERT_EQ(compositor.outputViews().size(), 1u);
    session::SecureContainer secure(scene.root()->addChild(std::make_unique<scene::Node>()));
    session::SessionController session(&secure);
    session.setDisplayConfiguration(*manager.applied());
    ASSERT_EQ(secure.outputs().size(), 2);
    ASSERT_TRUE(session.requestLock());
    session.notifyOutputPresented(first.displayId);
    EXPECT_EQ(session.state(), session::SessionState::Locking);
    session.notifyOutputPresented(second.displayId);
    EXPECT_EQ(session.state(), session::SessionState::Locked);
}

TEST_F(DisplayRuntimeTest, StartupPreferenceSelectionIsOfferedOnceNotOnHotplug)
{
    auto original = *manager.hardware();
    int offered = 0, cancelled = 0;
    display::DisplayTopologyCoordinator coordinator(
            &manager, delegate.get(), controller.get(), [&] {
                auto next = original;
                next.topologyGeneration = manager.hardware()->topologyGeneration + 1;
                return std::optional(next);
            }, display::DisplayPreferences(filePath("display.json")));
    Spy done(coordinator.reconciled);
    coordinator.start([&](const auto &hardware, const auto &request, const auto &prefs,
                          const auto &proof) {
        ++offered;
        EXPECT_EQ(hardware.topologyGeneration, request.base.topologyGeneration);
        EXPECT_EQ(manager.applied()->revision, request.base.appliedRevision);
        EXPECT_TRUE(manager.applied()->logicalDisplays.empty());
        EXPECT_EQ(prefs.pristineStartupProof(), proof);
        // The real adapter refuses this headless fixture (no DRM route).
        runtime->prepareStartupLowRefresh(hardware, request, prefs, proof, [] { return true; });
    }, [&] {
        ++cancelled;
        runtime->cancelStartupLowRefresh();
    });
    ASSERT_TRUE(done.wait(2000));
    ASSERT_TRUE(done.last<0>());
    EXPECT_EQ(offered, 1);
    EXPECT_EQ(cancelled, 1);
    EXPECT_FALSE(std::filesystem::exists(filePath("display.json")));

    coordinator.invalidate();
    ASSERT_TRUE(done.wait(2000));
    ASSERT_TRUE(done.last<0>());
    EXPECT_EQ(offered, 1);
    EXPECT_EQ(cancelled, 1);
}

TEST_F(DisplayRuntimeTest, StartupPreferenceIsCancelledByAnInvalidationBeforeSelection)
{
    auto original = *manager.hardware();
    int offered = 0, cancelled = 0;
    display::DisplayTopologyCoordinator coordinator(
            &manager, delegate.get(), controller.get(), [&] {
                auto next = original;
                next.topologyGeneration = manager.hardware()->topologyGeneration + 1;
                return std::optional(next);
            }, display::DisplayPreferences(filePath("display.json")));
    Spy done(coordinator.reconciled);
    coordinator.start([&](const auto &, const auto &, const auto &, const auto &) {
        ++offered;
    }, [&] { ++cancelled; });
    coordinator.invalidate();
    ASSERT_TRUE(done.wait(2000));
    ASSERT_TRUE(done.last<0>());
    EXPECT_EQ(offered, 0);
    EXPECT_EQ(cancelled, 1);
}

TEST_F(DisplayRuntimeTest, SavedOrChangedHistoryNeverOffersStartupPreference)
{
    auto original = *manager.hardware();
    const auto path = filePath("display.json");
    display::DisplayPreferences preferences(path);
    ASSERT_TRUE(preferences.save(original, request()));
    const auto saved = base::file::read(path);
    ASSERT_TRUE(saved);
    int offered = 0;
    display::DisplayTopologyCoordinator coordinator(
            &manager, delegate.get(), controller.get(), [&] {
                auto next = original;
                next.topologyGeneration = manager.hardware()->topologyGeneration + 1;
                return std::optional(next);
            }, preferences);
    Spy done(coordinator.reconciled);
    coordinator.start([&](const auto &, const auto &, const auto &, const auto &) {
        ++offered;
    });
    ASSERT_TRUE(done.wait(2000));
    ASSERT_TRUE(done.last<0>());
    EXPECT_EQ(offered, 0);
    EXPECT_EQ(base::file::read(path), saved);
}

TEST_F(DisplayRuntimeTest, PreferenceAppearingDuringStartupPublicationCancelsTheOffer)
{
    auto original = *manager.hardware();
    const auto path = filePath("display.json");
    bool created = false;
    auto subscription = manager.displaysChanged.connect([&](uint64_t, uint64_t) {
        if (!created && manager.applied() && manager.applied()->logicalDisplays.empty()
            && manager.applied()->topologyGeneration > original.topologyGeneration) {
            created = true;
            EXPECT_TRUE(base::file::writeAtomically(path,
                    R"({"version":2,"monitors":{"session:eDP-1":{}},"topologies":{}})"));
        }
    });
    int offered = 0;
    display::DisplayTopologyCoordinator coordinator(
            &manager, delegate.get(), controller.get(), [&] {
                auto next = original;
                next.topologyGeneration = manager.hardware()->topologyGeneration + 1;
                return std::optional(next);
            }, display::DisplayPreferences(path));
    Spy done(coordinator.reconciled);
    coordinator.start([&](const auto &, const auto &, const auto &, const auto &) {
        ++offered;
    });
    ASSERT_TRUE(done.wait(2000));
    ASSERT_TRUE(done.last<0>());
    EXPECT_TRUE(created);
    EXPECT_EQ(offered, 0);
    EXPECT_EQ(base::file::read(path), R"({"version":2,"monitors":{"session:eDP-1":{}},"topologies":{}})");
}
