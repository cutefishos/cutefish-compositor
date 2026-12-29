// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <chrono>
#include <cmath>

#include <linux/input-event-codes.h>

#include <gtest/gtest.h>

#include "compositor/compositor.h"
#include "compositor/menu_model.h"
#include "compositor/output_scale.h"
#include "compositor/surface.h"
#include "dbus_test_client.h"
#include "fake_renderer.h"
#include "input/drag.h"
#include "input/input_manager.h"
#include "input/seat.h"
#include "loop_test_util.h"
#include "scene/node.h"
#include "scene/scene.h"
#include "scene/surface_node.h"
#include "render/renderer.h"
#include "shell/common/app_launcher.h"
#include "shell/common/count_badge.h"
#include "shell/common/task_manager.h"
#include "shell/dock/dock.h"
#include "shell/dock/dock_icon.h"
#include "shell/dock/dock_presentation.h"
#include "shell/dock/minimized_windows.h"
#include "shell/dock/dock_tooltip.h"
#include "shell/dock/dock_window.h"
#include "shell/osd/level_track.h"
#include "shell/osd/osd.h"
#include "shell/shell.h"
#include "shell/shell_data.h"
#include "shell/shell_host.h"
#include "shell/shell_window.h"
#include "shell_test_util.h"
#include "temporary_directory.h"
#include "ui/drag.h"
#include "ui/embedded_window.h"
#include "ui/label.h"
#include "ui/menu.h"
#include "ui/theme.h"
#include "wm/window.h"
#include "wm/window_manager.h"

using namespace cutefish;

namespace {

input::Timestamp at(int ms)
{
    return input::Timestamp(std::chrono::milliseconds(ms));
}

const base::Rect kOutput(0, 0, 1440, 960);
constexpr int kMenuBar = 32;

class FakeLevels final : public shell::OsdLevels
{
public:
    bool hasSink() const override { return true; }
    double volume() const override { return m_volume; }
    bool muted() const override { return m_muted; }
    void setVolume(double volume) override { m_volume = volume; }
    void setMuted(bool muted) override { m_muted = muted; }
    bool hasMicrophone() const override { return true; }
    double microphoneVolume() const override { return 0.5; }
    bool microphoneMuted() const override { return m_microphoneMuted; }
    void setMicrophoneMuted(bool muted) override { m_microphoneMuted = muted; }
    bool brightnessEnabled() const override { return true; }
    int brightness() const override { return m_brightness; }
    void setBrightness(int value) override { m_brightness = value; }
    int keyboardMaximum() const override { return 3; }
    int keyboardBrightness() const override { return m_keyboard; }
    void setKeyboardBrightness(int value) override { m_keyboard = value; }

    double m_volume = 0.36;
    bool m_muted = false;
    bool m_microphoneMuted = false;
    int m_brightness = 63;
    int m_keyboard = 1;
};

constexpr uint32_t kIconColor = 0xff3366cc;

class DragSourceView final : public ui::View
{
public:
    DragSourceView(std::string mime, std::string data)
        : m_mime(std::move(mime))
        , m_data(std::move(data))
    {
    }

    bool acceptsPointer() const override { return true; }

    std::vector<ui::DropAction> finished;

protected:
    void pointerPress(const ui::PointerEvent &) override
    {
        ui::DragSource source;
        source.mimeTypes = {m_mime};
        source.data = [data = m_data](const std::string &) { return data; };
        source.actions = ui::CopyAction | ui::MoveAction;
        source.icon = ui::Bitmap(base::Size(8, 8), ui::Bitmap::Format::Rgba8888Premultiplied);
        source.icon.fill(kIconColor);
        source.hotSpot = {4, 4};
        source.onFinished = [this](ui::DropAction action) { finished.push_back(action); };
        startDrag(std::move(source));
    }

private:
    std::string m_mime;
    std::string m_data;
};

class ShellComponentsTest : public testing::Test
{
protected:
    scene::Scene scene;
    scene::Node *surfaceContainer = scene.root()->addChild(std::make_unique<scene::Node>("surfaces"));
    compositor::Compositor compositor {surfaceContainer};
    testsupport::FakeRenderer renderer;
    input::Seat seat {&compositor};
    input::InputManager input {&seat};
    wm::WindowManager manager {&compositor, &seat};
    test::TemporaryDirectory directory;
    test::FakeApplications *applications = nullptr;
    test::FakeTaskWindows *windows = nullptr;
    std::unique_ptr<shell::Shell> shell;
    int menuBar = 0;

    void SetUp() override
    {
        shell::setShellDataDirectoryForTesting(CUTEFISH_SOURCE_DIR "/data/shell");
        scene.setSize(kOutput.size());
        manager.setOutputBounds(kOutput);
        manager.setExclusiveZone(&menuBar, wm::ScreenEdge::Top, kMenuBar);
        input.setBounds(kOutput.size());
        input.setEventSink(&manager);
        shell::ShellEnvironment environment {&compositor, &manager, &seat};
        environment.servicesSettings = directory.filePath("services.conf");
        shell = std::make_unique<shell::Shell>(environment);
        auto apps = std::make_unique<test::FakeApplications>();
        applications = apps.get();
        applications->addSimple("files", "Files", "folder");
        applications->addSimple("terminal", "Terminal", "utilities-terminal");
        applications->scan();
        shell->setApplications(std::move(apps));
        auto tasks = std::make_unique<test::FakeTaskWindows>();
        windows = tasks.get();
        shell->setTaskWindows(std::move(tasks));
    }

    void TearDown() override
    {
        shell.reset();
        seat.shutdown();
    }

    void frame() { compositor.updateTextures(renderer); }

    void move(int ms, double x, double y) { input.onPointerMotionAbsolute(at(ms), {x, y}); }

    void click(int ms, double x, double y, uint32_t button)
    {
        move(ms, x, y);
        input.onPointerButton(at(ms), button, true);
        input.onPointerButton(at(ms + 1), button, false);
    }

    static base::PointF centreOf(shell::DockWindow *dock, shell::DockIcon *icon)
    {
        const base::Rect window = dock->window()->geometry();
        const ui::RectF rect = icon->iconRect();
        return base::PointF(window.x() + icon->geometry().x + rect.x + rect.width / 2,
                            window.y() + icon->geometry().y + rect.y + rect.height / 2);
    }

    std::vector<std::string> dockIds(shell::DockWindow *dock)
    {
        std::vector<std::string> ids;
        const shell::DockModel &model = dock->dock().applications();
        for (int row = 0; row < model.count(); ++row)
            ids.push_back(model.at(row).id);
        return ids;
    }

    void beginDrag(int ms, const base::PointF &from, const base::PointF &to)
    {
        move(ms, from.x(), from.y());
        input.onPointerButton(at(ms + 1), BTN_LEFT, true);
        move(ms + 2, from.x() + (to.x() - from.x()) / 2, from.y() + (to.y() - from.y()) / 2);
        test::processPendingEvents();
        move(ms + 3, to.x(), to.y());
    }

    void release(int ms) { input.onPointerButton(at(ms), BTN_LEFT, false); }

    void settleMagnification(shell::DockWindow *dock)
    {
        ASSERT_TRUE(test::runUntil([&] {
            frame();
            return !dock->magnifier().isMoving();
        }));
        frame();
    }

    static bool takesInput(shell::DockWindow *dock, const base::Point &point)
    {
        const auto &region = dock->window()->surface()->inputRegion();
        return region && region->contains(point);
    }

    std::unique_ptr<shell::ShellWindow> sourceWindow(const std::string &mime, const std::string &data,
                                                     DragSourceView **view)
    {
        auto window = std::make_unique<shell::ShellWindow>(shell.get(), wm::WindowRole::Panel);
        auto content = std::make_unique<DragSourceView>(mime, data);
        *view = content.get();
        window->setContentView(std::move(content));
        window->setGeometry(base::Rect(0, 0, 200, kMenuBar));
        window->show();
        frame();
        return window;
    }

    shell::DockWindow *openDock(const std::string &settings)
    {
        directory.write("shell.conf", settings);
        auto dock = std::make_unique<shell::Dock>(nullptr, shell->tasks(), shell->launcher(),
                                                  directory.filePath("shell.conf"),
                                                  std::make_unique<shell::TrashMonitor>(
                                                          directory.filePath("mountinfo"),
                                                          directory.filePath("Trash")));
        shell::Dock *backend = dock.get();
        auto *view = shell->addComponent(std::make_unique<shell::DockWindow>(shell.get(), std::move(dock)));
        EXPECT_TRUE(test::runUntil([backend] {
            return backend->applications().isLoaded() && backend->settings().isReady();
        }));
        frame();
        return view;
    }
};

} // namespace

TEST_F(ShellComponentsTest, TheOsdShowsTopCentreBelowTheBarAndGoes)
{
    auto levels = std::make_unique<FakeLevels>();
    FakeLevels *values = levels.get();
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));
    EXPECT_FALSE(osd->isShown());

    // 4 % steps: 0.36 is step 9, up is 0.40.
    osd->volumeUp();
    ASSERT_TRUE(osd->isShown());
    wm::Window *window = osd->window()->wmWindow();
    ASSERT_NE(nullptr, window);
    EXPECT_EQ(wm::WindowRole::Osd, window->role());
    EXPECT_EQ(wm::FocusPolicy::NoFocus, window->focusPolicy());
    EXPECT_EQ(base::Rect(580, kMenuBar + 6, 280, 54), window->bounds());
    ASSERT_TRUE(osd->window()->surface()->inputRegion());
    EXPECT_TRUE(osd->window()->surface()->inputRegion()->isEmpty());
    EXPECT_NEAR(0.40, values->m_volume, 1e-9);
    EXPECT_NEAR(0.40, osd->track()->position(), 1e-9);
    EXPECT_NEAR(0.40, osd->track()->drawnPosition(), 1e-9);
    EXPECT_EQ(shell::shellDataFile("audio-volume-medium-symbolic.svg"), osd->track()->icon());
    EXPECT_TRUE(osd->window()->surface()->glass().enabled);
    EXPECT_EQ(base::Rect(0, 0, 280, 54), osd->window()->surface()->backgroundBlurRect());
    EXPECT_EQ(18, osd->window()->surface()->backgroundBlurRadius());
    frame();

    osd->toggleMute();
    EXPECT_TRUE(values->m_muted);
    EXPECT_EQ(0, osd->track()->position());
    EXPECT_EQ(shell::shellDataFile("audio-volume-muted-symbolic.svg"), osd->track()->icon());
    osd->volumeDown();
    EXPECT_NEAR(0.40, values->m_volume, 1e-9);

    // Sixteen brightness steps: 63 is step 10, up is 69.
    osd->brightnessUp();
    EXPECT_EQ(shell::Osd::Kind::Brightness, osd->kind());
    EXPECT_EQ(69, values->m_brightness);
    osd->keyboardBrightnessUp();
    EXPECT_EQ(2, values->m_keyboard);
    values->keyboardChangedByFirmware();
    EXPECT_EQ(shell::Osd::Kind::KeyboardBrightness, osd->kind());

    test::runFor(std::chrono::milliseconds(1700));
    EXPECT_FALSE(osd->isShown());
    EXPECT_EQ(nullptr, osd->window()->wmWindow());
}

TEST_F(ShellComponentsTest, TheOsdMovesOnEveryFrameWhileAKeyIsHeld)
{
    auto levels = std::make_unique<FakeLevels>();
    FakeLevels *values = levels.get();
    values->m_brightness = 100;
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));
    osd->brightnessDown();
    frame();

    // A step every other frame, as firmware sends them for a held key.
    double drawn = osd->track()->drawnPosition();
    for (int i = 0; i < 20; ++i) {
        if (i % 2 == 0)
            osd->brightnessDown();
        frame();
        if (osd->track()->position() == 0)
            break;
        EXPECT_LT(osd->track()->drawnPosition(), drawn) << "frame " << i;
        drawn = osd->track()->drawnPosition();
    }

    ASSERT_TRUE(test::runUntil([this, osd] {
        frame();
        return osd->track()->drawnPosition() == osd->track()->position();
    }));
}

TEST_F(ShellComponentsTest, TheOsdVolumeUpKeepsAVolumeAboveNormal)
{
    auto levels = std::make_unique<FakeLevels>();
    FakeLevels *values = levels.get();
    values->m_volume = 1.5;
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));

    osd->volumeUp();
    EXPECT_NEAR(1.5, values->m_volume, 1e-9);
    EXPECT_EQ(1, osd->track()->position());

    osd->volumeDown();
    EXPECT_NEAR(1.48, values->m_volume, 1e-9);

    values->m_volume = 0.98;
    test::runFor(std::chrono::milliseconds(1700));
    osd->volumeUp();
    EXPECT_NEAR(1.0, values->m_volume, 1e-9);
}

TEST_F(ShellComponentsTest, TheOsdServesOrgCutefishOsd)
{
    auto levels = std::make_unique<FakeLevels>();
    FakeLevels *values = levels.get();
    shell::ShellEnvironment environment {&compositor, &manager, &seat,
                                         base::dbus::Connection::session(core::mainLoop())};
    shell.reset();
    shell = std::make_unique<shell::Shell>(environment);
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));
    ASSERT_TRUE(osd->registerService());
    test::DBusTestClient client;
    client.call("org.cutefish.Osd", "/Osd", "org.cutefish.Osd", "brightnessDown");
    EXPECT_EQ(56, values->m_brightness);
    EXPECT_TRUE(osd->isShown());
    client.call("org.cutefish.Osd", "/Osd", "org.cutefish.Osd", "toggleMicrophoneMute");
    EXPECT_TRUE(values->m_microphoneMuted);
    EXPECT_EQ(shell::shellDataFile("microphone-muted.svg"), osd->track()->icon());
}

