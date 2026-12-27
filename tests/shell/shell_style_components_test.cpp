// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <array>
#include <chrono>
#include <memory>

#include <linux/input-event-codes.h>

#include <gtest/gtest.h>

#include "compositor/compositor.h"
#include "compositor/surface.h"
#include "decoration/decoration_theme.h"
#include "display/display_manager.h"
#include "fake_control_center_services.h"
#include "fake_renderer.h"
#include "input/input_manager.h"
#include "input/keyboard_settings.h"
#include "input/seat.h"
#include "loop_test_util.h"
#include "scene/node.h"
#include "scene/scene.h"
#include "shell/common/task_manager.h"
#include "shell/dock/dock.h"
#include "shell/dock/dock_icon.h"
#include "shell/dock/dock_presentation.h"
#include "shell/dock/dock_tooltip.h"
#include "shell/dock/dock_window.h"
#include "shell/dock/trash_monitor.h"
#include "shell/controlcenter/control_center.h"
#include "shell/controlcenter/control_center_view.h"
#include "shell/controlcenter/level_slider.h"
#include "shell/controlcenter/tiles.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/menubar/menu_bar_panels.h"
#include "shell/osd/level_track.h"
#include "shell/osd/osd.h"
#include "shell/shell.h"
#include "shell/shell_data.h"
#include "shell/shell_host.h"
#include "shell/shell_style.h"
#include "shell/shell_window.h"
#include "shell_test_util.h"
#include "temporary_directory.h"
#include "ui/embedded_window.h"
#include "ui/label.h"
#include "ui/theme.h"
#include "wm/window.h"
#include "wm/window_manager.h"

using namespace cutefish;

namespace {

const base::Rect kOutput(0, 0, 1440, 960);

class FakeLevels final : public shell::OsdLevels
{
public:
    bool hasSink() const override { return true; }
    double volume() const override { return m_volume; }
    bool muted() const override { return false; }
    void setVolume(double volume) override { m_volume = volume; }
    void setMuted(bool) override {}
    bool hasMicrophone() const override { return false; }
    double microphoneVolume() const override { return 0; }
    bool microphoneMuted() const override { return false; }
    void setMicrophoneMuted(bool) override {}
    bool brightnessEnabled() const override { return false; }
    int brightness() const override { return 0; }
    void setBrightness(int) override {}
    int keyboardMaximum() const override { return 0; }
    int keyboardBrightness() const override { return 0; }
    void setKeyboardBrightness(int) override {}

private:
    double m_volume = 0.36;
};

class SteppedLevels final : public shell::OsdLevels
{
public:
    bool hasSink() const override { return true; }
    std::string sinkName() const override { return m_sinkName; }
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
    int keyboardMaximum() const override { return m_keyboardMaximum; }
    int keyboardBrightness() const override { return m_keyboard; }
    void setKeyboardBrightness(int value) override { m_keyboard = value; }

    std::string m_sinkName;
    double m_volume = 0.36;
    bool m_muted = false;
    bool m_microphoneMuted = false;
    int m_brightness = 63;
    int m_keyboardMaximum = 15;
    int m_keyboard = 0;
};

class FakeLevelItems final : public shell::MenuBarLevelItems
{
public:
    shell::ShellWindow *levelBar() const override { return nullptr; }
    std::optional<base::Rect> levelAnchor(Item item) const override
    {
        if (item == Item::KeyboardLayout)
            return layoutShown ? std::optional<base::Rect>(base::Rect(1000, 0, 36, 32)) : std::nullopt;
        if (item == Item::Sound)
            return soundShown ? std::optional<base::Rect>(base::Rect(1100, 0, 36, 32)) : std::nullopt;
        return base::Rect(1180, 0, 36, 32);
    }
    void showLevel(std::optional<Item> item) override
    {
        lit = item;
        ++shown;
    }
    bool showsLevelControls(Level level) const override
    {
        return controlCenterOpen || (level == Level::Volume && soundOpen);
    }

    bool controlCenterOpen = false;
    bool soundOpen = false;
    bool soundShown = true;
    bool layoutShown = true;
    std::optional<Item> lit;
    int shown = 0;
};

class ShellStyleComponentsTest : public testing::Test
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
    std::unique_ptr<shell::Shell> shell;

    void SetUp() override
    {
        shell::setShellDataDirectoryForTesting(CUTEFISH_SOURCE_DIR "/data/shell");
        scene.setSize(kOutput.size());
        manager.setOutputBounds(kOutput);
        input.setBounds(kOutput.size());
        input.setEventSink(&manager);
        shell::ShellEnvironment environment {&compositor, &manager, &seat};
        environment.servicesSettings = directory.filePath("services.conf");
        shell = std::make_unique<shell::Shell>(environment);
        auto apps = std::make_unique<test::FakeApplications>();
        apps->addSimple("files", "Files", "folder");
        apps->addSimple("terminal", "Terminal", "utilities-terminal");
        apps->scan();
        shell->setApplications(std::move(apps));
        shell->setTaskWindows(std::make_unique<test::FakeTaskWindows>());
    }

    void TearDown() override
    {
        shell.reset();
        seat.shutdown();
        shell::setShellStyle({});
    }

    // The components animate on the frame times this clock gives them, so a
    // busy machine runs them no faster through frames() than an idle one.
    double frameTime = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now().time_since_epoch()).count();

    void frame()
    {
        renderer.frameTime = frameTime;
        compositor.updateTextures(renderer);
    }

    void move(int ms, double x, double y)
    {
        input.onPointerMotionAbsolute(input::Timestamp(std::chrono::milliseconds(ms)), {x, y});
    }

    void button(int ms, bool pressed)
    {
        input.onPointerButton(input::Timestamp(std::chrono::milliseconds(ms)), BTN_LEFT, pressed);
    }

    static ShellStyle hung()
    {
        ShellStyle style;
        style.osd.position = OsdPosition::BarItem;
        return style;
    }

    void checkHungOsdPointer(bool withPresenceAndLens);

    void restyle(const ShellStyle &style)
    {
        shell::setShellStyle(style);
        shell->styleChanged();
        frame();
    }

    // One frame every 16 ms for `duration`.
    void frames(std::chrono::milliseconds duration)
    {
        for (std::chrono::milliseconds run {0}; run < duration; run += std::chrono::milliseconds(16)) {
            test::runFor(std::chrono::milliseconds(16));
            frameTime += 16;
            frame();
        }
    }

    static PresenceStyle presence()
    {
        PresenceStyle presence;
        presence.open = {24, 320};
        presence.close = {30, 240};
        presence.tint = 2;
        presence.swell = -0.04;
        presence.rise = 2;
        return presence;
    }

    shell::DockWindow *createDock(const std::string &settings)
    {
        directory.write("shell.conf", settings);
        auto dock = std::make_unique<shell::Dock>(nullptr, shell->tasks(), shell->launcher(),
                                                  directory.filePath("shell.conf"),
                                                  std::make_unique<shell::TrashMonitor>(
                                                          directory.filePath("mountinfo"),
                                                          directory.filePath("Trash")));
        return shell->addComponent(std::make_unique<shell::DockWindow>(shell.get(), std::move(dock)));
    }

    shell::DockWindow *openDock(const std::string &settings)
    {
        auto *view = createDock(settings);
        EXPECT_TRUE(test::runUntil([view] {
            return view->dock().applications().isLoaded() && view->dock().settings().isReady();
        }));
        frame();
        return view;
    }

    static base::PointF centreOf(shell::DockWindow *dock, shell::DockIcon *icon)
    {
        const base::Rect window = dock->window()->geometry();
        const ui::RectF rect = icon->iconRect();
        return base::PointF(window.x() + icon->geometry().x + rect.x + rect.width / 2,
                            window.y() + icon->geometry().y + rect.y + rect.height / 2);
    }

    shell::ShellWindow *tooltipWindow(shell::DockWindow *dock)
    {
        return shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(dock->tooltip()->window()));
    }
};

