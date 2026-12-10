// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <array>
#include <chrono>
#include <memory>

#include <gtest/gtest.h>

#include "compositor/compositor.h"
#include "compositor/surface.h"
#include "decoration/decoration_theme.h"
#include "fake_renderer.h"
#include "input/input_manager.h"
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
#include "shell/osd/osd.h"
#include "shell/shell.h"
#include "shell/shell_data.h"
#include "shell/shell_host.h"
#include "shell/shell_style.h"
#include "shell/shell_window.h"
#include "shell_test_util.h"
#include "temporary_directory.h"
#include "ui/embedded_window.h"
#include "ui/theme.h"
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

    void frame() { compositor.updateTextures(renderer); }

    void move(int ms, double x, double y)
    {
        input.onPointerMotionAbsolute(input::Timestamp(std::chrono::milliseconds(ms)), {x, y});
    }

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

} // namespace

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
        frame();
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
    EXPECT_FLOAT_EQ(shell::glassFixed(1.2), tooltipWindow(dock)->surface()->glass().saturation);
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
    EXPECT_FLOAT_EQ(shell::glassFixed(6), builtIn.blurSigma);
    EXPECT_EQ(1, builtIn.opacity);
    EXPECT_EQ(1, content->opacity());
    EXPECT_TRUE(content->transform().isIdentity());
    EXPECT_FALSE(content->isLayered());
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
    test::runFor(shell::Osd::kHideDelay - std::chrono::milliseconds(100));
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
    frames(std::chrono::milliseconds(320));
    EXPECT_EQ(whole, surface->glass());
    EXPECT_EQ(1, content->opacity());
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
    test::runFor(shell::Osd::kHideDelay - std::chrono::milliseconds(100));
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