TEST_F(ShellComponentsTest, TheOsdAndTheDockServeTheirNames)
{
    base::dbus::Connection *bus = base::dbus::Connection::session(core::mainLoop());
    ASSERT_NE(nullptr, bus);

    auto levels = std::make_unique<FakeLevels>();
    FakeLevels *values = levels.get();
    shell::ShellEnvironment environment {&compositor, &manager, &seat, bus};
    environment.servicesSettings = directory.filePath("services.conf");
    shell.reset();
    shell = std::make_unique<shell::Shell>(environment);
    auto apps = std::make_unique<test::FakeApplications>();
    apps->addSimple("files", "Files", "folder");
    apps->scan();
    shell->setApplications(std::move(apps));
    shell->setTaskWindows(std::make_unique<test::FakeTaskWindows>());

    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));
    directory.write("shell.conf", "[Dock]\nPinned=files\n");
    auto dock = std::make_unique<shell::Dock>(bus, shell->tasks(), shell->launcher(), directory.filePath("shell.conf"),
                                              std::make_unique<shell::TrashMonitor>(
                                                      directory.filePath("mountinfo"), directory.filePath("Trash")));
    shell::Dock *dockService = dock.get();
    shell->addComponent(std::make_unique<shell::DockWindow>(shell.get(), std::move(dock)));
    ASSERT_TRUE(test::runUntil([dockService] {
        return dockService->applications().isLoaded() && dockService->settings().isReady();
    }));
    ASSERT_TRUE(osd->registerService());
    ASSERT_TRUE(dockService->registerService());

    test::DBusTestClient client;
    const std::string osdXml = client.introspect("org.cutefish.Osd", "/Osd");
    EXPECT_NE(std::string::npos, osdXml.find("<interface name=\"org.cutefish.Osd\">")) << osdXml;
    EXPECT_NE(std::string::npos, osdXml.find("<method name=\"brightnessUp\">")) << osdXml;
    const std::string dockXml = client.introspect("org.cutefish.Dock", "/Dock");
    EXPECT_NE(std::string::npos, dockXml.find("<interface name=\"org.cutefish.Dock\">")) << dockXml;
    EXPECT_NE(std::string::npos, dockXml.find("<method name=\"setMinimizedArea\">")) << dockXml;
    EXPECT_NE(std::string::npos, dockXml.find("<method name=\"setStyle\">")) << dockXml;
    EXPECT_NE(std::string::npos, dockXml.find("<method name=\"setMinimizeEffect\">")) << dockXml;

    client.call("org.cutefish.Osd", "/Osd", "org.cutefish.Osd", "brightnessUp");
    EXPECT_EQ(69, values->m_brightness);
    EXPECT_TRUE(osd->isShown());
    client.call("org.cutefish.Dock", "/Dock", "org.cutefish.Dock", "setMinimizedArea", false);
    EXPECT_TRUE(test::runUntil([dockService] { return !dockService->settings().minimizedArea(); }));
    client.call("org.cutefish.Dock", "/Dock", "org.cutefish.Dock", "setStyle", int32_t(shell::DockSettings::Docked));
    EXPECT_TRUE(test::runUntil([dockService] {
        return dockService->settings().style() == shell::DockSettings::Docked;
    }));
    client.call("org.cutefish.Dock", "/Dock", "org.cutefish.Dock", "setMinimizeEffect",
                int32_t(shell::DockSettings::Genie));
    EXPECT_TRUE(test::runUntil([dockService] {
        return dockService->settings().minimizeEffect() == shell::DockSettings::Genie;
    }));
}

TEST_F(ShellComponentsTest, TheDockSitsAlongTheBottomOnItsGlassAndReservesItsStrip)
{
    auto *dock = openDock("[Dock]\nPinned=files, terminal\n");
    wm::Window *window = dock->window()->wmWindow();
    ASSERT_NE(nullptr, window);
    EXPECT_EQ(wm::WindowRole::Dock, window->role());
    EXPECT_EQ(wm::FocusPolicy::NoFocus, window->focusPolicy());
    // 86 thick, over the 5 px gap to the edge and 3 past the far side for the bounce.
    EXPECT_EQ(base::Rect(5, 960 - 86 - 5 - 3, 1430, 94), window->bounds());
    EXPECT_EQ(base::Rect(0, kMenuBar, 1440, 960 - kMenuBar - 92), manager.workAreaFor(nullptr));

    // Launchpad and two pins a pitch of 70 each, the divider's 24, then the
    // trash and the two end paddings.
    const int length = 3 * 70 + 24 + 54 + 2 * 16;
    const base::Rect panel = dock->panelRect();
    EXPECT_EQ(length, panel.width());
    EXPECT_EQ(86, panel.height());
    EXPECT_EQ(int(std::floor((1430 - length) / 2.0)), panel.x());
    EXPECT_EQ(3, panel.y());
    EXPECT_EQ(panel.translated(5, 960 - 86 - 5 - 3), dock->primaryGeometry());

    const compositor::Surface *surface = dock->window()->surface();
    EXPECT_EQ(panel, surface->backgroundBlurRect());
    EXPECT_EQ(28, surface->backgroundBlurRadius());
    const render::GlassParams glass = surface->glass();
    EXPECT_TRUE(glass.enabled);
    EXPECT_FLOAT_EQ(1.0f, glass.blurSigma);
    EXPECT_FLOAT_EQ(1.0f, glass.rim);
    EXPECT_FLOAT_EQ(0.0f, glass.chroma);
    EXPECT_FLOAT_EQ(shell::glassFixed(1.3), glass.saturation);
    EXPECT_NEAR(0.6, glass.tintRed, 1.0 / 256);
    EXPECT_NEAR(0.25, glass.tintAlpha, 1.0 / 256);
    render::setOpaqueBackdrop(render::Color {0.9f, 0.9f, 0.9f, 1});
    ui::Theme::setCurrent(ui::Theme::current());
    EXPECT_TRUE(test::runUntil([this, surface] {
        frame();
        return surface->glass().ignoresOpaqueBackdrop;
    }));
    EXPECT_FLOAT_EQ(30.0f, surface->glass().blurSigma);
    EXPECT_NEAR(0.7, surface->glass().tintAlpha, 1.0 / 256);
    EXPECT_NEAR(ui::Theme::current().background.r / 255.0 / 1.06, surface->glass().tintRed, 1.0 / 256);
    EXPECT_NEAR(ui::Theme::current().background.b / 255.0 / 1.06, surface->glass().tintBlue, 1.0 / 256);
    EXPECT_FLOAT_EQ(0.0f, surface->glass().displacement);
    EXPECT_FLOAT_EQ(1.0f, surface->glass().rim);
    render::setOpaqueBackdrop(std::nullopt);
    ui::Theme::setCurrent(ui::Theme::current());
    EXPECT_TRUE(test::runUntil([this, surface] {
        frame();
        return !surface->glass().ignoresOpaqueBackdrop;
    }));
    EXPECT_NEAR(0.25, surface->glass().tintAlpha, 1.0 / 256);
    ASSERT_TRUE(surface->inputRegion());
    EXPECT_TRUE(surface->inputRegion()->contains(base::Point(panel.x() + panel.width() / 2, panel.y() + 2)));
    EXPECT_FALSE(surface->inputRegion()->contains(base::Point(panel.x(), panel.y())));
    EXPECT_FALSE(surface->inputRegion()->contains(base::Point(2, 40)));
    EXPECT_FALSE(surface->inputRegion()->contains(base::Point(panel.x() + panel.width() / 2, panel.y() - 1)));
    EXPECT_TRUE(surface->inputRegion()->contains(base::Point(panel.x(), 92)));
    EXPECT_FALSE(surface->inputRegion()->contains(base::Point(panel.x() - 1, 92)));
    EXPECT_EQ(91.0, dock->icons()[1]->geometry().height);

    const auto icons = dock->icons();
    ASSERT_EQ(4u, icons.size());
    for (size_t i = 1; i + 1 < icons.size(); ++i)
        EXPECT_EQ(70, icons[i]->geometry().x - icons[i - 1]->geometry().x);
    EXPECT_EQ(shell::DockIcon::Kind::Trash, icons.back()->kind());
    EXPECT_EQ(19, dock->divider().y());
    EXPECT_EQ(48, dock->divider().height());
}

TEST_F(ShellComponentsTest, TheDockedStyleSitsFlushOnEachEdgeWithInnerCornersOnly)
{
    auto *dock = openDock("[Dock]\nPinned=files, terminal\nStyle=1\n");
    wm::Window *window = dock->window()->wmWindow();
    ASSERT_NE(nullptr, window);
    const compositor::Surface *surface = dock->window()->surface();

    // Bottom: flush with the screen edge, no edge gap, blur extended below.
    EXPECT_EQ(0, dock->edgeGap());
    EXPECT_EQ(base::Rect(0, 960 - 86 - 3, 1440, 89), window->bounds());
    EXPECT_EQ(base::Rect(0, kMenuBar, 1440, 960 - kMenuBar - 87), manager.workAreaFor(nullptr));
    const base::Rect bottomPanel = dock->panelRect();
    EXPECT_EQ(89, bottomPanel.bottom());
    EXPECT_EQ(20, surface->backgroundBlurRadius());
    const base::Rect bottomBlur = surface->backgroundBlurRect();
    EXPECT_EQ(bottomPanel.left(), bottomBlur.left());
    EXPECT_EQ(bottomPanel.right(), bottomBlur.right());
    EXPECT_EQ(bottomPanel.top(), bottomBlur.top());
    EXPECT_GT(bottomBlur.bottom(), bottomPanel.bottom());

    // Left: flush with the left edge, blur extended past x = 0.
    dock->dock().settings().setDirection(shell::DockSettings::Left);
    EXPECT_EQ(0, window->bounds().x());
    const base::Rect leftPanel = dock->panelRect();
    EXPECT_EQ(0, leftPanel.left());
    const base::Rect leftBlur = surface->backgroundBlurRect();
    EXPECT_LT(leftBlur.left(), 0);
    EXPECT_EQ(leftPanel.right(), leftBlur.right());
    EXPECT_EQ(leftPanel.top(), leftBlur.top());
    EXPECT_EQ(leftPanel.bottom(), leftBlur.bottom());

    // Right: flush with the right edge, blur extended past the right edge.
    dock->dock().settings().setDirection(shell::DockSettings::Right);
    EXPECT_EQ(1440, window->bounds().right());
    const base::Rect rightPanel = dock->panelRect();
    EXPECT_EQ(window->bounds().width(), rightPanel.right());
    const base::Rect rightBlur = surface->backgroundBlurRect();
    EXPECT_EQ(rightPanel.left(), rightBlur.left());
    EXPECT_GT(rightBlur.right(), rightPanel.right());
    EXPECT_EQ(rightPanel.top(), rightBlur.top());
    EXPECT_EQ(rightPanel.bottom(), rightBlur.bottom());

    // Switching back to Floating restores the gap, radius, exact blur rect and
    // work area; switching back to Docked updates the work area again.
    dock->dock().settings().setDirection(shell::DockSettings::Bottom);
    dock->dock().settings().setStyle(shell::DockSettings::Floating);
    EXPECT_EQ(5, dock->edgeGap());
    EXPECT_EQ(28, surface->backgroundBlurRadius());
    EXPECT_EQ(dock->panelRect(), surface->backgroundBlurRect());
    EXPECT_EQ(base::Rect(0, kMenuBar, 1440, 960 - kMenuBar - 92), manager.workAreaFor(nullptr));

    dock->dock().settings().setStyle(shell::DockSettings::Docked);
    EXPECT_EQ(base::Rect(0, kMenuBar, 1440, 960 - kMenuBar - 87), manager.workAreaFor(nullptr));
}

TEST_F(ShellComponentsTest, ALaunchingDockIconBouncesOnceIntoItsRoomWithItsTooltip)
{
    auto *dock = openDock("[Dock]\nPinned=files\n");
    shell::DockIcon *icon = dock->applicationIcon("files");
    ASSERT_NE(nullptr, icon);
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !dock->applicationPresentation()->isRunning();
    }));
    const ui::View *face = nullptr;
    for (const auto &child : icon->children()) {
        if (child->isVisible())
            face = child.get();
    }
    ASSERT_NE(nullptr, face);
    const base::PointF centre = centreOf(dock, icon);
    move(1, centre.x(), centre.y());
    ASSERT_TRUE(dock->tooltip()->isShown());
    shell::ShellWindow *popup =
            shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(dock->tooltip()->window()));
    ASSERT_NE(nullptr, popup);
    const base::Rect tip = popup->geometry();

    const auto started = std::chrono::steady_clock::now();
    icon->bounce();
    double highest = 0;
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        const ui::PointF offset = face->transform().translation;
        EXPECT_EQ(0, offset.x);
        EXPECT_EQ(std::round(offset.y), offset.y);
        EXPECT_EQ(tip.translated(0, int(offset.y)), popup->geometry());
        highest = std::min(highest, offset.y);
        return !icon->isBouncing();
    }));
    EXPECT_GE(std::chrono::steady_clock::now() - started, std::chrono::milliseconds(620));
    EXPECT_NEAR(-19, highest, 1);
    EXPECT_EQ(ui::PointF(), face->transform().translation);
    EXPECT_EQ(tip, popup->geometry());
    EXPECT_GE(icon->geometry().y + icon->iconRect().y + highest, 0);
}