TEST_F(ShellStyleComponentsTest, HoldingADockIconPicksItUpBeforeTheFingerMoves)
{
    auto *dock = openDock("[Dock]\nPinned=files, terminal\n");
    auto *icon = dock->applicationIcon("terminal");
    ASSERT_NE(nullptr, icon);
    const base::PointF centre = centreOf(dock, icon);
    const auto time = input::Timestamp(std::chrono::milliseconds(1000));
    input.onTouchDown(time, 3, {centre.x() / kOutput.width(), centre.y() / kOutput.height()});
    input.onTouchFrame(time);
    EXPECT_FALSE(dock->isDraggingIcon());
    ASSERT_TRUE(test::runUntil([this] { return seat.drag()->active(); }));
    EXPECT_EQ(3, seat.drag()->touchId());
    EXPECT_TRUE(dock->isDraggingIcon());
    EXPECT_TRUE(icon->isDragHidden());
    EXPECT_EQ(nullptr, dock->openMenu());
    input.onTouchCancel(time + std::chrono::milliseconds(600));
    EXPECT_FALSE(seat.drag()->active());
    EXPECT_FALSE(dock->isDraggingIcon());
    EXPECT_FALSE(dock->applicationIcon("terminal")->isDragHidden());
    EXPECT_EQ(nullptr, dock->openMenu());
}

} // namespace

TEST_F(ShellStyleComponentsTest, TheDockLoadsItsSavedEdgeDuringTheLoginDisplayReprobe)
{
    const base::Rect screen(0, 0, 1366, 768);
    const display::DisplayId id("edp");
    display::DisplaySnapshot panel;
    panel.sessionId = id;
    panel.persistentKey = "edid-edp";
    panel.portKey = "port-edp";
    panel.connectorName = "eDP-1";
    panel.devicePath = "/dev/dri/card0";
    panel.physicalSizeMm = {310, 174};
    panel.modes = {{screen.size(), 60000, 85500, 1792, 798, 0, "mode", true}};
    panel.currentMode = panel.modes.front();
    const display::LogicalDisplay logical {id, {id}, "eDP-1", screen, screen, {},
                                            display::DisplayRotation::Normal, true};
    display::DisplayManager displays;
    struct Detach {
        wm::WindowManager &manager;
        ~Detach() { manager.setDisplayManager(nullptr); }
    } detach {manager};
    displays.setPublisher([&] { manager.setOutputBounds(displays.desktopBounds()); });
    ASSERT_TRUE(displays.installHardware({"instance", "seat0", 1, {panel}}));
    ASSERT_TRUE(displays.installApplied({"instance", 1, 1, {panel}, {logical}, {}}));
    manager.setDisplayManager(&displays);
    shell::TaskWindow terminal;
    terminal.id = 42;
    terminal.appId = "terminal";
    terminal.geometry = base::Rect(100, 100, 600, 400);
    static_cast<test::FakeTaskWindows &>(shell->taskWindows()).add(terminal);
    auto *dock = createDock("[Dock]\nDirection=0\nStyle=1\nIconSize=41\nPinned=files, terminal\n");
    int menuBar = 0;
    manager.setExclusiveZone(&menuBar, wm::ScreenEdge::Top, 32, "eDP-1");

    displays.clearApplied(1);
    ASSERT_TRUE(displays.installApplied({"instance", 1, 2, {}, {}, {}}));
    ASSERT_TRUE(test::runUntil([dock] {
        return dock->dock().applications().isLoaded() && dock->dock().settings().isReady();
    }));
    EXPECT_FALSE(dock->window()->isShown());
    ASSERT_TRUE(displays.installApplied({"instance", 1, 3, {panel}, {logical}, {}}));
    EXPECT_FALSE(dock->applicationPresentation()->isRunning());
    EXPECT_FALSE(dock->minimizeTarget(terminal.id).isEmpty());
    frame();

    ASSERT_NE(nullptr, dock->window()->wmWindow());
    EXPECT_EQ(base::Rect(0, 32, 67, 736), dock->window()->wmWindow()->bounds());
    EXPECT_EQ(base::Rect(66, 32, 1300, 736), manager.workAreaForOutput(screen));
    const base::Rect plate = dock->primaryGeometry();
    EXPECT_EQ(0, plate.x());
    EXPECT_EQ(65, plate.width());
    EXPECT_NEAR(400, plate.y() + plate.height() / 2.0, 0.5);
}