TEST_F(ShellComponentsTest, TheDockFollowsRunningApplicationsAndTakesClicks)
{
    auto *dock = openDock("[Dock]\nPinned=files\n");
    shell::TaskWindow terminal;
    terminal.appId = "terminal";
    terminal.title = "Terminal";
    terminal.pid = 4242;
    const uint64_t id = windows->add(terminal);
    ASSERT_TRUE(test::runUntil([dock] { return dock->applicationIcon("terminal"); }));
    shell::DockIcon *icon = dock->applicationIcon("terminal");
    EXPECT_TRUE(icon->isRunning());
    EXPECT_FALSE(dock->applicationIcon("files")->isRunning());
    bool grew = false;
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        const ui::RectF rect = icon->iconRect();
        const ui::PointF centre = icon->mapToWindow({rect.x + rect.width / 2, rect.y + rect.height / 2});
        for (const auto &child : icon->children()) {
            if (child->transform().scale == 1 || child->transform().scale == 0)
                continue;
            grew = true;
            EXPECT_FALSE(icon->isDotShown());
            const ui::PointF start = child->mapToWindow({0, 0});
            const ui::PointF end = child->mapToWindow({child->geometry().width, child->geometry().height});
            EXPECT_NEAR(centre.x, (start.x + end.x) / 2, 1e-6);
            EXPECT_NEAR(centre.y, (start.y + end.y) / 2, 1e-6);
        }
        return !dock->applicationPresentation()->isRunning();
    }));
    EXPECT_TRUE(grew);
    EXPECT_TRUE(icon->isDotShown());
    test::runFor(std::chrono::milliseconds(400));
    frame();
    EXPECT_FALSE(dock->trailingDivider().isEmpty());

    const base::Rect window = dock->window()->geometry();
    const auto centre = [&](shell::DockIcon *slot) {
        const ui::RectF rect = slot->iconRect();
        return base::PointF(window.x() + slot->geometry().x + rect.x + rect.width / 2,
                            window.y() + slot->geometry().y + rect.y + rect.height / 2);
    };
    const base::PointF terminalCentre = centre(icon);
    move(1, terminalCentre.x(), terminalCentre.y());
    ASSERT_TRUE(dock->tooltip()->isShown());
    EXPECT_EQ("Terminal", dock->tooltip()->text());
    const auto tip = [&] {
        return shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(dock->tooltip()->window()));
    };
    shell::ShellWindow *popup = tip();
    ASSERT_NE(nullptr, popup);
    const base::Rect terminalTip = popup->geometry();
    const base::PointF filesCentre = centre(dock->applicationIcon("files"));
    move(2, filesCentre.x(), filesCentre.y());
    EXPECT_EQ("Files", dock->tooltip()->text());
    EXPECT_EQ(popup, tip());
    const base::Rect filesTip = popup->geometry();
    EXPECT_NE(terminalTip.x(), filesTip.x());
    EXPECT_NEAR(filesCentre.x(), filesTip.x() + filesTip.width() / 2.0, 1);
    EXPECT_NEAR(terminalCentre.x(), terminalTip.x() + terminalTip.width() / 2.0, 1);
    EXPECT_LT(filesTip.width(), 120);
    EXPECT_LT(filesTip.y() + filesTip.height(), window.y() + dock->panelRect().y());

    click(3, terminalCentre.x(), terminalCentre.y(), BTN_LEFT);
    ASSERT_FALSE(windows->requests.empty());
    EXPECT_EQ("activate " + std::to_string(id), windows->requests.back());

    click(4, terminalCentre.x(), terminalCentre.y(), BTN_RIGHT);
    ui::Menu *menu = dock->openMenu();
    ASSERT_NE(nullptr, menu);
    EXPECT_FALSE(dock->tooltip()->isShown());
    EXPECT_TRUE(icon->isDimmed());
    menu->close();
    EXPECT_FALSE(icon->isDimmed());

    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !dock->applicationPresentation()->isRunning();
    }));
    const ui::RectF leavingAt = icon->geometry();
    const double leavingScale = icon->presentationScale();
    windows->remove(id);
    bool faded = false;
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        if (shell::DockIcon *leaving = dock->applicationIcon("terminal")) {
            EXPECT_EQ(leavingAt, leaving->geometry());
            EXPECT_EQ(leavingScale, leaving->presentationScale());
            EXPECT_EQ(leaving, leaving->parent()->children().back().get());
            EXPECT_EQ(window, dock->window()->geometry());
            faded = faded || (leaving->presentationOpacity() > 0 && leaving->presentationOpacity() < 1);
        }
        return !dock->applicationIcon("terminal");
    }));
    EXPECT_TRUE(faded);
}

TEST_F(ShellComponentsTest, AnApplicationsCountSitsOnItsIconsCorner)
{
    namespace dbus = base::dbus;
    dbus::Connection *bus = dbus::Connection::session(core::mainLoop());
    ASSERT_NE(nullptr, bus);
    shell::ShellEnvironment environment {&compositor, &manager, &seat, bus};
    environment.servicesSettings = directory.filePath("services.conf");
    shell.reset();
    shell = std::make_unique<shell::Shell>(environment);
    auto apps = std::make_unique<test::FakeApplications>();
    apps->addSimple("files", "Files", "folder");
    apps->addSimple("terminal", "Terminal", "utilities-terminal");
    apps->scan();
    shell->setApplications(std::move(apps));
    shell->setTaskWindows(std::make_unique<test::FakeTaskWindows>());
    auto *dock = openDock("[Dock]\nPinned=files, terminal\n");
    test::roundTrip(bus);
    shell::DockIcon *files = dock->applicationIcon("files");
    ASSERT_NE(nullptr, files);
    EXPECT_EQ(nullptr, files->countBadge());

    test::DBusTestClient client;
    client.sendLauncherEntry("application://files.desktop",
                             dbus::VariantMap {{"count", dbus::Variant(int64_t(7))},
                                               {"count-visible", dbus::Variant(true)}});
    ASSERT_TRUE(test::runUntil([files] { return files->countBadge() && files->countBadge()->isVisible(); }));
    shell::CountBadge *badge = files->countBadge();
    EXPECT_EQ("7", badge->text());
    EXPECT_EQ(nullptr, dock->applicationIcon("terminal")->countBadge());
    const ui::RectF icon = files->iconRect();
    EXPECT_EQ(ui::RectF(icon.x + icon.width + 4 - 18, icon.y - 4, 18, 18), badge->geometry());
    frame();

    client.sendLauncherEntry("application://files.desktop", dbus::VariantMap {{"count", dbus::Variant(int64_t(42))}});
    ASSERT_TRUE(test::runUntil([badge] { return badge->count() == 42; }));
    EXPECT_EQ("42", badge->text());
    const double twoDigits = badge->geometry().width;
    EXPECT_GT(twoDigits, 18);
    EXPECT_EQ(18, badge->geometry().height);
    EXPECT_EQ(icon.x + icon.width + 4, badge->geometry().right());
    client.sendLauncherEntry("application://files.desktop", dbus::VariantMap {{"count", dbus::Variant(int64_t(120))}});
    ASSERT_TRUE(test::runUntil([badge] { return badge->count() == 120; }));
    EXPECT_EQ("99+", badge->text());
    EXPECT_GT(badge->geometry().width, twoDigits);
    EXPECT_EQ(icon.x + icon.width + 4, badge->geometry().right());
    frame();

    client.sendLauncherEntry("application://files.desktop",
                             dbus::VariantMap {{"count-visible", dbus::Variant(false)}});
    ASSERT_TRUE(test::runUntil([badge] { return !badge->isVisible(); }));
}

TEST_F(ShellComponentsTest, ADismissedMenuGivesTheTooltipBack)
{
    auto *dock = openDock("[Dock]\nPinned=files, terminal\n");
    const base::Rect window = dock->window()->geometry();
    const auto centre = [&](shell::DockIcon *slot) {
        const ui::RectF rect = slot->iconRect();
        return base::PointF(window.x() + slot->geometry().x + rect.x + rect.width / 2,
                            window.y() + slot->geometry().y + rect.y + rect.height / 2);
    };
    const base::PointF files = centre(dock->applicationIcon("files"));
    const base::PointF terminal = centre(dock->applicationIcon("terminal"));
    for (int round = 0; round < 2; ++round) {
        const int t = 100 * round;
        click(t + 1, files.x(), files.y(), BTN_RIGHT);
        ASSERT_NE(nullptr, dock->openMenu());
        frame();
        if (round == 0) {
            input.onKey(at(t + 5), KEY_ESC, true);
            input.onKey(at(t + 6), KEY_ESC, false);
        } else {
            click(t + 5, 700, 300, BTN_LEFT);
        }
        test::processPendingEvents();
        frame();
        EXPECT_EQ(nullptr, dock->openMenu()) << round;
        EXPECT_FALSE(dock->applicationIcon("files")->isDimmed()) << round;
        move(t + 10, 700, 300);
        move(t + 11, terminal.x(), terminal.y());
        EXPECT_TRUE(dock->tooltip()->isShown()) << round;
        EXPECT_EQ("Terminal", dock->tooltip()->text()) << round;
    }
}

TEST_F(ShellComponentsTest, TheDockMagnifiesUnderThePointerAndKeepsItsRestGeometry)
{
    auto *dock = openDock("[Dock]\nPinned=files, terminal\nMagnifiedIconSize=96\n");
    shell::TaskWindow terminal;
    terminal.appId = "terminal";
    terminal.title = "Terminal";
    terminal.pid = 4242;
    const uint64_t id = windows->add(terminal);
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return dock->applicationIcon("terminal")->isRunning() && !dock->applicationPresentation()->isRunning();
    }));
    frame();

    wm::Window *window = dock->window()->wmWindow();
    const int across = 16 + 128 + 19 + 5;
    EXPECT_EQ(base::Rect(0, 960 - across, 1440, across), window->bounds());
    EXPECT_EQ(86 + 3 + 5, window->edgeReach());
    EXPECT_EQ(base::Rect(0, kMenuBar, 1440, 960 - kMenuBar - 92), manager.workAreaFor(nullptr));

    const base::Rect rest = dock->panelRect();
    const base::Rect primary = dock->primaryGeometry();
    const base::Rect target = dock->minimizeTarget(id);
    ASSERT_FALSE(target.isEmpty());
    EXPECT_EQ(rest, dock->drawnPanelRect());
    const base::Region idle = *dock->window()->surface()->inputRegion();
    const auto icons = dock->icons();
    std::vector<ui::RectF> slots;
    std::vector<ui::RectF> rects;
    for (shell::DockIcon *icon : icons) {
        slots.push_back(icon->geometry());
        rects.push_back(icon->iconRect());
        EXPECT_EQ(1, icon->magnification());
    }
    shell::DockIcon *files = dock->applicationIcon("files");
    const base::PointF centre = centreOf(dock, files);
    const base::Rect bounds = window->bounds();
    const int above = rest.y() - 20;
    EXPECT_FALSE(takesInput(dock, {int(centre.x()) - bounds.x(), above}));
    EXPECT_TRUE(takesInput(dock, {int(centre.x()) - bounds.x(), rest.y() + 2}));

    move(1, centre.x(), centre.y());
    settleMagnification(dock);
    ASSERT_TRUE(dock->magnifier().isTracking());
    EXPECT_EQ(1, dock->magnifier().amount());

    const ui::RectF magnified = files->magnifiedIconRect();
    EXPECT_NEAR(96, magnified.width, 1e-6);
    EXPECT_NEAR(centre.x(), bounds.x() + files->geometry().x + magnified.x + magnified.width / 2, 1e-6);
    EXPECT_NEAR(slots[1].y + rects[1].bottom(), files->geometry().y + magnified.bottom(), 1e-6);
    shell::DockIcon *launchpad = icons[0];
    shell::DockIcon *terminalIcon = dock->applicationIcon("terminal");
    EXPECT_GT(launchpad->magnification(), 1);
    EXPECT_LT(launchpad->magnification(), files->magnification());
    EXPECT_GT(terminalIcon->magnification(), 1);
    EXPECT_LT(terminalIcon->magnification(), files->magnification());
    EXPECT_LT(dock->trashIcon()->magnification(), terminalIcon->magnification());
    const auto drawnIcon = [](shell::DockIcon *icon) {
        const ui::RectF rect = icon->magnifiedIconRect();
        return ui::RectF {icon->geometry().x + rect.x, icon->geometry().y + rect.y, rect.width, rect.height};
    };
    const double restGap = (slots[2].x + rects[2].x) - (slots[1].x + rects[1].right());
    EXPECT_EQ(16, restGap);
    for (size_t i = 1; i < 3; ++i)
        EXPECT_NEAR(restGap, drawnIcon(icons[i]).x - drawnIcon(icons[i - 1]).right(), 1e-9) << i;
    for (size_t i = 1; i < 3; ++i)
        EXPECT_NEAR(icons[i - 1]->geometry().x + icons[i - 1]->geometry().width, icons[i]->geometry().x, 1e-9);
    EXPECT_EQ(slots[1].y, files->geometry().y);

    const base::Rect drawn = dock->drawnPanelRect();
    EXPECT_LT(drawn.x(), rest.x());
    EXPECT_GT(drawn.right(), rest.right());
    EXPECT_EQ(rest.y(), drawn.y());
    EXPECT_EQ(rest.height(), drawn.height());
    EXPECT_EQ(drawn, dock->window()->surface()->backgroundBlurRect());
    EXPECT_NEAR(slots[0].x - rest.x(), launchpad->geometry().x - drawn.x(), 0.5);
    EXPECT_NEAR(rest.right() - slots.back().right(), drawn.right() - icons.back()->geometry().right(), 0.5);

    EXPECT_EQ(rest, dock->panelRect());
    EXPECT_EQ(primary, dock->primaryGeometry());
    // A minimize aims at its slot as drawn, so it follows the magnification.
    const base::Rect magnifiedTarget = dock->minimizeTarget(id);
    EXPECT_GT(magnifiedTarget.width(), target.width());
    EXPECT_GT(magnifiedTarget.height(), target.height());
    EXPECT_EQ(magnifiedTarget.bottom(), target.bottom());
    EXPECT_EQ(base::Rect(0, kMenuBar, 1440, 960 - kMenuBar - 92), manager.workAreaFor(nullptr));

    EXPECT_TRUE(takesInput(dock, {int(centre.x()) - bounds.x(), above}));
    EXPECT_EQ(rest.y() - (96 - 54), dock->window()->surface()->inputRegion()->boundingRect().y());

    ASSERT_TRUE(dock->tooltip()->isShown());
    shell::ShellWindow *tip = shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(dock->tooltip()->window()));
    ASSERT_NE(nullptr, tip);
    EXPECT_LE(tip->geometry().bottom(), bounds.y() + files->geometry().y + magnified.y);
    const int tipBottom = tip->geometry().bottom();
    move(2, centre.x() + 20, centre.y());
    settleMagnification(dock);
    EXPECT_LT(files->magnifiedIconRect().width, 96);
    EXPECT_EQ(tipBottom, tip->geometry().bottom());
    move(3, centre.x(), centre.y());
    settleMagnification(dock);
    for (const auto &child : files->children()) {
        if (child->isVisible())
            EXPECT_NE(1, child->transform().scale);
    }

    move(2, centre.x(), bounds.y() + above);
    frame();
    EXPECT_TRUE(dock->magnifier().isTracking());
    move(3, centre.x(), bounds.y() + rest.y() - 60);
    EXPECT_FALSE(dock->magnifier().isTracking());
    settleMagnification(dock);
    EXPECT_EQ(0, dock->magnifier().amount());
    EXPECT_EQ(idle, *dock->window()->surface()->inputRegion());
    EXPECT_EQ(rest, dock->drawnPanelRect());
    EXPECT_EQ(rest, dock->window()->surface()->backgroundBlurRect());
    for (size_t i = 0; i < icons.size(); ++i) {
        EXPECT_EQ(slots[i], icons[i]->geometry()) << i;
        EXPECT_EQ(rects[i], icons[i]->iconRect()) << i;
        EXPECT_EQ(1, icons[i]->magnification()) << i;
    }

    move(4, bounds.x() + rest.x() + 2, centre.y());
    settleMagnification(dock);
    ASSERT_TRUE(dock->magnifier().isTracking());
    EXPECT_EQ(rest.x(), dock->drawnPanelRect().x());
    EXPECT_GT(dock->drawnPanelRect().right(), rest.right());
    EXPECT_NEAR(slots[0].x, launchpad->geometry().x, 1e-9);
    EXPECT_GT(launchpad->magnification(), files->magnification());
    move(5, centre.x(), bounds.y() + rest.y() - 60);
    settleMagnification(dock);
    EXPECT_EQ(rest, dock->drawnPanelRect());

    move(6, centre.x(), bounds.y() + above);
    frame();
    EXPECT_FALSE(dock->magnifier().isTracking());
    move(7, centre.x(), centre.y());
    EXPECT_TRUE(dock->magnifier().isTracking());
}

TEST_F(ShellComponentsTest, MagnifiedIconsKeepTheRestGapAndFarIconsStayAsTheyAre)
{
    for (const char *name : {"a", "b", "c", "d", "e"})
        applications->addSimple(name, name, "folder");
    applications->scan();
    auto *dock = openDock("[Dock]\nPinned=files, terminal, a, b, c, d, e\nMagnifiedIconSize=96\n");
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !dock->applicationPresentation()->isRunning();
    }));
    const auto icons = dock->icons();
    ASSERT_EQ(9u, icons.size());
    const auto drawnIcon = [](shell::DockIcon *icon) {
        const ui::RectF rect = icon->magnifiedIconRect();
        return ui::RectF {icon->geometry().x + rect.x, icon->geometry().y + rect.y, rect.width, rect.height};
    };
    std::vector<ui::RectF> rest;
    for (shell::DockIcon *icon : icons)
        rest.push_back(drawnIcon(icon));
    const double restGap = rest[1].x - rest[0].right();

    const base::PointF centre = centreOf(dock, icons[2]);
    move(1, centre.x(), centre.y());
    settleMagnification(dock);
    ASSERT_EQ(1, dock->magnifier().amount());
    EXPECT_NEAR(96, icons[2]->magnifiedIconRect().width, 1e-6);
    for (size_t i = 1; i < 8; ++i)
        EXPECT_NEAR(restGap, drawnIcon(icons[i]).x - drawnIcon(icons[i - 1]).right(), 1e-9) << i;
    for (size_t i = 6; i < icons.size(); ++i) {
        EXPECT_EQ(1, icons[i]->magnification()) << i;
        EXPECT_EQ(rest[i].width, drawnIcon(icons[i]).width) << i;
    }
}

TEST_F(ShellComponentsTest, AFullDockKeepsRoomAtItsEndsAndRunsOffMagnifiedMidRow)
{
    std::string pins = "files, terminal";
    for (int i = 0; i < 20; ++i) {
        const std::string id = "app" + std::to_string(i);
        applications->addSimple(id, id, "folder");
        pins += ", " + id;
    }
    applications->scan();
    auto *dock = openDock("[Dock]\nPinned=" + pins + "\nMagnifiedIconSize=0\n");
    const auto settle = [&] {
        ASSERT_TRUE(test::runUntil([&] {
            frame();
            return !dock->applicationPresentation()->isRunning();
        }));
    };
    settle();
    const auto icons = dock->icons();
    ASSERT_EQ(24u, icons.size());
    const double size = icons[1]->iconRect().width;
    EXPECT_LT(size, 54);
    const base::Rect primary = dock->primaryGeometry();
    const double pitch = icons[2]->restGeometry().x - icons[1]->restGeometry().x;
    EXPECT_GE(primary.x() - kOutput.x(), shell::DockMetrics::kEndRoomSlots * pitch);
    EXPECT_GE(kOutput.right() - primary.right(), shell::DockMetrics::kEndRoomSlots * pitch);
    for (const int magnified : {64, 96, 128, int(2 * size)}) {
        dock->dock().settings().setMagnifiedIconSize(magnified);
        settle();
        EXPECT_EQ(size, icons[1]->iconRect().width) << magnified;
        EXPECT_EQ(primary, dock->primaryGeometry()) << magnified;
    }

    const base::Rect bounds = dock->window()->geometry();
    const double length = bounds.width();
    const double y = centreOf(dock, icons[1]).y();
    const auto drawnStart = [&](shell::DockIcon *icon) {
        return icon->geometry().x + icon->magnifiedIconRect().x;
    };
    const auto drawnEnd = [&](shell::DockIcon *icon) {
        return drawnStart(icon) + icon->magnifiedIconRect().width;
    };

    int t = 1;
    for (shell::DockIcon *icon : {icons.front(), icons.back()}) {
        const ui::RectF slot = icon->restGeometry();
        for (const double along : {slot.x + 0.5, slot.x + slot.width / 2, slot.x + slot.width - 0.5}) {
            move(t++, bounds.x() + along, y);
            settleMagnification(dock);
            ASSERT_TRUE(dock->magnifier().isTracking());
            EXPECT_GT(icon->magnification(), 1) << along;
            EXPECT_GE(drawnStart(icon), 0) << along;
            EXPECT_LE(drawnEnd(icon), length) << along;
        }
    }

    dock->dock().settings().setMagnifiedIconSize(128);
    settle();
    const double middle = icons[12]->restGeometry().x + icons[12]->restGeometry().width / 2;
    move(t++, bounds.x() + middle, y);
    settleMagnification(dock);
    ASSERT_EQ(1, dock->magnifier().amount());
    EXPECT_NEAR(128, icons[12]->magnifiedIconRect().width, 1e-6);
    EXPECT_LT(drawnStart(icons.front()), 0);
    EXPECT_GT(drawnEnd(icons.back()), length);
    EXPECT_LE(dock->drawnPanelRect().x(), 0);
    EXPECT_GE(dock->drawnPanelRect().right(), length);
}

TEST_F(ShellComponentsTest, AFullDockStaysPutWhileTheSizeSettingChangesNothingFitted)
{
    compositor.setOutputScale(*compositor::OutputScale::fromNumerator(210));
    shell.reset();
    shell::ShellEnvironment environment {&compositor, &manager, &seat};
    environment.servicesSettings = directory.filePath("services.conf");
    shell = std::make_unique<shell::Shell>(environment);
    auto apps = std::make_unique<test::FakeApplications>();
    apps->addSimple("files", "Files", "folder");
    apps->addSimple("terminal", "Terminal", "utilities-terminal");
    std::string pins = "files, terminal";
    for (int i = 0; i < 20; ++i) {
        const std::string id = "app" + std::to_string(i);
        apps->addSimple(id, id, "folder");
        pins += ", " + id;
    }
    apps->scan();
    shell->setApplications(std::move(apps));
    shell->setTaskWindows(std::make_unique<test::FakeTaskWindows>());
    auto *dock = openDock("[Dock]\nPinned=" + pins + "\nIconSize=60\nMagnifiedIconSize=104\n");
    const auto settle = [&] {
        ASSERT_TRUE(test::runUntil([&] {
            frame();
            return !dock->applicationPresentation()->isRunning();
        }));
    };
    settle();
    ASSERT_EQ(1.75, dock->window()->scale());
    const base::Rect window = dock->window()->geometry();
    const base::Rect panel = dock->panelRect();
    const base::Rect drawn = dock->drawnPanelRect();
    const base::Region region = *dock->window()->surface()->inputRegion();
    const auto icons = dock->icons();
    std::vector<ui::RectF> slots;
    std::vector<ui::RectF> rects;
    for (shell::DockIcon *icon : icons) {
        slots.push_back(icon->geometry());
        rects.push_back(icon->iconRect());
    }
    ASSERT_LT(rects[1].width, 60);
    const auto unchanged = [&](const std::string &step) {
        EXPECT_EQ(window, dock->window()->geometry()) << step;
        EXPECT_EQ(panel, dock->panelRect()) << step;
        EXPECT_EQ(drawn, dock->drawnPanelRect()) << step;
        EXPECT_EQ(region, *dock->window()->surface()->inputRegion()) << step;
        for (size_t i = 0; i < icons.size(); ++i) {
            EXPECT_EQ(slots[i], icons[i]->geometry()) << step << " " << i;
            EXPECT_EQ(rects[i], icons[i]->iconRect()) << step << " " << i;
        }
    };
    for (const int size : {70, 98, 99, 101, 102, 103, 104, 105, 108, 120}) {
        dock->dock().settings().setIconSize(size);
        settle();
        unchanged("size " + std::to_string(size));
    }
    for (const int size : {103, 102, 105, 104, 64, 101, 128, 104}) {
        dock->dock().settings().setMagnifiedIconSize(size);
        settle();
        unchanged("magnified " + std::to_string(size));
    }
    dock->dock().settings().setMagnifiedIconSize(500);
    EXPECT_EQ(shell::DockSettings::kLargestMagnifiedIconSize, dock->dock().settings().magnifiedIconSize());

    const auto fraction = [](double logical) {
        const double device = logical * 1.75;
        return device - std::floor(device);
    };
    const auto onScreen = [&](shell::DockIcon *icon) {
        const base::Rect at = dock->window()->geometry();
        const ui::RectF rect = icon->iconRect();
        return ui::RectF {at.x() + icon->geometry().x + rect.x, at.y() + icon->geometry().y + rect.y, rect.width,
                          rect.height};
    };
    std::vector<ui::RectF> placed;
    for (shell::DockIcon *icon : icons)
        placed.push_back(onScreen(icon));
    const base::Rect primary = dock->primaryGeometry();
    for (const int size : {0, 104, 0, 96}) {
        dock->dock().settings().setMagnifiedIconSize(size);
        settle();
        const base::Rect at = dock->window()->geometry();
        EXPECT_EQ(fraction(window.x()), fraction(at.x())) << size;
        EXPECT_EQ(fraction(window.y()), fraction(at.y())) << size;
        EXPECT_EQ(primary, dock->primaryGeometry()) << size;
        for (size_t i = 0; i < icons.size(); ++i)
            EXPECT_EQ(placed[i], onScreen(icons[i])) << size << " " << i;
    }
}