TEST_F(ShellStyleComponentsTest, TheDockTakesTheLooksMaterialAndRadiusLive)
{
    auto *dock = openDock("[Dock]\nPinned=files, terminal\n");
    const compositor::Surface *surface = dock->window()->surface();
    const render::GlassParams builtIn = surface->glass();
    const double radius = dock->cornerRadius();
    ASSERT_GT(radius, 0);

    ShellStyle style;
    style.dock.material.blur = TintRamp {3, 3, 3};
    style.dock.material.rim = 0.5;
    style.dock.material.depth = 24;
    style.dock.material.profile = 2;
    style.dock.material.rimStyle = RimStyle::Reflection;
    style.dock.material.tintLight = std::array<GlassColor, 3> {GlassColor {1, 0, 0, 0.5}, GlassColor {1, 0, 0, 0.5},
                                                               GlassColor {1, 0, 0, 0.5}};
    style.dock.material.tintDark = style.dock.material.tintLight;
    style.dock.radius = 0.25;
    restyle(style);
    EXPECT_FLOAT_EQ(shell::glassFixed(3), surface->glass().blurSigma);
    EXPECT_FLOAT_EQ(shell::glassFixed(0.5), surface->glass().rim);
    EXPECT_FLOAT_EQ(shell::glassFixed(24), surface->glass().depth);
    EXPECT_FLOAT_EQ(shell::glassFixed(2), surface->glass().profile);
    EXPECT_EQ(builtIn.bevel, surface->glass().bevel);
    EXPECT_EQ(render::GlassRim::Line, builtIn.rimStyle);
    EXPECT_EQ(render::GlassRim::Reflection, surface->glass().rimStyle);
    EXPECT_NEAR(1, surface->glass().tintRed, 1.0 / 256);
    EXPECT_NEAR(0, surface->glass().tintGreen, 1.0 / 256);
    EXPECT_NEAR(0.5, surface->glass().tintAlpha, 1.0 / 256);
    EXPECT_EQ(builtIn.displacement, surface->glass().displacement);
    // Docked or floating, the look scales the built-in corner alike.
    EXPECT_NEAR(radius * 0.25 * 86 / 28, dock->cornerRadius(), 1e-9);

    restyle({});
    EXPECT_EQ(builtIn, surface->glass());
    EXPECT_DOUBLE_EQ(radius, dock->cornerRadius());
}

TEST_F(ShellStyleComponentsTest, TheDocksClassicValuesChangeNoGlass)
{
    auto *dock = openDock("[Dock]\nPinned=files\n");
    ShellStyle classic;
    DockMaterial &material = classic.dock.material;
    material.blur = TintRamp {0.6, 1.0, 8.0};
    material.refraction = TintRamp {36, 36, 0};
    material.chroma = 0;
    material.saturation = TintRamp {1.4, 1.3, 1.0};
    material.rim = 1;
    material.rimStyle = RimStyle::Line;
    material.bevel = 14;
    material.depth = 16;
    material.profile = 2.5;
    material.tintLight = std::array<GlassColor, 3> {GlassColor {0.375, 0.375, 0.375, 0.16},
                                                    GlassColor {0.6, 0.6, 0.6, 0.25}, GlassColor {1, 1, 1, 0.53}};
    material.tintDark = std::array<GlassColor, 3> {GlassColor {0.046 / 0.12, 0.046 / 0.12, 0.046 / 0.12, 0.12},
                                                   GlassColor {0.11 / 0.29, 0.11 / 0.29, 0.11 / 0.29, 0.29},
                                                   GlassColor {0.38, 0.38, 0.38, 0.5}};
    classic.dock.radius = 28.0 / 86.0;
    for (const bool dark : {false, true}) {
        ui::Theme::setCurrent(dark ? ui::Theme::dark() : ui::Theme::light());
        restyle({});
        const render::GlassParams builtIn = dock->glass();
        const double radius = dock->cornerRadius();
        restyle(classic);
        const render::GlassParams glass = dock->glass();
        constexpr double kStep = 1.0 / 256 + 1e-6;
        EXPECT_NEAR(builtIn.blurSigma, glass.blurSigma, kStep);
        EXPECT_NEAR(builtIn.displacement, glass.displacement, kStep);
        EXPECT_NEAR(builtIn.saturation, glass.saturation, kStep);
        EXPECT_NEAR(builtIn.bevel, glass.bevel, kStep);
        EXPECT_NEAR(builtIn.depth, glass.depth, kStep);
        EXPECT_NEAR(builtIn.profile, glass.profile, kStep);
        EXPECT_NEAR(builtIn.rim, glass.rim, kStep);
        EXPECT_EQ(builtIn.rimStyle, glass.rimStyle);
        EXPECT_NEAR(builtIn.tintRed, glass.tintRed, kStep);
        EXPECT_NEAR(builtIn.tintAlpha, glass.tintAlpha, kStep);
        EXPECT_NEAR(radius, dock->cornerRadius(), 1e-9);
    }
    ui::Theme::setCurrent(ui::Theme::light());
}

TEST_F(ShellStyleComponentsTest, TheDockTooltipTakesTheLooksRadiusAndMaterial)
{
    auto *dock = openDock("[Dock]\nPinned=files, terminal\n");
    shell::DockIcon *icon = dock->applicationIcon("terminal");
    ASSERT_NE(nullptr, icon);
    ASSERT_TRUE(test::runUntil([&] {
        frames(std::chrono::milliseconds(16));
        return !dock->applicationPresentation()->isRunning();
    }));
    ShellStyle style;
    style.dockTooltip.radius = 6;
    style.dockTooltip.material.saturation = 1.6;
    restyle(style);
    const base::PointF centre = centreOf(dock, icon);
    move(1, centre.x(), centre.y());
    ASSERT_TRUE(dock->tooltip()->isShown());
    shell::ShellWindow *popup = tooltipWindow(dock);
    ASSERT_NE(nullptr, popup);
    EXPECT_EQ(6, popup->surface()->backgroundBlurRadius());
    EXPECT_FLOAT_EQ(shell::glassFixed(1.6), popup->surface()->glass().saturation);

    // A change takes the tooltip down; the next one has the new style.
    restyle({});
    EXPECT_FALSE(dock->tooltip()->isShown());
    move(2, centre.x(), 400);
    move(3, centre.x(), centre.y());
    ASSERT_TRUE(dock->tooltip()->isShown());
    EXPECT_EQ(10, tooltipWindow(dock)->surface()->backgroundBlurRadius());
    EXPECT_FLOAT_EQ(shell::glassFixed(2.0), tooltipWindow(dock)->surface()->glass().saturation);
}

TEST_F(ShellStyleComponentsTest, TheOsdTakesTheLooksRadiusAndMaterialLive)
{
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::make_unique<FakeLevels>()));
    osd->volumeUp();
    const compositor::Surface *surface = osd->window()->surface();
    const render::GlassParams builtIn = surface->glass();
    EXPECT_EQ(18, surface->backgroundBlurRadius());

    ShellStyle style;
    style.osd.radius = 12;
    style.osd.material.blur = 2;
    restyle(style);
    EXPECT_EQ(12, surface->backgroundBlurRadius());
    EXPECT_FLOAT_EQ(shell::glassFixed(2), surface->glass().blurSigma);
    EXPECT_EQ(builtIn.tintAlpha, surface->glass().tintAlpha);

    restyle({});
    EXPECT_EQ(18, surface->backgroundBlurRadius());
    EXPECT_EQ(builtIn, surface->glass());
}