TEST_F(ShellComponentsTest, AShortDockKeepsItsSizeWithMagnification)
{
    auto *dock = openDock("[Dock]\nPinned=files, terminal\nMagnifiedIconSize=0\n");
    const base::Rect primary = dock->primaryGeometry();
    dock->dock().settings().setMagnifiedIconSize(96);
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !dock->applicationPresentation()->isRunning();
    }));
    EXPECT_EQ(54, dock->icons()[1]->iconRect().width);
    EXPECT_EQ(primary, dock->primaryGeometry());
}

TEST_F(ShellComponentsTest, AnOpenMenuHoldsTheMagnification)
{
    auto *dock = openDock("[Dock]\nPinned=files, terminal\nMagnifiedIconSize=96\n");
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !dock->applicationPresentation()->isRunning();
    }));
    shell::DockIcon *files = dock->applicationIcon("files");
    shell::DockIcon *terminal = dock->applicationIcon("terminal");
    const base::PointF filesCentre = centreOf(dock, files);
    const base::PointF terminalCentre = centreOf(dock, terminal);
    const base::Rect bounds = dock->window()->geometry();
    const int above = dock->panelRect().y() - 20;

    for (int round = 0; round < 2; ++round) {
        const int t = 100 * round;
        move(t + 1, filesCentre.x(), filesCentre.y());
        settleMagnification(dock);
        const ui::RectF slot = files->geometry();
        const ui::RectF magnified = files->magnifiedIconRect();
        const base::Rect drawn = dock->drawnPanelRect();
        click(t + 2, filesCentre.x(), filesCentre.y(), BTN_RIGHT);
        ui::Menu *menu = dock->openMenu();
        ASSERT_NE(nullptr, menu) << round;
        EXPECT_TRUE(dock->magnifier().isHeld());
        shell::ShellWindow *popup = shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(menu->window()));
        ASSERT_NE(nullptr, popup);
        frame();
        EXPECT_LE(popup->geometry().bottom(), bounds.y() + slot.y + magnified.y);

        move(t + 3, round == 0 ? 700 : terminalCentre.x(), round == 0 ? 300 : terminalCentre.y());
        for (int i = 0; i < 20; ++i) {
            frame();
            test::runFor(std::chrono::milliseconds(16));
        }
        EXPECT_EQ(1, dock->magnifier().amount());
        EXPECT_EQ(slot, files->geometry());
        EXPECT_EQ(magnified, files->magnifiedIconRect());
        EXPECT_EQ(drawn, dock->drawnPanelRect());
        EXPECT_TRUE(takesInput(dock, {int(filesCentre.x()) - bounds.x(), above}));

        menu->close();
        EXPECT_FALSE(dock->magnifier().isHeld());
        settleMagnification(dock);
        if (round == 0) {
            EXPECT_FALSE(dock->magnifier().isTracking());
            EXPECT_EQ(0, dock->magnifier().amount());
            EXPECT_EQ(1, files->magnification());
            EXPECT_FALSE(takesInput(dock, {int(filesCentre.x()) - bounds.x(), above}));
        } else {
            EXPECT_TRUE(dock->magnifier().isTracking());
            EXPECT_EQ(1, dock->magnifier().amount());
            EXPECT_NEAR(96, terminal->magnifiedIconRect().width, 1e-6);
            EXPECT_NEAR(terminalCentre.x() - bounds.x(), dock->magnifier().focus(), 1e-9);
        }
    }
}

TEST_F(ShellComponentsTest, WithoutMagnificationHoveringChangesNothing)
{
    auto *dock = openDock("[Dock]\nPinned=files, terminal\n");
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !dock->applicationPresentation()->isRunning();
    }));
    EXPECT_EQ(0, dock->window()->wmWindow()->edgeReach());
    const base::Region region = *dock->window()->surface()->inputRegion();
    const auto icons = dock->icons();
    std::vector<ui::RectF> slots;
    for (shell::DockIcon *icon : icons)
        slots.push_back(icon->geometry());
    const base::PointF files = centreOf(dock, dock->applicationIcon("files"));
    move(1, files.x(), files.y());
    frame();
    EXPECT_FALSE(dock->magnifier().isTracking());
    EXPECT_FALSE(dock->magnifier().isMoving());
    EXPECT_EQ(region, *dock->window()->surface()->inputRegion());
    EXPECT_EQ(dock->panelRect(), dock->drawnPanelRect());
    for (size_t i = 0; i < icons.size(); ++i) {
        EXPECT_EQ(slots[i], icons[i]->geometry()) << i;
        EXPECT_EQ(1, icons[i]->magnification()) << i;
    }
}

TEST_F(ShellComponentsTest, ADraggedIconMovesAmongThePinsAndOffTheDockUnpins)
{
    auto *dock = openDock("[Dock]\nPinned=files, terminal\n");
    input::DragController *drag = seat.drag();
    const base::PointF files = centreOf(dock, dock->applicationIcon("files"));
    const base::PointF terminal = centreOf(dock, dock->applicationIcon("terminal"));
    beginDrag(1, centreOf(dock, dock->applicationIcon(shell::DockModel::kLaunchpadId)), {files.x(), files.y() - 40});
    EXPECT_FALSE(drag->active());
    release(5);

    beginDrag(10, terminal, {terminal.x(), terminal.y() - 30});
    ASSERT_TRUE(drag->active());
    EXPECT_EQ(dock->window()->surface(), drag->origin());
    shell::DockIcon *icon = dock->applicationIcon("terminal");
    EXPECT_TRUE(icon->isDragHidden());
    EXPECT_FALSE(icon->isDimmed());
    shell::DockPresentation *presentation = dock->applicationPresentation();
    EXPECT_TRUE(presentation->isDragging());
    EXPECT_EQ(2, presentation->removedRow());
    move(20, files.x() - 20, files.y());
    EXPECT_TRUE(test::runUntil([&] { return presentation->placeholder() == 1; }));
    EXPECT_TRUE(presentation->placeholderPinned());
    EXPECT_TRUE(drag->targetAcceptsDrop());
    release(21);
    EXPECT_FALSE(drag->busy());
    EXPECT_EQ(dockIds(dock), (std::vector<std::string>{shell::DockModel::kLaunchpadId, "terminal", "files"}));
    EXPECT_FALSE(presentation->isDragging());
    EXPECT_FALSE(icon->isDragHidden());

    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !presentation->isRunning();
    }));
    const base::PointF moved = centreOf(dock, dock->applicationIcon("files"));
    beginDrag(30, moved, {moved.x(), moved.y() - 60});
    ASSERT_TRUE(drag->active());
    move(40, moved.x(), moved.y() - 200);
    release(41);
    EXPECT_FALSE(drag->busy());
    EXPECT_EQ(dockIds(dock), (std::vector<std::string>{shell::DockModel::kLaunchpadId, "terminal"}));
}

TEST_F(ShellComponentsTest, AnIconThatFinishedLeavingIsAnnouncedOnTheFrameThatDropsIt)
{
    class Presentation : public shell::DockPresentation
    {
    public:
        using shell::DockPresentation::DockPresentation;
        using shell::DockPresentation::tick;
    };

    auto *dock = openDock("[Dock]\nPinned=files\n");
    Presentation presentation(dock->window()->window());
    presentation.setKeys({"files", "terminal"});
    presentation.setAnimationsEnabled(true);
    int changes = 0;
    presentation.onChanged = [&] { ++changes; };
    presentation.setKeys({"files"});
    ASSERT_EQ(2u, presentation.entries().size());

    // The quintic ease reaches its end a fraction of a millisecond early, so the last
    // frame moves nothing.
    const auto ns = [](double ms) { return uint64_t(ms * 1e6); };
    const double start = 1000 - shell::DockPresentation::kFrameIntervalMs;
    presentation.tick(ns(1000));
    presentation.tick(ns(start + shell::DockPresentation::kDurationMs - 0.0001));
    ASSERT_EQ(2u, presentation.entries().size());
    const int before = changes;
    presentation.tick(ns(start + shell::DockPresentation::kDurationMs + 1));
    EXPECT_EQ(1u, presentation.entries().size());
    EXPECT_EQ(before + 1, changes);
}

TEST_F(ShellComponentsTest, ALeavingIconFadesWhereItIs)
{
    class Presentation : public shell::DockPresentation
    {
    public:
        using shell::DockPresentation::DockPresentation;
        using shell::DockPresentation::tick;
    };

    auto *dock = openDock("[Dock]\nPinned=files\n");
    Presentation presentation(dock->window()->window());
    presentation.setKeys({"files", "terminal", "editor"});
    presentation.setAnimationsEnabled(true);
    const auto ns = [](double ms) { return uint64_t(ms * 1e6); };
    const auto entry = [&](const std::string &key) {
        for (const shell::DockPresentation::Entry &e : presentation.entries()) {
            if (e.key == key)
                return e;
        }
        return shell::DockPresentation::Entry {};
    };

    presentation.setKeys({"files", "editor"});
    const double terminalAt = presentation.position(entry("terminal"));
    presentation.tick(ns(1000));
    const double halfway = 1000 + shell::DockPresentation::kDurationMs / 2;
    presentation.tick(ns(halfway));
    EXPECT_EQ(terminalAt, presentation.position(entry("terminal")));
    EXPECT_GT(presentation.appearance(entry("terminal")), 0);
    EXPECT_LT(presentation.appearance(entry("terminal")), 1);
    EXPECT_LT(presentation.length(), 3 * 70);
    EXPECT_LT(presentation.position(entry("editor")), 2 * 70);
    presentation.tick(ns(1000 + shell::DockPresentation::kDurationMs));
    EXPECT_EQ(2u, presentation.entries().size());
}

TEST_F(ShellComponentsTest, ANewIconGrowsAndFadesInShortlyAfterItsSlotStartsOpening)
{
    class Presentation : public shell::DockPresentation
    {
    public:
        using shell::DockPresentation::DockPresentation;
        using shell::DockPresentation::tick;
    };

    auto *dock = openDock("[Dock]\nPinned=files\n");
    Presentation presentation(dock->window()->window());
    presentation.setKeys({"files", "editor"});
    presentation.setAnimationsEnabled(true);
    presentation.setOpensForNewIcons(true);
    const auto ns = [](double ms) { return uint64_t(ms * 1e6); };
    const auto entry = [&](const std::string &key) {
        for (const shell::DockPresentation::Entry &e : presentation.entries()) {
            if (e.key == key)
                return e;
        }
        return shell::DockPresentation::Entry {};
    };

    presentation.setKeys({"files", "editor", "terminal"});
    const double start = 1000 - shell::DockPresentation::kFrameIntervalMs;
    const double reveal = start + shell::DockPresentation::kRevealDelayMs;
    presentation.tick(ns(1000));
    presentation.tick(ns(reveal - 1));
    EXPECT_EQ(0, presentation.appearance(entry("terminal")));
    EXPECT_EQ(0, presentation.iconScale(entry("terminal")));
    EXPECT_GT(presentation.length(), 2 * 70);

    double last = 0;
    for (double ms = 1000.0 / 60; ms < shell::DockPresentation::kRevealDurationMs - 10; ms += 1000.0 / 60) {
        presentation.tick(ns(reveal + ms));
        const double scale = presentation.iconScale(entry("terminal"));
        EXPECT_EQ(scale, presentation.appearance(entry("terminal")));
        EXPECT_GT(scale, last);
        EXPECT_LT(scale, 1);
        last = scale;
    }
    presentation.tick(ns(reveal + shell::DockPresentation::kRevealDurationMs / 2));
    EXPECT_NEAR(1 - std::pow(0.5, 5), presentation.iconScale(entry("terminal")), 1e-6);
    presentation.tick(ns(start + shell::DockPresentation::kOpeningDurationMs + 1));
    EXPECT_EQ(3 * 70, presentation.length());
    presentation.tick(ns(reveal + shell::DockPresentation::kRevealDurationMs + 1));
    EXPECT_EQ(1, presentation.iconScale(entry("terminal")));
    EXPECT_FALSE(presentation.isRunning());

    presentation.setKeys({"files", "editor", "calendar"});
    presentation.tick(ns(2000));
    presentation.tick(ns(2000 + shell::DockPresentation::kRevealDelayMs + 30));
    const double shown = presentation.appearance(entry("calendar"));
    EXPECT_GT(shown, 0);
    EXPECT_LT(shown, 1);
    presentation.setKeys({"files", "editor"});
    EXPECT_EQ(shown, presentation.appearance(entry("calendar")));
    EXPECT_EQ(1, presentation.iconScale(entry("calendar")));
}

TEST_F(ShellComponentsTest, ADraggedIconNothingTakesGoesBackToItsSlot)
{
    auto *dock = openDock("[Dock]\nPinned=files, terminal\n");
    input::DragController *drag = seat.drag();
    const base::PointF files = centreOf(dock, dock->applicationIcon("files"));
    beginDrag(1, files, {files.x(), files.y() - 30});
    ASSERT_TRUE(drag->active());
    move(10, files.x(), files.y() - 100);
    release(11);
    EXPECT_FALSE(drag->active());
    EXPECT_FALSE(dock->isDraggingIcon());
    EXPECT_FALSE(dock->applicationIcon("files")->isDragHidden());
    EXPECT_FALSE(dock->applicationPresentation()->isDragging());
    EXPECT_EQ(dockIds(dock), (std::vector<std::string>{shell::DockModel::kLaunchpadId, "files", "terminal"}));
}

TEST_F(ShellComponentsTest, TheLastPinTakenOffTheDockOpensItsSlotAgainWhereItWas)
{
    auto *dock = openDock("[Dock]\nPinned=files, terminal\n");
    input::DragController *drag = seat.drag();
    const base::PointF terminal = centreOf(dock, dock->applicationIcon("terminal"));
    shell::DockPresentation *presentation = dock->applicationPresentation();

    beginDrag(1, terminal, {terminal.x(), terminal.y() - 30});
    ASSERT_TRUE(drag->active());
    move(10, terminal.x(), terminal.y() - 200);
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return presentation->placeholder() < 0 && !presentation->isRunning();
    }));

    move(20, terminal.x(), terminal.y());
    EXPECT_TRUE(test::runUntil([&] { return presentation->placeholder() == 2; }));
    EXPECT_TRUE(presentation->placeholderPinned());
    EXPECT_TRUE(drag->targetAcceptsDrop());

    move(30, terminal.x(), terminal.y() - 200);
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return presentation->placeholder() < 0 && !presentation->isRunning();
    }));
    shell::DockIcon *trash = dock->trashIcon();
    const double trashStart = dock->window()->geometry().x() + trash->geometry().x + trash->iconRect().x;
    move(40, trashStart - 2, terminal.y());
    EXPECT_TRUE(test::runUntil([&] { return presentation->placeholder() == 2; }));
    EXPECT_TRUE(presentation->placeholderPinned());
    EXPECT_TRUE(drag->targetAcceptsDrop());
    release(41);
    EXPECT_EQ(dockIds(dock), (std::vector<std::string>{shell::DockModel::kLaunchpadId, "files", "terminal"}));
}

TEST_F(ShellComponentsTest, EscapeLeavesThePinsAsTheyWere)
{
    auto *dock = openDock("[Dock]\nPinned=files, terminal\n");
    input::DragController *drag = seat.drag();
    const base::PointF files = centreOf(dock, dock->applicationIcon("files"));
    const base::PointF terminal = centreOf(dock, dock->applicationIcon("terminal"));
    shell::DockPresentation *presentation = dock->applicationPresentation();

    beginDrag(1, terminal, {terminal.x(), terminal.y() - 30});
    ASSERT_TRUE(drag->active());
    move(10, files.x() - 20, files.y());
    ASSERT_TRUE(test::runUntil([&] { return presentation->placeholder() == 1; }));
    move(20, files.x(), files.y() - 200);
    input.onKey(at(21), KEY_ESC, true);
    input.onKey(at(22), KEY_ESC, false);
    EXPECT_FALSE(drag->active());
    release(23);
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !dock->isDraggingIcon();
    }));
    EXPECT_EQ(dockIds(dock), (std::vector<std::string>{shell::DockModel::kLaunchpadId, "files", "terminal"}));
    EXPECT_FALSE(dock->applicationIcon("terminal")->isDragHidden());
    EXPECT_FALSE(presentation->isDragging());
}

TEST_F(ShellComponentsTest, TheLaunchpadsDragPinsWhereItIsDropped)
{
    applications->addSimple("editor", "Editor", "accessories-text-editor");
    applications->scan();
    auto *dock = openDock("[Dock]\nPinned=files, terminal\n");
    DragSourceView *view = nullptr;
    auto launchpad = sourceWindow(shell::DockWindow::kDesktopMime, "editor", &view);
    input::DragController *drag = seat.drag();
    const base::PointF terminal = centreOf(dock, dock->applicationIcon("terminal"));

    beginDrag(1, {50, 10}, {terminal.x(), terminal.y() - 300});
    ASSERT_TRUE(drag->active());
    move(10, terminal.x() - 20, terminal.y());
    shell::DockPresentation *presentation = dock->applicationPresentation();
    ASSERT_TRUE(test::runUntil([&] {
        move(11, terminal.x() - 21, terminal.y());
        move(12, terminal.x() - 20, terminal.y());
        return presentation->placeholder() >= 0;
    }));
    EXPECT_EQ(-1, presentation->removedRow());
    release(13);
    ASSERT_TRUE(test::runUntil([&] { return dockIds(dock).size() == 4; }));
    EXPECT_EQ(dockIds(dock), (std::vector<std::string>{shell::DockModel::kLaunchpadId, "files", "editor", "terminal"}));
    ASSERT_TRUE(test::runUntil([&] { return !view->finished.empty(); }));
    EXPECT_EQ(ui::MoveAction, view->finished.back());
    EXPECT_FALSE(presentation->isDragging());

    beginDrag(20, {50, 10}, {terminal.x(), terminal.y() - 300});
    move(30, terminal.x() - 20, terminal.y());
    test::runFor(std::chrono::milliseconds(50));
    move(31, 700, 300);
    release(32);
    EXPECT_FALSE(presentation->isDragging());
    EXPECT_EQ(dockIds(dock).size(), 4u);
}

TEST_F(ShellComponentsTest, AFullDockMakesRoomForTheGapBeforeTheDrop)
{
    applications->addSimple("editor", "Editor", "accessories-text-editor");
    applications->scan();
    auto *dock = openDock("[Dock]\nIconSize=200\nPinned=files, terminal\n");
    DragSourceView *view = nullptr;
    auto launchpad = sourceWindow(shell::DockWindow::kDesktopMime, "editor", &view);
    shell::DockPresentation *presentation = dock->applicationPresentation();
    const auto settledHeight = [&] {
        EXPECT_TRUE(test::runUntil([&] {
            frame();
            return !presentation->isRunning();
        }));
        return dock->panelRect().height();
    };
    const int full = settledHeight();
    const base::Rect announced = dock->dock().primaryGeometry();
    const base::Rect workArea = manager.workAreaFor(nullptr);
    const base::PointF terminal = centreOf(dock, dock->applicationIcon("terminal"));

    beginDrag(1, {50, 10}, {terminal.x(), terminal.y() - 400});
    move(10, terminal.x() - 20, terminal.y());
    ASSERT_TRUE(test::runUntil([&] {
        move(11, terminal.x() - 21, terminal.y());
        move(12, terminal.x() - 20, terminal.y());
        return presentation->placeholder() >= 0;
    }));
    const int gapped = settledHeight();
    EXPECT_LT(gapped, full);
    // Nothing around the dock moves for a gap that may close again.
    EXPECT_EQ(announced, dock->dock().primaryGeometry());
    EXPECT_EQ(workArea, manager.workAreaFor(nullptr));

    move(20, terminal.x(), terminal.y() - 400);
    ASSERT_TRUE(test::runUntil([&] { return presentation->placeholder() < 0; }));
    EXPECT_EQ(full, settledHeight());

    move(30, terminal.x() - 20, terminal.y());
    ASSERT_TRUE(test::runUntil([&] {
        move(31, terminal.x() - 21, terminal.y());
        move(32, terminal.x() - 20, terminal.y());
        return presentation->placeholder() >= 0;
    }));
    release(33);
    ASSERT_TRUE(test::runUntil([&] { return dockIds(dock).size() == 4; }));
    EXPECT_EQ(gapped, settledHeight());
    EXPECT_EQ(dock->primaryGeometry(), dock->dock().primaryGeometry());
    EXPECT_LT(workArea.height(), manager.workAreaFor(nullptr).height());
}

TEST_F(ShellComponentsTest, AShellDragShowsItsIcon)
{
    scene::Node *icons = scene.root()->addChild(std::make_unique<scene::Node>("drag-icons"));
    seat.setDragIconContainer(icons);
    DragSourceView *view = nullptr;
    auto source = sourceWindow(shell::DockWindow::kDesktopMime, "files", &view);
    input::DragController *drag = seat.drag();

    beginDrag(1, {50, 10}, {400, 300});
    ASSERT_TRUE(drag->active());
    frame();
    ASSERT_EQ(1u, icons->children().size());
    auto *icon = dynamic_cast<scene::SurfaceNode *>(icons->children().front());
    ASSERT_NE(nullptr, icon);
    EXPECT_TRUE(icon->isEffectivelyVisible());
    EXPECT_EQ(base::Rect(396, 296, 8, 8), icon->geometry());
    auto *texture = dynamic_cast<testsupport::FakeTexture *>(icon->texture());
    ASSERT_NE(nullptr, texture);
    ASSERT_EQ(base::Size(8, 8), texture->size());
    const std::vector<uint8_t> &pixels = texture->pixels();
    for (size_t i = 0; i < pixels.size(); i += 4) {
        ASSERT_EQ(0xff, pixels[i + 3]) << "pixel " << i / 4;
        ASSERT_EQ(0x33, pixels[i]) << "pixel " << i / 4;
        ASSERT_EQ(0xcc, pixels[i + 2]) << "pixel " << i / 4;
    }

    release(10);
    EXPECT_FALSE(drag->busy());
}

TEST_F(ShellComponentsTest, TheTrashTakesFilesAndDimsUnderADrag)
{
    auto *dock = openDock("[Dock]\nPinned=files\n");
    DragSourceView *view = nullptr;
    auto manager = sourceWindow("text/uri-list", "file:///tmp/p4b-infra-a\n", &view);
    shell::DockIcon *trash = dock->trashIcon();
    const base::PointF centre = centreOf(dock, trash);
    beginDrag(1, {50, 10}, {centre.x(), centre.y() - 300});
    move(10, centre.x(), centre.y());
    EXPECT_TRUE(trash->isDropHover());
    EXPECT_TRUE(seat.drag()->targetAcceptsDrop());
    move(11, centre.x() - 200, centre.y());
    EXPECT_FALSE(trash->isDropHover());
    move(12, centre.x(), centre.y());
    release(13);
    EXPECT_FALSE(trash->isDropHover());
    ASSERT_TRUE(test::runUntil([&] { return !view->finished.empty(); }));
    EXPECT_EQ(ui::MoveAction, view->finished.back());
}

TEST_F(ShellComponentsTest, AFileHeldOverARunningApplicationRaisesIt)
{
    auto *dock = openDock("[Dock]\nPinned=files\n");
    shell::TaskWindow terminal;
    terminal.appId = "terminal";
    terminal.title = "Terminal";
    const uint64_t id = windows->add(terminal);
    ASSERT_TRUE(test::runUntil([dock] { return dock->applicationIcon("terminal"); }));
    test::runFor(std::chrono::milliseconds(400));
    frame();
    DragSourceView *view = nullptr;
    auto manager = sourceWindow("text/uri-list", "file:///tmp/p4b-infra-a\n", &view);
    const base::PointF centre = centreOf(dock, dock->applicationIcon("terminal"));
    beginDrag(1, {50, 10}, {centre.x(), centre.y() - 300});
    move(10, centre.x(), centre.y());
    windows->requests.clear();
    test::runFor(std::chrono::milliseconds(200));
    EXPECT_TRUE(windows->requests.empty());
    ASSERT_TRUE(test::runUntil([&] { return !windows->requests.empty(); }));
    EXPECT_EQ("activate " + std::to_string(id), windows->requests.back());
    move(11, 700, 300);
    release(12);
}

TEST_F(ShellComponentsTest, MinimizedWindowsSwapUnderADragAndTheirBadgeFadesIn)
{
    auto *dock = openDock("[Dock]\nPinned=files\n");
    std::vector<uint64_t> ids;
    for (const char *title : {"One", "Two"}) {
        shell::TaskWindow window;
        window.appId = "terminal";
        window.title = title;
        window.geometry = base::Rect(100, 100, 400, 200);
        const uint64_t id = windows->add(window);
        windows->m_snapshots[id] = ui::Bitmap(base::Size(40, 20), ui::Bitmap::Format::Argb32Premultiplied);
        windows->change(id, [](shell::TaskWindow &w) { w.minimized = true; }, shell::kStateChange);
        ids.push_back(id);
    }
    shell::MinimizedWindows &minimized = dock->dock().minimizedWindows();
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return dock->minimizedIcon(ids[0]) && dock->minimizedIcon(ids[1]) && minimized.entries()[0].landed
                && minimized.entries()[1].landed && !dock->minimizedPresentation()->isRunning();
    }));
    shell::DockIcon *first = dock->minimizedIcon(ids[0]);
    ASSERT_TRUE(first->hasThumbnail());
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return first->badgeOpacity() == 1;
    }));

    const base::PointF from = centreOf(dock, first);
    const base::PointF to = centreOf(dock, dock->minimizedIcon(ids[1]));
    beginDrag(1, from, {from.x(), from.y() - 30});
    ASSERT_TRUE(seat.drag()->active());
    EXPECT_TRUE(first->isDragHidden());
    move(10, to.x(), to.y());
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return minimized.entries()[0].id == ids[1];
    }));
    release(11);
    EXPECT_FALSE(first->isDragHidden());
    EXPECT_EQ(ids[0], minimized.entries()[1].id);
}