TEST_F(ShellStyleComponentsTest, WithoutAPresenceTheOsdShowsAndHidesAtOnce)
{
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::make_unique<FakeLevels>()));
    const compositor::Surface *surface = osd->window()->surface();
    const ui::View *content = osd->window()->window()->contentView();

    osd->volumeUp();
    ASSERT_TRUE(osd->isShown());
    const render::GlassParams builtIn = surface->glass();
    EXPECT_TRUE(builtIn.enabled);
    EXPECT_FLOAT_EQ(shell::glassFixed(4), builtIn.blurSigma);
    EXPECT_EQ(1, builtIn.opacity);
    EXPECT_EQ(1, content->opacity());
    EXPECT_TRUE(content->transform().isIdentity());
    EXPECT_FALSE(content->isLayered());
    EXPECT_EQ(1, surface->shadowOpacity());
    frames(std::chrono::milliseconds(64));
    EXPECT_EQ(builtIn, surface->glass());
    EXPECT_EQ(1, content->opacity());

    test::runFor(shell::Osd::kHideDelay - std::chrono::milliseconds(64) + std::chrono::milliseconds(20));
    EXPECT_FALSE(osd->isShown());
}

TEST_F(ShellStyleComponentsTest, WithAPresenceTheOsdsGlassComesAndGoesAndItsWindowStaysUntilItHasGone)
{
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::make_unique<FakeLevels>()));
    const compositor::Surface *surface = osd->window()->surface();
    const ui::View *content = osd->window()->window()->contentView();
    osd->volumeUp();
    const render::GlassParams whole = surface->glass();
    ShellStyle style;
    style.osd.presence = presence();
    restyle(style);
    EXPECT_EQ(whole, surface->glass());

    // Going, the blur leaves at once and the window stays for the rest.
    ASSERT_TRUE(test::runUntil([&] { return osd->isClosing(); }));
    frames(std::chrono::milliseconds(160));
    ASSERT_TRUE(osd->isShown());
    EXPECT_EQ(0, surface->glass().blurSigma);
    EXPECT_EQ(1, surface->glass().opacity);
    EXPECT_GT(surface->glass().tintAlpha, 0);
    EXPECT_LT(surface->glass().tintAlpha, whole.tintAlpha);
    EXPECT_LT(surface->glass().bevel, whole.bevel);
    EXPECT_EQ(base::Rect(0, 0, 280, 54), surface->backgroundBlurRect());
    const double left = content->opacity();
    EXPECT_GT(left, 0);
    EXPECT_LT(left, 1);
    EXPECT_TRUE(content->isLayered());
    // Its shadow goes with the content.
    EXPECT_FLOAT_EQ(float(left), surface->shadowOpacity());

    // Asked for again, it turns back from where it is.
    osd->volumeUp();
    EXPECT_EQ(left, content->opacity());
    EXPECT_EQ(whole.blurSigma, surface->glass().blurSigma);
    frames(std::chrono::milliseconds(32));
    EXPECT_GT(content->opacity(), left);
    frames(std::chrono::milliseconds(320));
    ASSERT_TRUE(osd->isShown());
    EXPECT_EQ(whole, surface->glass());
    EXPECT_EQ(1, content->opacity());
    EXPECT_TRUE(content->transform().isIdentity());
    EXPECT_FALSE(content->isLayered());

    test::runFor(shell::Osd::kHideDelay - std::chrono::milliseconds(400));
    frames(std::chrono::milliseconds(400));
    EXPECT_FALSE(osd->isShown());

    // Coming, it starts with nothing of it there.
    osd->volumeUp();
    ASSERT_TRUE(osd->isShown());
    EXPECT_EQ(0, surface->glass().blurSigma);
    EXPECT_EQ(0, surface->glass().opacity);
    EXPECT_EQ(0, content->opacity());
    EXPECT_EQ(0, surface->shadowOpacity());
    EXPECT_DOUBLE_EQ(0.96, content->transform().scale);
    EXPECT_DOUBLE_EQ(-2, content->transform().translation.y);

    // The blur is there at once; the fill and the content follow.
    frames(std::chrono::milliseconds(64));
    EXPECT_EQ(whole.blurSigma, surface->glass().blurSigma);
    EXPECT_EQ(1, surface->glass().opacity);
    EXPECT_GT(surface->glass().tintAlpha, 0);
    EXPECT_LT(surface->glass().tintAlpha, whole.tintAlpha);
    EXPECT_GT(content->opacity(), 0);
    EXPECT_LT(content->opacity(), 1);
    EXPECT_FLOAT_EQ(float(content->opacity()), surface->shadowOpacity());
    frames(std::chrono::milliseconds(320));
    EXPECT_EQ(whole, surface->glass());
    EXPECT_EQ(1, content->opacity());
    EXPECT_EQ(1, surface->shadowOpacity());
}

TEST_F(ShellStyleComponentsTest, ALookChangeMidwayLeavesTheOsdWholeAndStillTakesItDown)
{
    ShellStyle style;
    style.osd.presence = presence();
    restyle(style);
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::make_unique<FakeLevels>()));
    const compositor::Surface *surface = osd->window()->surface();
    const ui::View *content = osd->window()->window()->contentView();
    osd->volumeUp();
    frames(std::chrono::milliseconds(64));
    ASSERT_LT(content->opacity(), 1);

    restyle({});
    EXPECT_EQ(1, content->opacity());
    EXPECT_TRUE(content->transform().isIdentity());
    EXPECT_EQ(1, surface->glass().opacity);
    EXPECT_GT(surface->glass().blurSigma, 0);
    frames(std::chrono::milliseconds(320));
    EXPECT_EQ(1, content->opacity());

    test::runFor(shell::Osd::kHideDelay);
    EXPECT_FALSE(osd->isShown());

    // A presence given while it shows takes it out from whole.
    osd->volumeUp();
    restyle(style);
    EXPECT_EQ(1, content->opacity());
    ASSERT_TRUE(test::runUntil([&] { return osd->isClosing(); }));
    frames(std::chrono::milliseconds(160));
    ASSERT_TRUE(osd->isShown());
    EXPECT_LT(content->opacity(), 1);
    frames(std::chrono::milliseconds(320));
    EXPECT_FALSE(osd->isShown());
}