TEST_F(ShellComponentsTest, AMinimizedWindowClosedUnderADragLeavesNothingHovered)
{
    auto *dock = openDock("[Dock]\nPinned=files\n");
    std::vector<uint64_t> ids;
    for (const char *title : {"One", "Two"}) {
        shell::TaskWindow window;
        window.appId = "terminal";
        window.title = title;
        window.geometry = base::Rect(100, 100, 400, 200);
        const uint64_t id = windows->add(window);
        windows->m_snapshots[id] = ui::Bitmap(base::Size(40, 20), ui::Bitmap::Format::Argb32Premultiplied);
        windows->change(id, [](shell::TaskWindow &w) { w.minimized = true; }, shell::kStateChange);
        ids.push_back(id);
    }
    shell::MinimizedWindows &minimized = dock->dock().minimizedWindows();
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return dock->minimizedIcon(ids[0]) && dock->minimizedIcon(ids[1]) && minimized.entries()[0].landed
                && minimized.entries()[1].landed && !dock->minimizedPresentation()->isRunning();
    }));

    const base::PointF from = centreOf(dock, dock->minimizedIcon(ids[0]));
    const base::PointF to = centreOf(dock, dock->minimizedIcon(ids[1]));
    beginDrag(1, from, {from.x(), from.y() - 30});
    ASSERT_TRUE(seat.drag()->active());
    move(10, to.x(), to.y());
    test::processPendingEvents();
    windows->remove(ids[1]);
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !dock->minimizedIcon(ids[1]) && !dock->minimizedPresentation()->isRunning();
    }));
    test::runFor(std::chrono::milliseconds(300));
    release(11);
    ASSERT_EQ(1, minimized.count());
    EXPECT_EQ(ids[0], minimized.entries()[0].id);
    EXPECT_FALSE(dock->minimizedIcon(ids[0])->isDragHidden());
}

TEST_F(ShellComponentsTest, AClosedMinimizedWindowFadesOutAsItsThumbnail)
{
    auto *dock = openDock("[Dock]\nPinned=files\n");
    shell::TaskWindow window;
    window.appId = "terminal";
    window.title = "One";
    window.geometry = base::Rect(100, 100, 400, 200);
    window.minimized = true;
    const uint64_t id = windows->add(window);
    windows->m_snapshots[id] = ui::Bitmap(base::Size(40, 20), ui::Bitmap::Format::Argb32Premultiplied);
    windows->minimizeLanded(id);
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !dock->minimizedPresentation()->isRunning() && !dock->applicationPresentation()->isRunning();
    }));
    shell::DockIcon *icon = dock->minimizedIcon(id);
    ASSERT_NE(nullptr, icon);
    ASSERT_TRUE(icon->hasThumbnail());
    const std::string iconName = icon->iconName();

    windows->m_snapshots.erase(id);
    windows->remove(id);
    bool faded = false;
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        if (shell::DockIcon *leaving = dock->minimizedIcon(id)) {
            EXPECT_TRUE(leaving->hasThumbnail());
            EXPECT_EQ(iconName, leaving->iconName());
            faded = faded || (leaving->presentationOpacity() > 0 && leaving->presentationOpacity() < 1);
        }
        return !dock->minimizedIcon(id);
    }));
    EXPECT_TRUE(faded);
}

TEST_F(ShellComponentsTest, ARestoredWindowsSlotClosesBehindItAndItsTargetShrinksWithIt)
{
    auto *dock = openDock("[Dock]\nPinned=files\n");
    shell::TaskWindow window;
    window.appId = "terminal";
    window.title = "One";
    window.geometry = base::Rect(100, 100, 400, 200);
    window.minimized = true;
    const uint64_t id = windows->add(window);
    windows->m_snapshots[id] = ui::Bitmap(base::Size(40, 20), ui::Bitmap::Format::Argb32Premultiplied);
    windows->minimizeLanded(id);
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !dock->minimizedPresentation()->isRunning() && !dock->applicationPresentation()->isRunning();
    }));
    const base::Rect rest = dock->minimizeTarget(id);
    ASSERT_FALSE(rest.isEmpty());

    const auto started = std::chrono::steady_clock::now();
    windows->change(id, [](shell::TaskWindow &w) { w.minimized = false; }, shell::kStateChange);
    bool shrank = false;
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        const auto elapsed = std::chrono::steady_clock::now() - started;
        const base::Rect target = dock->minimizeTarget(id);
        if (dock->minimizedIcon(id) && !target.isEmpty()) {
            // Barely shrunk while the window is just starting to come out.
            if (elapsed < std::chrono::milliseconds(200))
                EXPECT_GE(target.width(), rest.width() * 0.6) << std::chrono::duration<double, std::milli>(elapsed).count();
            shrank = shrank || target.width() < rest.width();
            // Narrowing about its middle, its height and edges across the dock unmoved.
            EXPECT_NEAR(target.x() + target.width() / 2.0, rest.x() + rest.width() / 2.0, 1.5);
            EXPECT_EQ(target.y(), rest.y());
            EXPECT_EQ(target.height(), rest.height());
        }
        return !dock->minimizedIcon(id);
    }, std::chrono::seconds(5)));
    const auto closed = std::chrono::steady_clock::now() - started;
    EXPECT_TRUE(shrank);
    // Slower than the usual 260 ms.
    EXPECT_GE(closed, std::chrono::milliseconds(500));
}

TEST_F(ShellComponentsTest, ARestoreComesOutOfItsSlotAsTheMagnificationDrawsIt)
{
    auto *dock = openDock("[Dock]\nPinned=files\nMagnifiedIconSize=96\n");
    shell::TaskWindow window;
    window.appId = "terminal";
    window.title = "One";
    window.geometry = base::Rect(100, 100, 400, 200);
    window.minimized = true;
    const uint64_t id = windows->add(window);
    windows->m_snapshots[id] = ui::Bitmap(base::Size(40, 20), ui::Bitmap::Format::Argb32Premultiplied);
    windows->minimizeLanded(id);
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !dock->minimizedPresentation()->isRunning() && !dock->applicationPresentation()->isRunning();
    }));
    const base::Rect resting = dock->minimizeTarget(id);
    shell::DockIcon *thumbnail = dock->minimizedIcon(id);
    ASSERT_NE(nullptr, thumbnail);
    const base::PointF centre = centreOf(dock, thumbnail);
    move(1, centre.x(), centre.y());
    settleMagnification(dock);
    const base::Rect magnified = dock->minimizeTarget(id);
    ASSERT_GT(magnified.width(), resting.width());

    windows->change(id, [](shell::TaskWindow &w) { w.minimized = false; }, shell::kStateChange);
    frame();
    // The leaving slot is not laid out again, but its target is still the
    // magnified slot.
    EXPECT_GT(dock->minimizeTarget(id).width(), resting.width());

    // The pointer leaves while the slot closes: the slot is no longer
    // magnified, and the restore follows that, at the slot's size as it closes.
    move(2, centre.x(), 100);
    settleMagnification(dock);
    double open = -1;
    for (const auto &entry : dock->minimizedPresentation()->entries()) {
        if (entry.key == std::to_string(id))
            open = dock->minimizedPresentation()->appearance(entry);
    }
    ASSERT_GT(open, 0) << "the slot closed before the magnification settled";
    EXPECT_LE(dock->minimizeTarget(id).width(), thumbnail->restIconRect().width * open + 2);
}

TEST_F(ShellComponentsTest, AMinimizingWindowAimsAtWhereItsThumbnailComesToRest)
{
    auto *dock = openDock("[Dock]\nPinned=files\n");
    shell::TaskWindow window;
    window.appId = "terminal";
    window.title = "One";
    window.geometry = base::Rect(100, 100, 400, 200);
    const uint64_t id = windows->add(window);
    windows->m_snapshots[id] = ui::Bitmap(base::Size(40, 20), ui::Bitmap::Format::Argb32Premultiplied);
    frame();
    const base::Rect aimed = dock->minimizeTarget(id);
    ASSERT_FALSE(aimed.isEmpty());

    windows->change(id, [](shell::TaskWindow &w) { w.minimized = true; }, shell::kStateChange);
    bool opening = false;
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        EXPECT_EQ(dock->minimizeTarget(id), aimed);
        if (shell::DockIcon *icon = dock->minimizedIcon(id))
            EXPECT_EQ(icon->presentationOpacity(), 0);
        opening = opening || dock->minimizedPresentation()->isRunning();
        return opening && !dock->minimizedPresentation()->isRunning();
    }));

    windows->minimizeLanded(id);
    frame();
    ASSERT_TRUE(dock->dock().minimizedWindows().entries()[0].landed);
    shell::DockIcon *icon = dock->minimizedIcon(id);
    EXPECT_EQ(icon->presentationOpacity(), 1);
    EXPECT_EQ(icon->presentationScale(), 1);
    EXPECT_EQ(dock->minimizeTarget(id), aimed);

    windows->change(id, [](shell::TaskWindow &w) { w.minimized = false; }, shell::kStateChange);
    frame();
    EXPECT_EQ(icon->presentationOpacity(), 0);
}

TEST_F(ShellComponentsTest, AClosedShellWindowLeavesTheSceneWithTheNextFrame)
{
    scene.render(renderer);
    const size_t before = surfaceContainer->children().size();
    std::vector<std::unique_ptr<shell::ShellWindow>> panels;
    for (int i = 0; i < 3; ++i) {
        panels.push_back(std::make_unique<shell::ShellWindow>(shell.get(), wm::WindowRole::Panel));
        panels.back()->setContentView(std::make_unique<ui::View>());
        panels.back()->setGeometry(base::Rect(0, 0, 200, kMenuBar));
        panels.back()->show();
    }
    test::processPendingEvents();
    frame();
    scene.render(renderer);

    panels.clear();
    test::processPendingEvents();
    frame();
    EXPECT_EQ(before + 3, surfaceContainer->children().size());

    ASSERT_TRUE(scene.hasDamage(renderer.outputContext()));
    scene.render(renderer);
    EXPECT_EQ(before, surfaceContainer->children().size());
}

TEST_F(ShellComponentsTest, DockHoverShowsWindowPreviewsAndClicksActivateOrClose)
{
    shell::DockWindow *dock = openDock("[Dock]\nDirection=1\nIconSize=48\n");
    ASSERT_NE(nullptr, dock);

    shell::TaskWindow w1;
    w1.appId = "terminal";
    w1.title = "Terminal One";
    w1.geometry = base::Rect(100, 100, 640, 480);
    const uint64_t id1 = windows->add(w1);

    shell::TaskWindow w2;
    w2.appId = "terminal";
    w2.title = "Terminal Two";
    w2.geometry = base::Rect(200, 150, 640, 480);
    windows->add(w2);
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !dock->applicationPresentation()->isRunning();
    }));

    shell::DockIcon *icon = dock->applicationIcon("terminal");
    ASSERT_NE(nullptr, icon);
    const base::PointF c = centreOf(dock, icon);
    move(1, c.x(), c.y());
    frame();

    // After the 280 ms hover delay + 200 ms morph, the preview strip replaces the text tooltip.
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        ui::Window *preview = dock->tooltip()->preview().window();
        return preview && !preview->isHidden() && !dock->tooltip()->preview().isAnimating();
    }));
    EXPECT_FALSE(dock->tooltip()->isShown());

    ui::Window *preview = dock->tooltip()->preview().window();
    ASSERT_NE(nullptr, preview);
    shell::ShellWindow *popupHost =
            shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(preview));
    ASSERT_NE(nullptr, popupHost);
    const base::Rect popupBounds = popupHost->geometry();
    ASSERT_GT(popupBounds.width(), 100);
    ASSERT_GT(popupBounds.height(), 80);

    // Moving to a non-running icon (Trash) smoothly transitions from preview back to label.
    ASSERT_NE(nullptr, dock->trashIcon());
    const base::PointF trashC = centreOf(dock, dock->trashIcon());
    move(2, trashC.x(), trashC.y());
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return dock->tooltip()->isShown() && !dock->tooltip()->isAnimating()
                && !dock->tooltip()->preview().isShown();
    }));

    // Moving back onto "terminal" settles its preview, and clicking the first tile activates it.
    move(3, c.x(), c.y());
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        ui::Window *p = dock->tooltip()->preview().window();
        return p && !p->isHidden() && !dock->tooltip()->preview().isAnimating();
    }));
    popupHost = shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(
            dock->tooltip()->preview().window()));
    ASSERT_NE(nullptr, popupHost);
    const base::Rect b1 = popupHost->geometry();
    windows->requests.clear();
    click(4, b1.x() + 12 + 80, b1.y() + 12 + 28 + 60, BTN_LEFT);
    ASSERT_TRUE(test::runUntil([&] { return !windows->requests.empty(); }));
    EXPECT_EQ("activate " + std::to_string(id1), windows->requests.back());

    // Hover again and click the top-left minimize button (offset 35,15 inside tile 1 header).
    move(5, c.x(), c.y());
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        ui::Window *p = dock->tooltip()->preview().window();
        return p && !p->isHidden() && !dock->tooltip()->preview().isAnimating();
    }));
    popupHost = shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(
            dock->tooltip()->preview().window()));
    ASSERT_NE(nullptr, popupHost);
    const base::Rect b2 = popupHost->geometry();
    windows->requests.clear();
    click(6, b2.x() + 12 + 35, b2.y() + 12 + 28 + 15, BTN_LEFT);
    ASSERT_TRUE(test::runUntil([&] { return !windows->requests.empty(); }));
    EXPECT_EQ("minimize " + std::to_string(id1), windows->requests.back());

    // Hover again and click the top-left close button (offset 16,15 inside tile 1 header).
    move(7, c.x(), c.y());
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        ui::Window *p = dock->tooltip()->preview().window();
        return p && !p->isHidden() && !dock->tooltip()->preview().isAnimating();
    }));
    popupHost = shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(
            dock->tooltip()->preview().window()));
    ASSERT_NE(nullptr, popupHost);
    const base::Rect b3 = popupHost->geometry();
    windows->requests.clear();
    click(8, b3.x() + 12 + 16, b3.y() + 12 + 28 + 15, BTN_LEFT);
    ASSERT_TRUE(test::runUntil([&] { return !windows->requests.empty(); }));
    EXPECT_EQ("close " + std::to_string(id1), windows->requests.back());
}

TEST_F(ShellComponentsTest, DockIconShowsAlignedDotPerOpenWindowAndHandlesClickFocusMinimize)
{
    shell::DockWindow *dock = openDock("[Dock]\nDirection=1\nIconSize=48\n");
    ASSERT_NE(nullptr, dock);

    shell::TaskWindow w1;
    w1.appId = "terminal";
    w1.title = "One";
    w1.geometry = base::Rect(100, 100, 640, 480);
    const uint64_t id1 = windows->add(w1);
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !dock->applicationPresentation()->isRunning();
    }));

    shell::DockIcon *icon = dock->applicationIcon("terminal");
    ASSERT_NE(nullptr, icon);
    EXPECT_TRUE(icon->isDotShown());
    EXPECT_EQ(1, icon->dotCount());
    EXPECT_EQ(1u, icon->dotRects().size());

    // Open two more windows -> 3 aligned horizontal dots centered under the icon.
    shell::TaskWindow w2 = w1;
    w2.title = "Two";
    const uint64_t id2 = windows->add(w2);
    shell::TaskWindow w3 = w1;
    w3.title = "Three";
    const uint64_t id3 = windows->add(w3);
    frame();
    EXPECT_EQ(3, icon->dotCount());
    const std::vector<ui::RectF> dots = icon->dotRects();
    ASSERT_EQ(3u, dots.size());
    EXPECT_DOUBLE_EQ(dots[0].y, dots[1].y);
    EXPECT_DOUBLE_EQ(dots[1].y, dots[2].y);
    EXPECT_LT(dots[0].x, dots[1].x);
    EXPECT_LT(dots[1].x, dots[2].x);
    EXPECT_NEAR(dots[1].x - dots[0].x, dots[2].x - dots[1].x, 1e-6);

    // Focused multi-window app: first click opens the preview immediately; second click minimizes active.
    windows->setActive(id2);
    const base::PointF c = centreOf(dock, icon);
    click(1, c.x(), c.y(), BTN_LEFT);
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return dock->tooltip()->preview().isShown();
    }));

    windows->requests.clear();
    ui::Window *shownPopup = dock->tooltip()->preview().window();
    click(2, c.x(), c.y(), BTN_LEFT);
    ASSERT_TRUE(test::runUntil([&] { return !windows->requests.empty(); }));
    EXPECT_EQ("minimize " + std::to_string(id2), windows->requests.back());
    // Clicking the dock icon does not hide or recreate the preview while the pointer remains over it.
    EXPECT_TRUE(dock->tooltip()->preview().isShown());
    EXPECT_EQ(shownPopup, dock->tooltip()->preview().window());

    // Moving the pointer away dismisses the preview.
    move(3, c.x(), 100);
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !dock->tooltip()->preview().isShown();
    }));

    // Remove w2 and w3 -> 1 dot; clicking focused single window minimizes it without hiding an open preview.
    windows->remove(id2);
    windows->remove(id3);
    frame();
    EXPECT_EQ(1, icon->dotCount());

    windows->setActive(id1);
    move(4, c.x(), c.y());
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return dock->tooltip()->preview().isShown() && !dock->tooltip()->preview().isAnimating();
    }));
    ui::Window *singlePopup = dock->tooltip()->preview().window();
    windows->requests.clear();
    click(5, c.x(), c.y(), BTN_LEFT);
    ASSERT_TRUE(test::runUntil([&] { return !windows->requests.empty(); }));
    EXPECT_EQ("minimize " + std::to_string(id1), windows->requests.back());
    EXPECT_TRUE(dock->tooltip()->preview().isShown());
    EXPECT_EQ(singlePopup, dock->tooltip()->preview().window());

    windows->setActive(0);
    windows->requests.clear();
    click(6, c.x(), c.y(), BTN_LEFT);
    ASSERT_TRUE(test::runUntil([&] { return !windows->requests.empty(); }));
    EXPECT_EQ("activate " + std::to_string(id1), windows->requests.back());
    EXPECT_TRUE(dock->tooltip()->preview().isShown());
    EXPECT_EQ(singlePopup, dock->tooltip()->preview().window());
}

namespace {

class FakeMenuModel final : public compositor::MenuModel
{
public:
    FakeMenuModel()
    {
        m_items[0].id = 0;
        m_items[0].hasSubmenu = true;
        m_items[0].childrenLoaded = true;
    }

    int32_t addItem(int32_t parent, const std::string &label,
                    compositor::MenuItem::Role role = compositor::MenuItem::Role::None,
                    bool hasSubmenu = false, bool childrenLoaded = true)
    {
        const int32_t id = m_nextId++;
        compositor::MenuItem &item = m_items[id];
        item.id = id;
        item.parent = parent;
        item.label = label;
        item.role = role;
        item.hasSubmenu = hasSubmenu;
        item.childrenLoaded = childrenLoaded;
        m_items[parent].children.push_back(id);
        return id;
    }

    const compositor::MenuItem *item(int32_t id) const override
    {
        const auto it = m_items.find(id);
        return it == m_items.end() ? nullptr : &it->second;
    }

    void refresh(int32_t) override {}
    void prepare(int32_t id) override
    {
        prepared.push_back(id);
        if (auto it = m_items.find(id); it != m_items.end())
            it->second.childrenLoaded = true;
        menuUpdated(id);
    }
    void opened(int32_t) override {}
    void closed(int32_t) override {}
    void activate(int32_t id) override { activated.push_back(id); }

    std::vector<int32_t> prepared;
    std::vector<int32_t> activated;

private:
    std::map<int32_t, compositor::MenuItem> m_items;
    int32_t m_nextId = 1;
};

void collectMenuLabels(const ui::View *view, std::vector<std::string> &out)
{
    if (!view || !view->isVisible())
        return;
    if (const auto *label = dynamic_cast<const ui::Label *>(view)) {
        if (!label->text().empty())
            out.push_back(label->text());
    }
    for (const auto &child : view->children())
        collectMenuLabels(child.get(), out);
}

std::vector<std::string> openMenuLabels(ui::Menu *menu)
{
    std::vector<std::string> labels;
    if (menu && menu->window())
        collectMenuLabels(menu->window()->contentView(), labels);
    return labels;
}

bool hasMenuLabel(const std::vector<std::string> &labels, std::string_view needle)
{
    return std::find(labels.begin(), labels.end(), needle) != labels.end();
}

} // namespace

TEST_F(ShellComponentsTest, DockRightClickShowsDesktopActionsShortcutsAndBundleMenus)
{
    // Linux browser with New Window, New Incognito Window, and a custom shortcut.
    applications->add("brave-browser",
                      "[Desktop Entry]\nType=Application\nName=Brave\nIcon=brave-browser\n"
                      "Exec=brave-browser %U\nActions=new-window;new-private-window;profile-work;\n"
                      "[Desktop Action new-window]\nName=New Window\nExec=brave-browser\n"
                      "[Desktop Action new-private-window]\nName=New Incognito Window\nExec=brave-browser --incognito\n"
                      "[Desktop Action profile-work]\nName=Work Profile\nExec=brave-browser --profile-directory=Work\n");
    applications->add("cutefish-terminal",
                      "[Desktop Entry]\nType=Application\nName=Terminal\nIcon=utilities-terminal\n"
                      "Exec=cutefish-terminal\n");
    // Single-window desktop file on disk with a new-window action that should be suppressed.
    const std::string singleDesktop = directory.filePath("single-app.desktop");
    const std::string singleContents =
            "[Desktop Entry]\nType=Application\nName=Single\nIcon=applications-other\n"
            "Exec=single\nSingleMainWindow=true\nActions=new-window;preferences;\n"
            "[Desktop Action new-window]\nName=New Window\nExec=single --new\n"
            "[Desktop Action preferences]\nName=Preferences\nExec=single --prefs\n";
    directory.write("single-app.desktop", singleContents);
    applications->add("single-app", singleContents, singleDesktop);

    const std::string bundlePath = "/Applications/Ghostty.app";
    applications->addBundle(bundlePath, "Ghostty", bundlePath + "/Contents/Resources/Ghostty.icns");
    applications->scan();

    shell::DockWindow *dock = openDock("[Dock]\nDirection=1\nIconSize=48\nPinned=brave-browser\n");
    ASSERT_NE(nullptr, dock);

    // 1. Pinned unlaunched browser still shows Incognito + shortcut alongside Open (omits redundant New Window).
    const base::PointF bravePos = centreOf(dock, dock->applicationIcon("brave-browser"));
    click(1, bravePos.x(), bravePos.y(), BTN_RIGHT);
    ASSERT_NE(nullptr, dock->openMenu());
    std::vector<std::string> labels = openMenuLabels(dock->openMenu());
    EXPECT_FALSE(hasMenuLabel(labels, "New Window"));
    EXPECT_TRUE(hasMenuLabel(labels, "New Incognito Window"));
    EXPECT_TRUE(hasMenuLabel(labels, "Work Profile"));
    EXPECT_TRUE(hasMenuLabel(labels, "Open"));
    dock->openMenu()->close();
    frame();

    // 2. Running browser shows New Window, New Incognito Window, and Work Profile.
    shell::TaskWindow wBrave;
    wBrave.appId = "brave-browser";
    wBrave.title = "Brave - Tab";
    wBrave.geometry = base::Rect(50, 50, 800, 600);
    windows->add(wBrave);

    // 3. Running cutefish-terminal gets the fallback New Window entry.
    shell::TaskWindow wTerm;
    wTerm.appId = "cutefish-terminal";
    wTerm.title = "Terminal";
    wTerm.geometry = base::Rect(80, 80, 600, 400);
    windows->add(wTerm);

    // 4. Running macOS .app bundle exposes both its live dockMenu and non-duplicate File->New Private Window from mainMenu.
    auto bundleDockMenu = std::make_shared<FakeMenuModel>();
    bundleDockMenu->addItem(0, "New Window");
    bundleDockMenu->addItem(0, "Quick Terminal");
    auto bundleMainMenu = std::make_shared<FakeMenuModel>();
    bundleMainMenu->addItem(0, "Ghostty", compositor::MenuItem::Role::Application, true, true);
    const int32_t fileId = bundleMainMenu->addItem(0, "File", compositor::MenuItem::Role::None, true, false);
    bundleMainMenu->addItem(fileId, "New Window");
    bundleMainMenu->addItem(fileId, "New Private Window");
    bundleMainMenu->addItem(fileId, "Save");

    shell::TaskWindow wBundle;
    wBundle.appId = bundlePath;
    wBundle.title = "Ghostty";
    wBundle.geometry = base::Rect(120, 120, 640, 480);
    wBundle.dockMenu = bundleDockMenu;
    wBundle.mainMenu = bundleMainMenu;
    windows->add(wBundle);

    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !dock->applicationPresentation()->isRunning();
    }));

    click(2, centreOf(dock, dock->applicationIcon("brave-browser")).x(),
          centreOf(dock, dock->applicationIcon("brave-browser")).y(), BTN_RIGHT);
    ASSERT_NE(nullptr, dock->openMenu());
    labels = openMenuLabels(dock->openMenu());
    EXPECT_TRUE(hasMenuLabel(labels, "New Window"));
    EXPECT_TRUE(hasMenuLabel(labels, "New Incognito Window"));
    EXPECT_TRUE(hasMenuLabel(labels, "Work Profile"));
    dock->openMenu()->close();
    frame();

    click(3, centreOf(dock, dock->applicationIcon("cutefish-terminal")).x(),
          centreOf(dock, dock->applicationIcon("cutefish-terminal")).y(), BTN_RIGHT);
    ASSERT_NE(nullptr, dock->openMenu());
    labels = openMenuLabels(dock->openMenu());
    EXPECT_TRUE(hasMenuLabel(labels, "New Window"));
    dock->openMenu()->close();
    frame();

    click(4, centreOf(dock, dock->applicationIcon(bundlePath)).x(),
          centreOf(dock, dock->applicationIcon(bundlePath)).y(), BTN_RIGHT);
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return dock->openMenu() != nullptr;
    }));
    labels = openMenuLabels(dock->openMenu());
    EXPECT_EQ(1, std::count(labels.begin(), labels.end(), "New Window"));
    EXPECT_TRUE(hasMenuLabel(labels, "Quick Terminal"));
    EXPECT_TRUE(hasMenuLabel(labels, "New Private Window"));
    EXPECT_FALSE(hasMenuLabel(labels, "Save"));
    dock->openMenu()->close();
    frame();

    // 5. Verify SingleMainWindow=true suppresses New Window while keeping other actions.
    shell::TaskWindow wSingle;
    wSingle.appId = "single-app";
    wSingle.title = "Single";
    wSingle.geometry = base::Rect(150, 150, 400, 300);
    windows->add(wSingle);
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !dock->applicationPresentation()->isRunning();
    }));
    click(5, centreOf(dock, dock->applicationIcon("single-app")).x(),
          centreOf(dock, dock->applicationIcon("single-app")).y(), BTN_RIGHT);
    ASSERT_NE(nullptr, dock->openMenu());
    labels = openMenuLabels(dock->openMenu());
    EXPECT_FALSE(hasMenuLabel(labels, "New Window"));
    EXPECT_TRUE(hasMenuLabel(labels, "Preferences"));
    dock->openMenu()->close();
}