TEST_F(ShellStyleComponentsTest, ALookChangeOnTheThemeRestylesTheShell)
{
    decoration::Theme theme;
    shell.reset();
    shell::ShellEnvironment environment {&compositor, &manager, &seat};
    environment.servicesSettings = directory.filePath("services.conf");
    environment.theme = &theme;
    shell = std::make_unique<shell::Shell>(environment);
    shell->setApplications(std::make_unique<test::FakeApplications>());
    shell->setTaskWindows(std::make_unique<test::FakeTaskWindows>());
    int changes = 0;
    base::Subscription subscription = shell->styleChanged.connect([&] { ++changes; });
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::make_unique<FakeLevels>()));
    osd->volumeUp();

    Look look;
    look.style.osd.radius = 24;
    theme.setLook(look);
    EXPECT_EQ(1, changes);
    EXPECT_EQ(look.style, shell::shellStyle());
    EXPECT_EQ(24, osd->window()->surface()->backgroundBlurRadius());

    // Dark mode alone keeps the style.
    theme.setDarkMode(true);
    EXPECT_EQ(1, changes);
    theme.setLook({});
    EXPECT_EQ(2, changes);
    EXPECT_EQ(18, osd->window()->surface()->backgroundBlurRadius());

    theme.setLook(look);
    subscription.reset();
    shell.reset();
    // A shell that goes takes its look's styles with it.
    EXPECT_EQ(ShellStyle {}, shell::shellStyle());
    ui::Theme::setCurrent(ui::Theme::light());
}

TEST_F(ShellStyleComponentsTest, AtTheTopTheOsdTakesNothingFromTheBar)
{
    using Item = shell::MenuBarLevelItems::Item;
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::make_unique<SteppedLevels>()));
    FakeLevelItems items;
    items.controlCenterOpen = true;
    osd->setBarItems(&items);
    EXPECT_FALSE(osd->hangsFromBar());

    // Centred at the top whatever the bar shows, no item lit, and there
    // whatever the bar opens.
    osd->volumeUp();
    ASSERT_TRUE(osd->isShown());
    EXPECT_EQ(base::Rect((1440 - shell::Osd::kWidth) / 2, shell::Osd::kTopMargin, shell::Osd::kWidth,
                         shell::Osd::kHeight),
              osd->window()->wmWindow()->bounds());
    EXPECT_EQ(0, items.shown);
    EXPECT_TRUE(osd->track()->isVisible());
    EXPECT_FALSE(osd->slider()->parent()->isVisible());
    EXPECT_TRUE(osd->window()->surface()->castsShadow());
    osd->dismiss();
    EXPECT_TRUE(osd->isShown());
    test::runFor(shell::Osd::kHideDelay + std::chrono::milliseconds(20));
    EXPECT_FALSE(osd->isShown());
    EXPECT_EQ(0, items.shown);
    osd->setBarItems(nullptr);
}

TEST_F(ShellStyleComponentsTest, TheLayoutLabelHangsFromItsOwnItemWithoutTakingInput)
{
    using Item = shell::MenuBarLevelItems::Item;
    restyle(hung());
    FakeLevelItems items;
    input::KeyboardSettings keyboard(directory.filePath("keyboard.conf"));
    keyboard.setLayoutsApplier([](const auto &, const auto &) { return true; });
    ASSERT_TRUE(keyboard.setLayout("us"));
    shell::Osd osd(shell.get(), std::make_unique<SteppedLevels>());
    osd.setBarItems(&items);
    osd.followKeyboardLayout(keyboard);
    osd.brightnessUp();
    ASSERT_EQ(Item::ControlCenter, items.lit);
    ASSERT_TRUE(keyboard.setLayout("ru"));
    frame();
    ASSERT_TRUE(osd.isShown());
    EXPECT_EQ(Item::KeyboardLayout, items.lit);
    const auto bounds = osd.window()->wmWindow()->bounds();
    EXPECT_EQ(1018 - bounds.width() / 2, bounds.x());
    EXPECT_EQ(32 + shell::Osd::kTopMargin, bounds.y());
    EXPECT_EQ("RU", osd.layoutLabel()->text());
    EXPECT_TRUE(osd.layoutLabel()->isVisible());
    EXPECT_FALSE(osd.slider()->parent()->isVisible());
    ASSERT_TRUE(osd.window()->surface()->inputRegion());
    EXPECT_TRUE(osd.window()->surface()->inputRegion()->isEmpty());
    // With no layout item the card is centered, not hung from an unrelated item.
    items.layoutShown = false;
    ASSERT_TRUE(keyboard.setLayout("de-neo"));
    EXPECT_EQ((1440 - bounds.width()) / 2, osd.window()->wmWindow()->bounds().x());
    EXPECT_FALSE(items.lit);
    osd.volumeUp();
    EXPECT_EQ(Item::Sound, items.lit);
    EXPECT_TRUE(osd.slider()->parent()->isVisible());
    EXPECT_FALSE(osd.layoutLabel()->isVisible());
    osd.setBarItems(nullptr);
}

TEST_F(ShellStyleComponentsTest, ALookHangsTheOsdUnderItsBarItemAsAModule)
{
    using Item = shell::MenuBarLevelItems::Item;
    ShellStyle style = hung();
    style.controlCenter.module.refraction = 20;
    style.controlCenter.moduleRadius = 22;
    restyle(style);
    auto levels = std::make_unique<SteppedLevels>();
    SteppedLevels *values = levels.get();
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));
    ASSERT_TRUE(osd->hangsFromBar());
    FakeLevelItems items;
    osd->setBarItems(&items);
    const compositor::Surface *surface = osd->window()->surface();

    // The volume from the Sound item, centred under it and lighting it: the
    // level's name over a slider, a dot for each key press.
    osd->volumeUp();
    ASSERT_TRUE(osd->isShown());
    frame();
    const base::Rect bounds = osd->window()->wmWindow()->bounds();
    const int width = shell::Osd::kModuleWidth;
    EXPECT_EQ(292, width);
    EXPECT_EQ(base::Rect(1100 + 18 - width / 2, 32 + 6, width, bounds.height()), bounds);
    EXPECT_EQ(Item::Sound, items.lit);
    EXPECT_EQ("Sound", osd->title()->text());
    EXPECT_NEAR(0.40, values->m_volume, 1e-9);
    EXPECT_NEAR(0.40, osd->slider()->visualValue(), 1e-9);
    EXPECT_EQ(25, osd->steps());
    EXPECT_DOUBLE_EQ(10.0 / 25, osd->stepPosition(10));
    EXPECT_FALSE(osd->track()->isVisible());
    EXPECT_EQ(shell::panel::artwork("audio-volume-medium-symbolic", false), osd->slider()->icon());
    // As a slider tile of the Control Center's lays them out.
    EXPECT_EQ(12, osd->slider()->geometry().x);
    EXPECT_EQ(width - 24, osd->slider()->geometry().width);
    EXPECT_EQ(shell::LevelSlider::kHeight, osd->slider()->geometry().height);
    EXPECT_LT(osd->title()->geometry().y, osd->slider()->geometry().y);
    EXPECT_LT(osd->slider()->geometry().y + osd->slider()->geometry().height + 6, bounds.height());
    // A module of the Control Center's on its own: the modules' glass and
    // corner, and no shadow.
    EXPECT_EQ(shell::panel::moduleGlass(), surface->glass());
    EXPECT_FLOAT_EQ(shell::glassFixed(20), surface->glass().displacement);
    EXPECT_EQ(base::Rect(0, 0, width, bounds.height()), surface->backgroundBlurRect());
    EXPECT_EQ(22, surface->backgroundBlurRadius());
    EXPECT_FALSE(surface->castsShadow());

    // Brightness from the Control Center's item.
    osd->brightnessUp();
    EXPECT_EQ(base::Rect(1180 + 18 - width / 2, 32 + 6, width, bounds.height()), osd->window()->wmWindow()->bounds());
    EXPECT_EQ(Item::ControlCenter, items.lit);
    EXPECT_EQ("Display", osd->title()->text());
    EXPECT_EQ(69, values->m_brightness);
    EXPECT_EQ(16, osd->steps());

    // Without a Sound item, the volume goes there too.
    items.soundShown = false;
    osd->volumeUp();
    EXPECT_EQ(Item::ControlCenter, items.lit);

    // The bar opening something else sends it away, the item dark again.
    osd->dismiss();
    EXPECT_EQ(std::nullopt, items.lit);
    EXPECT_FALSE(osd->isShown());

    // With the Control Center open the keys move its own sliders: nothing
    // hangs. The Sound panel does so for the volume alone.
    items.soundShown = true;
    items.controlCenterOpen = true;
    osd->volumeUp();
    osd->brightnessUp();
    EXPECT_FALSE(osd->isShown());
    EXPECT_NEAR(0.48, values->m_volume, 1e-9);
    // It has no keyboard backlight: that still shows, its dots where the
    // presses land.
    osd->keyboardBrightnessUp();
    EXPECT_TRUE(osd->isShown());
    EXPECT_EQ("Keyboard Brightness", osd->title()->text());
    ASSERT_EQ(2, values->m_keyboard);
    ASSERT_EQ(8, osd->steps());
    EXPECT_DOUBLE_EQ(2.0 / 15, osd->stepPosition(1));
    EXPECT_DOUBLE_EQ(1, osd->stepPosition(8));
    osd->dismiss();
    items.controlCenterOpen = false;
    items.soundOpen = true;
    osd->volumeUp();
    EXPECT_FALSE(osd->isShown());
    osd->brightnessUp();
    EXPECT_TRUE(osd->isShown());
    EXPECT_EQ(Item::ControlCenter, items.lit);

    // Over full-screen content the bar is away: centred across the screen,
    // no item lit.
    items.soundOpen = false;
    bool covered = true;
    osd->setBarCovered([&covered](const base::Rect &) { return covered; });
    osd->volumeUp();
    EXPECT_EQ((1440 - width) / 2, osd->window()->wmWindow()->bounds().x());
    EXPECT_EQ(std::nullopt, items.lit);
    covered = false;
    osd->volumeUp();
    EXPECT_EQ(Item::Sound, items.lit);

    // The look's own OSD material goes over the modules' glass, and its
    // radius over theirs.
    style.osd.material.blur = 2;
    style.osd.radius = 12;
    restyle(style);
    EXPECT_FLOAT_EQ(shell::glassFixed(2), surface->glass().blurSigma);
    EXPECT_FLOAT_EQ(shell::glassFixed(20), surface->glass().displacement);
    EXPECT_EQ(12, surface->backgroundBlurRadius());

    // Back at the top it is the track again, in its own glass.
    osd->volumeUp();
    ASSERT_TRUE(osd->isShown());
    restyle({});
    EXPECT_FALSE(osd->isShown());
    EXPECT_FALSE(osd->hangsFromBar());
    osd->volumeUp();
    EXPECT_EQ(base::Size(shell::Osd::kWidth, shell::Osd::kHeight), osd->window()->wmWindow()->bounds().size());
    EXPECT_EQ(18, surface->backgroundBlurRadius());
    EXPECT_TRUE(surface->castsShadow());
    EXPECT_TRUE(osd->track()->isVisible());
    osd->setBarCovered(nullptr);
    osd->setBarItems(nullptr);
}

TEST_F(ShellStyleComponentsTest, TheControlCenterKeepsItsMarginAndShadowThroughAMorph)
{
    using Panel = shell::MenuBarPanels::Panel;
    ShellStyle style;
    style.controlCenter.details = DetailsStyle::FromModule;
    style.controlCenter.presence = presence();
    shell::ShellWindow bar(shell.get(), wm::WindowRole::Panel);
    bar.setContentView(std::make_unique<ui::View>());
    bar.setFocusPolicy(wm::FocusPolicy::NoFocus);
    bar.setGeometry(base::Rect(0, 0, kOutput.width(), 32));
    bar.setExclusiveZone(wm::ScreenEdge::Top, 32);
    bar.show();
    auto *center = shell->addComponent(
            std::make_unique<shell::ControlCenter>(shell.get(), std::make_unique<test::FakeServices>(), nullptr));
    frame();

    struct Case {
        ModulesStyle modules;
        int width;
        int margin;
        bool left;
    };
    const Case cases[] = {
        {ModulesStyle::Separate, 292, 16, true},
        {ModulesStyle::Separate, 292, 16, false},
        {ModulesStyle::Grouped, 330, 6, true},
        {ModulesStyle::Grouped, 330, 6, false},
    };
    for (const auto &row : cases) {
        style.controlCenter.modules = row.modules;
        restyle(style);
        const int anchor = row.left ? 0 : kOutput.width() - row.width - 4;
        center->openPanel(Panel::ControlCenter, &bar, base::Rect(anchor, 0, 40, 32));
        frame();
        auto *window = center->popupWindow(Panel::ControlCenter);
        const auto *surface = window->surface();
        const int x = row.left ? row.margin : kOutput.width() - row.width - row.margin;
        EXPECT_EQ(x, window->drawnBounds().x());
        EXPECT_EQ(0, surface->shadowOpacity());
        frames(std::chrono::milliseconds(400));
        EXPECT_EQ(1, surface->shadowOpacity());

        center->controlCenterView()->onSoundDetail();
        frames(std::chrono::milliseconds(80));
        auto *pager = center->controlCenterPager();
        EXPECT_TRUE(pager->holdsMorphRoom());
        EXPECT_EQ(0, pager->morphPanelRect().x);
        EXPECT_EQ(x, window->drawnBounds().x());
        EXPECT_EQ(row.width, window->drawnBounds().width());
        center->closePanels();
        frames(std::chrono::milliseconds(64));
        EXPECT_GT(surface->shadowOpacity(), 0);
        EXPECT_LT(surface->shadowOpacity(), 1);
        frames(std::chrono::milliseconds(300));
        test::runFor(std::chrono::milliseconds(5));
    }
}

TEST_F(ShellStyleComponentsTest, BesideSeparateModulesAHungOsdIsLaidOutAsOneOfThem)
{
    ShellStyle style = hung();
    style.controlCenter.modules = ModulesStyle::Separate;
    style.controlCenter.module.refraction = 20;
    style.controlCenter.moduleRadius = 22;
    style.osd.presence = presence();
    style.osd.presence->swell = -0.04;
    style.osd.presence->rise = 1.28;
    restyle(style);
    auto levels = std::make_unique<SteppedLevels>();
    SteppedLevels *values = levels.get();
    values->m_sinkName = "Speakers";
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));
    FakeLevelItems items;
    osd->setBarItems(&items);
    const compositor::Surface *surface = osd->window()->surface();

    // One cell high and as wide as the modules' grid: the output's name over
    // a thin line with a speaker at each end.
    osd->volumeUp();
    ASSERT_TRUE(osd->isShown());
    EXPECT_EQ(0, surface->shadowOpacity());
    frames(std::chrono::milliseconds(600));
    EXPECT_EQ(1, surface->shadowOpacity());
    const base::Rect bounds = osd->window()->wmWindow()->bounds();
    EXPECT_EQ(base::Size(292, 64), bounds.size());
    EXPECT_EQ("Speakers", osd->title()->text());
    EXPECT_TRUE(osd->slider()->isLine());
    EXPECT_EQ(shell::panel::artwork("audio-volume-low-symbolic", false), osd->lowIcon()->file());
    EXPECT_EQ(shell::panel::artwork("audio-volume-high-symbolic", false), osd->highIcon()->file());
    EXPECT_EQ(ui::RectF(16, 42 - 6, 12, 12), osd->lowIcon()->geometry());
    EXPECT_EQ(ui::RectF(292 - 12 - 18, 42 - 9, 18, 18), osd->highIcon()->geometry());
    EXPECT_EQ(42, osd->slider()->geometry().y + osd->slider()->geometry().height / 2);
    EXPECT_EQ(0, osd->slider()->knobOpacity());

    // Whole, it is one piece of the modules' glass with their corner, and no
    // frost around it.
    ASSERT_EQ(1u, surface->backgroundBlurItems().size());
    const render::BackdropItem whole = surface->backgroundBlurItems()[0];
    EXPECT_EQ(base::RectF(0, 0, 292, 64), whole.rect);
    EXPECT_EQ(22, whole.radius);
    ASSERT_TRUE(whole.glass);
    EXPECT_EQ(shell::panel::moduleGlass(), *whole.glass);
    EXPECT_EQ(0, surface->glass().auraSpread);
    EXPECT_FALSE(surface->castsShadow());

    // Going, the glass follows its content: a little smaller about its
    // centre, hung from the same top, its corner with it.
    osd->dismiss();
    frames(std::chrono::milliseconds(100));
    ASSERT_TRUE(osd->isClosing());
    EXPECT_GT(surface->shadowOpacity(), 0);
    EXPECT_LT(surface->shadowOpacity(), 1);
    ASSERT_EQ(1u, surface->backgroundBlurItems().size());
    const render::BackdropItem going = surface->backgroundBlurItems()[0];
    EXPECT_LT(going.rect.width(), 292);
    EXPECT_LT(going.rect.height(), 64);
    EXPECT_NEAR(146, going.rect.x() + going.rect.width() / 2, 0.01);
    EXPECT_NEAR(0, going.rect.y(), 0.01);
    EXPECT_NEAR(22 * going.rect.height() / 64, going.radius, 0.01);
    ASSERT_TRUE(going.glass);
    EXPECT_LT(going.glass->tintAlpha, whole.glass->tintAlpha);
    frames(std::chrono::milliseconds(400));
    EXPECT_FALSE(osd->isShown());

    // Grouped modules again: the capsule slider on the window's own glass.
    style.controlCenter.modules = ModulesStyle::Grouped;
    restyle(style);
    osd->volumeUp();
    frames(std::chrono::milliseconds(600));
    EXPECT_FALSE(osd->slider()->isLine());
    EXPECT_EQ("Sound", osd->title()->text());
    EXPECT_TRUE(surface->backgroundBlurItems().empty());
    EXPECT_EQ(22, surface->backgroundBlurRadius());
}

TEST_F(ShellStyleComponentsTest, AHungOsdGoesAtOnceWithItsBarWithoutCallingIt)
{
    restyle(hung());
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::make_unique<SteppedLevels>()));
    FakeLevelItems items;
    osd->setBarItems(&items);
    osd->volumeUp();
    ASSERT_EQ(shell::MenuBarLevelItems::Item::Sound, items.lit);

    osd->setBarItems(nullptr);
    EXPECT_FALSE(osd->isShown());
    EXPECT_EQ(shell::MenuBarLevelItems::Item::Sound, items.lit);

    // With no bar to hang from, at the top centre.
    osd->volumeUp();
    EXPECT_EQ((1440 - shell::Osd::kModuleWidth) / 2, osd->window()->wmWindow()->bounds().x());
}

TEST_F(ShellStyleComponentsTest, ALookChangeWhileTheOsdHangsLeavesItsItemDark)
{
    restyle(hung());
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::make_unique<SteppedLevels>()));
    FakeLevelItems items;
    osd->setBarItems(&items);
    osd->volumeUp();
    ASSERT_EQ(shell::MenuBarLevelItems::Item::Sound, items.lit);

    restyle({});
    EXPECT_FALSE(osd->isShown());
    EXPECT_EQ(std::nullopt, items.lit);

    // Back at the top a key lights nothing.
    osd->volumeUp();
    EXPECT_TRUE(osd->isShown());
    EXPECT_EQ(std::nullopt, items.lit);
    osd->setBarItems(nullptr);
}

TEST_F(ShellStyleComponentsTest, AHungOsdStaysUnderThePointerAndItsSliderSetsTheLevel)
{
    checkHungOsdPointer(false);
}

TEST_F(ShellStyleComponentsTest, AHungOsdWithPresenceAndALensStaysUnderThePointerAndItsSliderSetsTheLevel)
{
    checkHungOsdPointer(true);
}

void ShellStyleComponentsTest::checkHungOsdPointer(bool withPresenceAndLens)
{
    ShellStyle style = hung();
    if (withPresenceAndLens) {
        style.osd.presence = presence();
        style.controlCenter.knob = KnobStyle::Lens;
    }
    restyle(style);
    auto levels = std::make_unique<SteppedLevels>();
    SteppedLevels *values = levels.get();
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));
    osd->volumeUp();
    frames(std::chrono::milliseconds(500));
    const base::Rect bounds = osd->window()->geometry();
    const std::chrono::milliseconds gone = shell::Osd::kHideDelay + std::chrono::milliseconds(500);

    // Its knob shows only under the pointer, which holds it open.
    EXPECT_EQ(0, osd->slider()->knobOpacity());
    move(1, bounds.x() + 20, bounds.y() + 8);
    frames(std::chrono::milliseconds(300));
    EXPECT_EQ(1, osd->slider()->knobOpacity());
    frames(gone);
    EXPECT_TRUE(osd->isShown());
    EXPECT_FALSE(osd->isClosing());

    const ui::RectF slider = osd->slider()->geometry();
    const ui::PointF origin = osd->slider()->mapToWindow({0, 0});
    move(2, bounds.x() + origin.x + slider.width * 0.75, bounds.y() + origin.y + slider.height / 2);
    button(3, true);
    frames(std::chrono::milliseconds(200));
    ASSERT_TRUE(osd->slider()->isPressed());
    EXPECT_GT(values->m_volume, 0.7);
    EXPECT_LT(values->m_volume, 0.8);
    EXPECT_EQ(withPresenceAndLens ? 1u : 0u, osd->window()->surface()->contentGlassItems().size());

    // Opening a bar item mid-drag dismisses the OSD without a button release.
    osd->dismiss();
    if (withPresenceAndLens) {
        EXPECT_TRUE(osd->isClosing());
        frames(std::chrono::milliseconds(500));
    }
    EXPECT_FALSE(osd->isShown());
    EXPECT_FALSE(osd->slider()->isPressed());
    EXPECT_EQ(0, osd->slider()->lift());
    button(4, false);

    // Left alone it goes after its delay.
    move(5, 10, 500);
    osd->volumeUp();
    frames(std::chrono::milliseconds(300));
    EXPECT_EQ(0, osd->slider()->knobOpacity());
    frames(gone);
    EXPECT_FALSE(osd->isShown());

    if (!withPresenceAndLens)
        return;

    // Asked for again as it goes, it turns back from where it is.
    osd->volumeUp();
    frames(std::chrono::milliseconds(500));
    osd->dismiss();
    frames(std::chrono::milliseconds(80));
    ASSERT_TRUE(osd->isClosing());
    const float going = osd->window()->surface()->glass().displacement;
    osd->volumeUp();
    frames(std::chrono::milliseconds(16));
    EXPECT_FALSE(osd->isClosing());
    EXPECT_NEAR(going, osd->window()->surface()->glass().displacement, 4);
    frames(std::chrono::milliseconds(500));
    EXPECT_EQ(shell::panel::moduleGlass(), osd->window()->surface()->glass());
}

TEST_F(ShellStyleComponentsTest, AHungOsdTakesNoInputWhileItsPresenceTakesItOut)
{
    ShellStyle style = hung();
    style.osd.presence = presence();
    restyle(style);
    auto levels = std::make_unique<SteppedLevels>();
    SteppedLevels *values = levels.get();
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));
    const compositor::Surface *surface = osd->window()->surface();
    const ui::View *content = osd->window()->window()->contentView();
    osd->volumeUp();
    frames(std::chrono::milliseconds(400));
    ASSERT_EQ(1, content->opacity());
    EXPECT_FALSE(surface->inputRegion());
    const base::Rect bounds = osd->window()->geometry();
    const ui::RectF slider = osd->slider()->geometry();
    const ui::PointF origin = osd->slider()->mapToWindow({0, 0});

    // Going, a press on its slider sets nothing and holds nothing.
    ASSERT_TRUE(test::runUntil([&] { return osd->isClosing(); }));
    frames(std::chrono::milliseconds(48));
    ASSERT_TRUE(osd->isShown());
    ASSERT_LT(content->opacity(), 1);
    ASSERT_TRUE(surface->inputRegion());
    EXPECT_TRUE(surface->inputRegion()->isEmpty());
    const double level = values->m_volume;
    move(1, bounds.x() + origin.x + slider.width * 0.9, bounds.y() + origin.y + slider.height / 2);
    button(2, true);
    frames(std::chrono::milliseconds(32));
    EXPECT_FALSE(osd->slider()->isPressed());
    EXPECT_EQ(level, values->m_volume);

    // A look change meanwhile leaves it so.
    restyle(style);
    ASSERT_TRUE(osd->isShown());
    ASSERT_TRUE(surface->inputRegion());
    EXPECT_TRUE(surface->inputRegion()->isEmpty());
    button(3, false);
    move(4, 10, 500);

    // Asked for again, it turns back and takes input.
    osd->volumeUp();
    EXPECT_FALSE(surface->inputRegion());
    frames(shell::Osd::kHideDelay + std::chrono::milliseconds(400));
    EXPECT_FALSE(osd->isShown());

    // And so it does shown anew.
    osd->volumeUp();
    ASSERT_TRUE(osd->isShown());
    EXPECT_FALSE(surface->inputRegion());
}

TEST_F(ShellStyleComponentsTest, AHungOsdWearsTheControlCentersPalette)
{
    ASSERT_FALSE(ui::Theme::current().darkMode);
    ShellStyle style = hung();
    style.controlCenter.appearance = PanelAppearance::Dark;
    style.controlCenter.module.tintDark = GlassColor {0.2, 0.2, 0.2, 0.25};
    restyle(style);
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::make_unique<SteppedLevels>()));
    osd->toggleMicrophoneMute();
    ASSERT_TRUE(osd->isShown());
    EXPECT_EQ("Microphone", osd->title()->text());
    EXPECT_TRUE(shell::panel::dark(osd->title()));
    EXPECT_EQ(ui::Theme::dark().text, shell::panel::ink(osd->slider()));
    EXPECT_NEAR(0.25, osd->window()->surface()->glass().tintAlpha, 0.002);
    // No key steps the microphone's level, and nothing here sets it.
    EXPECT_EQ(0, osd->steps());
    EXPECT_FALSE(osd->slider()->isEnabled());
}
