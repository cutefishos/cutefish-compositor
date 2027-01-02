// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <utility>
#include <vector>

#include <linux/input-event-codes.h>

#include <gtest/gtest.h>

#include "base/dbus.h"
#include "compositor/compositor.h"
#include "core/main_loop.h"
#include "compositor/surface.h"
#include "fake_control_center_services.h"
#include "fake_renderer.h"
#include "input/input_manager.h"
#include "input/seat.h"
#include "loop_test_util.h"
#include "render/renderer.h"
#include "scene/node.h"
#include "scene/scene.h"
#include "shell/controlcenter/control_center.h"
#include "shell/controlcenter/control_center_view.h"
#include "shell/controlcenter/level_slider.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/controlcenter/power_dialog.h"
#include "shell/controlcenter/status_panel.h"
#include "shell/controlcenter/tiles.h"
#include "shell/osd/level_track.h"
#include "shell/shell.h"
#include "shell/shell_data.h"
#include "shell/shell_style.h"
#include "shell/shell_window.h"
#include "shell/menubar/menu_bar.h"
#include "shell/menubar/menu_bar_window.h"
#include "shell/menubar/status_icon.h"
#include "shell_test_util.h"
#include "temporary_directory.h"
#include "ui/application.h"
#include "ui/dialog_window.h"
#include "ui/icon.h"
#include "ui/label.h"
#include "ui/switch.h"
#include "ui/theme.h"
#include "ui/window.h"
#include "wm/stacking.h"
#include "wm/window.h"
#include "wm/window_manager.h"

using namespace cutefish;
using Panel = shell::MenuBarPanels::Panel;

namespace {

input::Timestamp at(int ms)
{
    return input::Timestamp(std::chrono::milliseconds(ms));
}

const base::Rect kOutput(0, 0, 1440, 960);
constexpr int kMenuBar = 32;
constexpr int kDock = 92;

using FakeServices = test::FakeServices;

shell::WirelessNetwork network(const std::string &name, shell::WirelessNetwork::State state,
                               shell::WirelessNetwork::Security security, const std::string &connection = {})
{
    shell::WirelessNetwork result;
    result.key = name;
    result.name = name;
    result.icon = "network-wireless-connected-66";
    result.state = state;
    result.security = security;
    result.connectionPath = connection;
    result.devicePath = "/dev/1";
    result.specificPath = "/ap/" + name;
    return result;
}

class ControlCenterTest : public testing::Test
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
    std::unique_ptr<shell::ShellWindow> bar;
    FakeServices *services = nullptr;
    shell::ControlCenter *center = nullptr;
    int dock = 0;
    int time = 1000;

    void SetUp() override
    {
        shell::setShellDataDirectoryForTesting(CUTEFISH_SOURCE_DIR "/data/shell");
        scene.setSize(kOutput.size());
        manager.setOutputBounds(kOutput);
        manager.setExclusiveZone(&dock, wm::ScreenEdge::Bottom, kDock);
        input.setBounds(kOutput.size());
        input.setEventSink(&manager);
        shell::ShellEnvironment environment {&compositor, &manager, &seat};
        environment.servicesSettings = directory.filePath("services.conf");
        shell = std::make_unique<shell::Shell>(environment);
        shell->setApplications(std::make_unique<test::FakeApplications>());
        shell->setTaskWindows(std::make_unique<test::FakeTaskWindows>());

        bar = std::make_unique<shell::ShellWindow>(shell.get(), wm::WindowRole::Panel);
        bar->setContentView(std::make_unique<ui::View>());
        bar->setFocusPolicy(wm::FocusPolicy::NoFocus);
        bar->setGeometry(base::Rect(0, 0, kOutput.width(), kMenuBar));
        bar->setExclusiveZone(wm::ScreenEdge::Top, kMenuBar);
        bar->show();

        auto fake = std::make_unique<FakeServices>();
        services = fake.get();
        center = shell->addComponent(std::make_unique<shell::ControlCenter>(shell.get(), std::move(fake), nullptr));
        frame();
    }

    void TearDown() override
    {
        // The bar outlives the panels hanging from it, the shell the bar.
        center->closePanels();
        test::runFor(std::chrono::milliseconds(5));
        center = nullptr;
        bar.reset();
        shell.reset();
        seat.shutdown();
    }

    // The panels animate on the frame times this clock gives them, so a busy
    // machine runs them no faster through frames() than an idle one.
    double frameTime = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now().time_since_epoch()).count();

    void frame()
    {
        renderer.frameTime = frameTime;
        compositor.updateTextures(renderer);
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
        presence.swell = 0.01;
        presence.rise = 2;
        return presence;
    }

    void move(double x, double y) { input.onPointerMotionAbsolute(at(time += 5), {x, y}); }

    void press(double x, double y)
    {
        move(x, y);
        input.onPointerButton(at(time += 5), BTN_LEFT, true);
    }

    void release() { input.onPointerButton(at(time += 5), BTN_LEFT, false); }

    void click(double x, double y)
    {
        press(x, y);
        release();
        frame();
    }

    void key(uint32_t code)
    {
        input.onKey(at(time += 5), code, true);
        input.onKey(at(time += 5), code, false);
    }

    // x from the right edge.
    base::Rect item(int fromRight, int width = 40) const
    {
        return base::Rect(kOutput.width() - fromRight, 0, width, kMenuBar);
    }

    base::PointF centre(Panel panel, const ui::View *view) const
    {
        const ui::PointF origin = view->mapToWindow({0, 0});
        const base::Rect popup = center->popupWindow(panel)->drawnBounds();
        return {popup.x() + origin.x + view->geometry().width / 2, popup.y() + origin.y + view->geometry().height / 2};
    }

    void clickView(Panel panel, const ui::View *view)
    {
        const base::PointF point = centre(panel, view);
        click(point.x(), point.y());
    }

    void clickPlate(const shell::CardItem *card)
    {
        const ui::RectF plate = card->plateRect();
        const ui::PointF origin = card->mapToWindow({plate.x + plate.width / 2, plate.y + plate.height / 2});
        const base::Rect popup = center->popupWindow(Panel::ControlCenter)->drawnBounds();
        click(popup.x() + origin.x, popup.y() + origin.y);
    }

    // In the panel's coordinates.
    void expectFooterGaps(Panel panel, const shell::PanelRow *lastRow)
    {
        expectFooterGaps(center->statusPanel(panel), lastRow);
    }

    void expectFooterGaps(const shell::StatusPanelView *view, const shell::PanelRow *lastRow)
    {
        const double rowBottom = lastRow->mapToWindow({0, lastRow->geometry().height}).y;
        const double badgeBottom = rowBottom - (lastRow->geometry().height - 28) / 2;
        const double line = view->mapToWindow({0, view->footerLineY()}).y;
        const auto *label = static_cast<const ui::Label *>(view->settingsLink()->children().front().get());
        const double baseline = label->mapToWindow({0, 0}).y + label->baselineOffset();
        const double capTop = baseline - label->capHeight();
        // Within the line's snap to whole pixels and the label's.
        EXPECT_NEAR(14, line - badgeBottom, 0.5);
        EXPECT_NEAR(14, capTop - (line + 1), 1);
        EXPECT_NEAR(14, view->contentHeight() - baseline, 1);
    }
};

} // namespace

TEST_F(ControlCenterTest, TheControlCentreHangsBelowTheBarWithThePanelGlass)
{
    int changes = 0;
    base::Subscription subscription = center->panelsChanged.connect([&] { ++changes; });
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    ASSERT_TRUE(center->isOpen(Panel::ControlCenter));
    EXPECT_EQ(1, changes);
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    ASSERT_NE(nullptr, window);
    ASSERT_NE(nullptr, window->wmWindow());
    EXPECT_TRUE(window->wmWindow()->isPopup());
    // 6 from the edge, 6 below the bar.
    const base::Rect bounds = window->drawnBounds();
    EXPECT_EQ(base::Rect(1440 - 330 - 6, 38, 330, bounds.height()), bounds);
    EXPECT_GT(bounds.height(), 400);
    EXPECT_TRUE(window->surface()->glass().enabled);
    EXPECT_EQ(base::Rect(0, 0, 330, bounds.height()), window->surface()->backgroundBlurRect());
    EXPECT_EQ(16, window->surface()->backgroundBlurRadius());

    key(KEY_ESC);
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));
    EXPECT_EQ(2, changes);

    center->openPanel(Panel::ControlCenter, bar.get(), base::Rect(100, 0, 40, kMenuBar));
    frame();
    EXPECT_EQ(103, center->popupWindow(Panel::ControlCenter)->drawnBounds().x());
    click(700, 600);
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));
}

TEST_F(ControlCenterTest, TheControlCentreHangsAboveTheDock)
{
    const int dockTop = kOutput.height() - kDock;
    const base::Rect anchor(1200, dockTop - 40, 40, 28);
    center->openPanelFromDock(Panel::ControlCenter, bar.get(), anchor);
    frame();
    ASSERT_TRUE(center->isOpen(Panel::ControlCenter));
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    ASSERT_NE(nullptr, window);
    const base::Rect bounds = window->drawnBounds();
    EXPECT_GT(bounds.height(), 400);
    EXPECT_GE(bounds.y(), 0);
    // Clear of the dock, like the profile menu.
    EXPECT_LE(bounds.bottom(), dockTop - 6);
    EXPECT_GT(bounds.bottom(), dockTop - 20);
    EXPECT_GE(bounds.x(), 6);
    EXPECT_LE(bounds.right(), kOutput.width() - 6);
}

TEST_F(ControlCenterTest, AStatusPanelHangsAboveTheDock)
{
    const int dockTop = kOutput.height() - kDock;
    center->openPanelFromDock(Panel::Volume, bar.get(), base::Rect(1200, dockTop - 40, 40, 28));
    frame();
    ASSERT_TRUE(center->isOpen(Panel::Volume));
    shell::ShellWindow *window = center->popupWindow(Panel::Volume);
    ASSERT_NE(nullptr, window);
    const base::Rect bounds = window->drawnBounds();
    EXPECT_GT(bounds.height(), 0);
    EXPECT_LE(bounds.bottom(), dockTop - 6);
    EXPECT_GE(bounds.y(), 0);
}

TEST_F(ControlCenterTest, CardsToggleTheirServices)
{
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ControlCenterView *view = center->controlCenterView();
    ASSERT_NE(nullptr, view);
    EXPECT_TRUE(view->wirelessCard()->isChecked());
    EXPECT_TRUE(view->bluetoothCard()->isChecked());
    EXPECT_FALSE(view->doNotDisturbCard()->isChecked());

    clickPlate(view->bluetoothCard());
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_FALSE(services->bluetooth);
    EXPECT_FALSE(view->bluetoothCard()->isChecked());
    EXPECT_FALSE(center->controlCenterPager()->isShowingDetail());
    clickView(Panel::ControlCenter, view->doNotDisturbCard());
    clickView(Panel::ControlCenter, view->cameraCard());
    clickView(Panel::ControlCenter, view->darkModeCard());
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_TRUE(services->dnd);
    EXPECT_TRUE(services->camera);
    EXPECT_EQ(1, services->darkRequested);
    EXPECT_TRUE(view->doNotDisturbCard()->isChecked());

    const int before = center->popupWindow(Panel::ControlCenter)->drawnBounds().height();
    services->wifiAdapter = false;
    services->bluetooth = false;
    services->changed();
    test::runFor(std::chrono::milliseconds(5));
    frame();
    EXPECT_FALSE(view->wirelessCard()->isVisible());
    EXPECT_EQ(before, center->popupWindow(Panel::ControlCenter)->drawnBounds().height());
}

TEST_F(ControlCenterTest, TheWifiBluetoothAndSoundTilesOpenTheirPanelsAsDetailPages)
{
    using State = shell::WirelessNetwork::State;
    using Security = shell::WirelessNetwork::Security;
    services->networks = {network("Office 5G", State::Activated, Security::Password, "/c/1"),
                          network("Cafe", State::Deactivated, Security::None)};
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ControlCenterView *view = center->controlCenterView();
    shell::ControlCenterPager *pager = center->controlCenterPager();
    ASSERT_NE(nullptr, pager);
    shell::CardItem *wireless = view->wirelessCard();
    EXPECT_TRUE(wireless->hasDetail());
    EXPECT_TRUE(view->bluetoothCard()->hasDetail());
    EXPECT_FALSE(view->darkModeCard()->hasDetail());
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    const int mainHeight = window->drawnBounds().height();

    EXPECT_EQ(0, wireless->chevron()->opacity());
    const base::PointF card = centre(Panel::ControlCenter, wireless);
    move(card.x(), card.y());
    frames(std::chrono::milliseconds(200));
    EXPECT_EQ(1, wireless->chevron()->opacity());
    const ui::RectF chevron = wireless->chevron()->geometry();
    EXPECT_DOUBLE_EQ(wireless->geometry().height / 2, chevron.y + chevron.height / 2);
    EXPECT_DOUBLE_EQ(12, wireless->geometry().width - chevron.x - chevron.width);

    const base::Rect popup = window->drawnBounds();
    click(card.x(), card.y());
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_TRUE(services->wireless);
    auto *panel = dynamic_cast<shell::NetworkPanel *>(pager->detailPage());
    ASSERT_NE(nullptr, panel);
    EXPECT_TRUE(pager->isShowingDetail());
    EXPECT_EQ(1, services->scans);
    frames(std::chrono::milliseconds(100));
    EXPECT_GT(pager->progress(), 0);
    EXPECT_LT(pager->progress(), 1);
    EXPECT_GT(panel->opacity(), 0);
    EXPECT_LT(view->opacity(), 1);
    EXPECT_EQ(330, window->drawnBounds().width());
    EXPECT_EQ(1440 - 6, window->drawnBounds().right());
    EXPECT_GT(window->drawnBounds().height(), std::min(mainHeight, int(std::lround(panel->shownBottom()))));
    EXPECT_LT(window->drawnBounds().height(), std::max(mainHeight, int(std::lround(panel->shownBottom()))));
    frames(std::chrono::milliseconds(400));
    EXPECT_EQ(1, pager->progress());
    EXPECT_FALSE(view->isVisible());
    EXPECT_TRUE(panel->transform().isIdentity());
    const int detailHeight = int(std::lround(panel->shownBottom()));
    EXPECT_NE(mainHeight, detailHeight);
    EXPECT_EQ(base::Rect(1440 - 330 - 6, 38, 330, detailHeight), window->drawnBounds());
    EXPECT_EQ(base::Rect(0, 0, 330, detailHeight), window->surface()->backgroundBlurRect());
    ASSERT_EQ(2u, panel->rows().size());
    EXPECT_EQ(330 - 2 * 6, panel->rows()[0]->geometry().width);
    expectFooterGaps(panel, panel->rows().back());

    key(KEY_ESC);
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_TRUE(center->isOpen(Panel::ControlCenter));
    EXPECT_FALSE(pager->isShowingDetail());
    frames(std::chrono::milliseconds(400));
    EXPECT_EQ(nullptr, pager->detailPage());
    EXPECT_TRUE(view->isVisible());
    EXPECT_EQ(1, view->opacity());
    EXPECT_EQ(base::Rect(1440 - 330 - 6, 38, 330, mainHeight), window->drawnBounds());

    shell::TileSlider *sound = view->soundSlider();
    EXPECT_TRUE(sound->hasDetail());
    EXPECT_FALSE(view->brightnessSlider()->hasDetail());
    const base::PointF soundCentre = centre(Panel::ControlCenter, sound);
    move(soundCentre.x(), soundCentre.y());
    frames(std::chrono::milliseconds(200));
    EXPECT_EQ(1, sound->chevron()->opacity());
    const auto *soundTitle = static_cast<const ui::Label *>(sound->children().front().get());
    const ui::RectF soundChevron = sound->chevron()->geometry();
    const double capCentre = soundTitle->geometry().y + soundTitle->baselineOffset() - soundTitle->capHeight() / 2;
    EXPECT_NEAR(capCentre, soundChevron.y + soundChevron.height / 2, 0.5);
    EXPECT_DOUBLE_EQ(12, sound->geometry().width - soundChevron.x - soundChevron.width);
    EXPECT_LE(soundChevron.y + soundChevron.height, sound->slider()->geometry().y);
    const ui::PointF soundOrigin = sound->mapToWindow({soundTitle->geometry().x + 4, soundTitle->geometry().y + 4});
    click(popup.x() + soundOrigin.x, popup.y() + soundOrigin.y);
    frames(std::chrono::milliseconds(400));
    auto *volume = dynamic_cast<shell::VolumePanel *>(pager->detailPage());
    ASSERT_NE(nullptr, volume);
    ASSERT_EQ(2u, volume->rows().size());
    EXPECT_EQ(330 - 2 * 6, volume->rows()[0]->geometry().width);
    EXPECT_EQ(int(std::lround(volume->shownBottom())), window->drawnBounds().height());
    key(KEY_ESC);
    frames(std::chrono::milliseconds(420));
    EXPECT_EQ(nullptr, pager->detailPage());
    EXPECT_TRUE(center->isOpen(Panel::ControlCenter));

    services->devices = {{"/dev/a", "AirPods", "audio-headphones", true, false, 72}};
    shell::CardItem *bluetooth = view->bluetoothCard();
    clickView(Panel::ControlCenter, bluetooth);
    frames(std::chrono::milliseconds(400));
    EXPECT_TRUE(services->bluetooth);
    auto *devices = dynamic_cast<shell::BluetoothPanel *>(pager->detailPage());
    ASSERT_NE(nullptr, devices);
    ASSERT_EQ(1u, devices->rows().size());
    clickView(Panel::ControlCenter, devices->settingsLink());
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));
    EXPECT_EQ((std::vector<std::string> {"-m", "bluetooth"}), services->settings.back());
}

TEST_F(ControlCenterTest, SlidersMoveTheLevelsAndTheMediaCardControlsThePlayer)
{
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ControlCenterView *view = center->controlCenterView();
    shell::LevelSlider *sound = view->soundSlider()->slider();
    EXPECT_NEAR(0.36, sound->position(), 1e-9);

    const ui::PointF origin = sound->mapToWindow({0, 0});
    const base::Rect popup = center->popupWindow(Panel::ControlCenter)->drawnBounds();
    const double travel = sound->geometry().width - sound->geometry().height;
    click(popup.x() + origin.x + sound->geometry().height / 2 + travel * 0.5, popup.y() + origin.y + 11);
    EXPECT_NEAR(0.5, services->volumeValue, 0.011);
    EXPECT_FALSE(services->mutedValue);

    input.onPointerAxis(at(time += 5), base::PointF(0, -10), true);
    frame();
    EXPECT_NEAR(0.55, services->volumeValue, 0.011);

    shell::LevelSlider *display = view->brightnessSlider()->slider();
    const ui::PointF displayOrigin = display->mapToWindow({0, 0});
    click(popup.x() + displayOrigin.x + display->geometry().height / 2, popup.y() + displayOrigin.y + 11);
    EXPECT_EQ(1, services->brightnessWrites);
    EXPECT_EQ(1, services->brightnessValue);

    shell::MediaTile *media = view->media();
    EXPECT_FALSE(media->playButton()->isEnabled());
    EXPECT_DOUBLE_EQ(0.35, media->playButton()->opacity());
    services->mediaState.hasPlayer = true;
    services->mediaState.playing = true;
    services->mediaState.title = "Song";
    services->mediaState.canControl = true;
    services->mediaState.canPause = true;
    services->mediaState.canGoNext = true;
    services->changed();
    test::runFor(std::chrono::milliseconds(5));
    frame();
    EXPECT_TRUE(media->playButton()->isEnabled());
    EXPECT_FALSE(media->previousButton()->isEnabled());
    clickView(Panel::ControlCenter, media->playButton());
    clickView(Panel::ControlCenter, media->nextButton());
    clickView(Panel::ControlCenter, media->previousButton());
    EXPECT_EQ((std::vector<std::string> {"pause", "next"}), services->media_);
}

TEST_F(ControlCenterTest, TheWifiPanelListsNetworksAndJoinsThem)
{
    using State = shell::WirelessNetwork::State;
    using Security = shell::WirelessNetwork::Security;
    services->networks = {network("Office 5G", State::Activated, Security::Password, "/c/1"),
                          network("Cafe", State::Deactivated, Security::None),
                          network("Home", State::Deactivated, Security::Password),
                          network("Busy", State::Activating, Security::Password, "/c/2")};
    center->openPanel(Panel::Network, bar.get(), item(293));
    frame();
    shell::ShellWindow *window = center->popupWindow(Panel::Network);
    ASSERT_NE(nullptr, window);
    const base::Rect bounds = window->drawnBounds();
    auto *panel = static_cast<shell::NetworkPanel *>(center->statusPanel(Panel::Network));
    const int shown = int(std::lround(panel->shownBottom()));
    EXPECT_EQ(int(panel->contentHeight()), shown);
    EXPECT_EQ(base::Rect(1440 - 320 - 6, 38, 320, shown), bounds);
    EXPECT_EQ(base::Rect(1440 - 320 - 6, 38, 320, 960 - kMenuBar - kDock - 12),
              center->panelGeometry(Panel::Network, bar.get(), item(293)));
    EXPECT_EQ(base::Rect(0, 0, 320, shown), window->surface()->backgroundBlurRect());
    EXPECT_FALSE(window->surface()->inputRegion());
    EXPECT_EQ(1, services->scans);

    ASSERT_EQ(4u, panel->rows().size());
    EXPECT_TRUE(panel->rows()[0]->isActive());
    expectFooterGaps(Panel::Network, panel->rows().back());
    EXPECT_FALSE(panel->rows()[1]->isActive());
    clickView(Panel::Network, panel->rows()[1]);
    clickView(Panel::Network, panel->rows()[3]);
    EXPECT_EQ((std::vector<std::string> {"Cafe"}), services->activated);
    EXPECT_TRUE(center->isOpen(Panel::Network));
    clickView(Panel::Network, panel->rows()[2]);
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_FALSE(center->isOpen(Panel::Network));

    center->openPanel(Panel::Network, bar.get(), item(293));
    frame();
    panel = static_cast<shell::NetworkPanel *>(center->statusPanel(Panel::Network));
    const double open = panel->shownBottom();
    clickView(Panel::Network, panel->wirelessSwitch());
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_FALSE(services->wireless);
    frames(std::chrono::milliseconds(100));
    EXPECT_LT(panel->shownBottom(), open);
    EXPECT_GT(panel->shownBottom(), panel->contentHeight());
    window = center->popupWindow(Panel::Network);
    const int shrinking = int(std::lround(panel->shownBottom()));
    EXPECT_EQ(shrinking, window->geometry().height());
    EXPECT_EQ(base::Rect(0, 0, 320, shrinking), window->surface()->backgroundBlurRect());
    frames(std::chrono::milliseconds(400));
    EXPECT_DOUBLE_EQ(panel->contentHeight(), panel->shownBottom());
    EXPECT_EQ(int(panel->contentHeight()), window->geometry().height());

    clickView(Panel::Network, panel->settingsLink());
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_FALSE(center->isOpen(Panel::Network));
    EXPECT_EQ((std::vector<std::string> {"-m", "wlan"}), services->settings.back());
}

TEST_F(ControlCenterTest, TheBluetoothPanelListsPairedDevicesAndConnectsThem)
{
    services->devices = {{"/dev/a", "AirPods", "audio-headphones", true, false, 72},
                         {"/dev/b", "Mouse", "input-mouse", false, false, -1},
                         {"/dev/c", "Keyboard", "input-keyboard", false, true, 40}};
    center->openPanel(Panel::Bluetooth, bar.get(), item(333));
    frame();
    auto *panel = static_cast<shell::BluetoothPanel *>(center->statusPanel(Panel::Bluetooth));
    ASSERT_NE(nullptr, panel);
    EXPECT_TRUE(panel->bluetoothSwitch()->isChecked());
    ASSERT_EQ(3u, panel->rows().size());
    EXPECT_TRUE(panel->rows()[0]->isActive());
    EXPECT_FALSE(panel->rows()[1]->isActive());
    expectFooterGaps(Panel::Bluetooth, panel->rows().back());

    clickView(Panel::Bluetooth, panel->rows()[0]);
    clickView(Panel::Bluetooth, panel->rows()[1]);
    clickView(Panel::Bluetooth, panel->rows()[2]);
    EXPECT_EQ((std::vector<std::pair<std::string, bool>> {{"/dev/a", false}, {"/dev/b", true}}),
              services->connections);

    services->slowBluetooth = true;
    const double open = panel->contentHeight();
    clickView(Panel::Bluetooth, panel->bluetoothSwitch());
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_TRUE(services->bluetooth);
    EXPECT_FALSE(panel->bluetoothSwitch()->isChecked());
    EXPECT_LT(panel->contentHeight(), open);
    services->changed();
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_FALSE(panel->bluetoothSwitch()->isChecked());
    services->bluetooth = false;
    services->changed();
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_FALSE(panel->bluetoothSwitch()->isChecked());

    clickView(Panel::Bluetooth, panel->settingsLink());
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_FALSE(center->isOpen(Panel::Bluetooth));
    EXPECT_EQ((std::vector<std::string> {"-m", "bluetooth"}), services->settings.back());
}

TEST_F(ControlCenterTest, TheSoundAndBatteryPanelsPickOutputsAndModes)
{
    center->openPanel(Panel::Volume, bar.get(), item(333));
    frame();
    auto *volume = static_cast<shell::VolumePanel *>(center->statusPanel(Panel::Volume));
    ASSERT_EQ(2u, volume->rows().size());
    EXPECT_TRUE(volume->rows()[0]->isActive());
    expectFooterGaps(Panel::Volume, volume->rows().back());
    clickView(Panel::Volume, volume->rows()[0]);
    EXPECT_EQ(-1, services->defaultRequested);
    clickView(Panel::Volume, volume->rows()[1]);
    EXPECT_EQ(2, services->defaultRequested);

    center->closePanels();
    test::runFor(std::chrono::milliseconds(5));
    center->openPanel(Panel::Battery, bar.get(), item(247));
    frame();
    EXPECT_FALSE(center->isOpen(Panel::Volume));
    auto *battery = static_cast<shell::BatteryPanel *>(center->statusPanel(Panel::Battery));
    ASSERT_EQ(3u, battery->rows().size());
    EXPECT_TRUE(battery->rows()[0]->isVisible());
    EXPECT_TRUE(battery->rows()[1]->isActive());
    EXPECT_FALSE(battery->rows()[2]->isVisible());
    expectFooterGaps(Panel::Battery, battery->rows()[1]);
    clickView(Panel::Battery, battery->rows()[0]);
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_EQ("power-saver", services->profile);
    EXPECT_TRUE(battery->rows()[0]->isActive());
}

TEST_F(ControlCenterTest, LanguageChangeKeepsTheOpenPanels)
{
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ControlCenterView *view = center->controlCenterView();
    ASSERT_NE(nullptr, view);
    const int height = center->popupWindow(Panel::ControlCenter)->drawnBounds().height();
    ui::Application::instance()->languageChanged.emit();
    test::runFor(std::chrono::milliseconds(5));
    frame();
    EXPECT_TRUE(center->isOpen(Panel::ControlCenter));
    EXPECT_EQ(view, center->controlCenterView());
    EXPECT_EQ(height, center->popupWindow(Panel::ControlCenter)->drawnBounds().height());
    EXPECT_TRUE(view->wirelessCard()->isChecked());
    center->closePanels();
    test::runFor(std::chrono::milliseconds(5));

    center->openPanel(Panel::Battery, bar.get(), item(247));
    frame();
    auto *battery = static_cast<shell::BatteryPanel *>(center->statusPanel(Panel::Battery));
    ASSERT_NE(nullptr, battery);
    ui::Application::instance()->languageChanged.emit();
    test::runFor(std::chrono::milliseconds(5));
    frame();
    EXPECT_TRUE(center->isOpen(Panel::Battery));
    EXPECT_EQ(battery, center->statusPanel(Panel::Battery));
    ASSERT_EQ(3u, battery->rows().size());
    EXPECT_TRUE(battery->rows()[1]->isActive());
    EXPECT_FALSE(battery->rows()[2]->isVisible());
}

TEST_F(ControlCenterTest, TheBarIndicatorsFollowTheServices)
{
    int changes = 0;
    base::Subscription subscription = center->MenuBarIndicators::changed.connect([&] { ++changes; });
    EXPECT_TRUE(center->audio().hasSink);
    EXPECT_NEAR(0.36, center->audio().volume, 1e-9);
    EXPECT_EQ("Office 5G", center->network().wirelessName);
    services->wireless = false;
    services->changed();
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_EQ(1, changes);
    EXPECT_FALSE(center->network().wirelessEnabled);
    services->changed();
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_EQ(1, changes);
}

TEST_F(ControlCenterTest, ThePowerDialogConfirmsWithReturnAndCancelsWithEscape)
{
    shell::PowerDialog dialog(shell.get());
    int accepted = 0;
    int rejected = 0;
    dialog.onAccepted = [&] { ++accepted; };
    dialog.onRejected = [&] { ++rejected; };
    dialog.open(shell::PowerDialog::Action::Logout);
    frame();
    ASSERT_TRUE(dialog.isOpen());
    wm::Window *window = dialog.window()->wmWindow();
    ASSERT_NE(nullptr, window);
    EXPECT_EQ(wm::WindowRole::Normal, window->role());
    EXPECT_TRUE(window->isAlwaysOnTop());
    EXPECT_EQ(int(ui::AlertView::kWidth), window->bounds().width());
    dialog.open(shell::PowerDialog::Action::Reboot);
    EXPECT_EQ(shell::PowerDialog::Action::Reboot, dialog.action());
    key(KEY_ENTER);
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_EQ(1, accepted);
    EXPECT_FALSE(dialog.isOpen());

    dialog.open(shell::PowerDialog::Action::Shutdown);
    frame();
    key(KEY_ESC);
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_EQ(1, rejected);
    EXPECT_FALSE(dialog.isOpen());
}

TEST_F(ControlCenterTest, TheDeviceUsersTileShowsWhoUsesTheCamera)
{
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ControlCenterView *view = center->controlCenterView();
    const int before = center->popupWindow(Panel::ControlCenter)->drawnBounds().height();
    const ui::RectF cards = view->wirelessCard()->geometry();
    services->users = {{"Camera", "org.example.Camera", true, true, false}};
    services->changed();
    test::runFor(std::chrono::milliseconds(5));
    frame();
    const ui::RectF users = view->deviceUsers()->geometry();
    EXPECT_GT(users.height, 20 + 32);
    const int after = center->popupWindow(Panel::ControlCenter)->drawnBounds().height();
    EXPECT_NEAR(before + users.height + 10, after, 1);
    EXPECT_DOUBLE_EQ(cards.y + users.height + 10, view->wirelessCard()->geometry().y);
    EXPECT_EQ("Camera is using the camera and microphone", shell::deviceUsageText(services->users.front()));
}

TEST_F(ControlCenterTest, TheBarsItemsOpenEveryPanel)
{
    bar->hide();
    directory.write("shell.conf", "");
    auto backend = std::make_unique<shell::MenuBar>(base::dbus::Connection::session(core::mainLoop()),
                                                    base::dbus::Connection::system(core::mainLoop()), &shell->tasks(),
                                                    directory.filePath("shell.conf"));
    auto *menuBar = shell->addComponent(std::make_unique<shell::MenuBarWindow>(shell.get(), std::move(backend)));
    menuBar->addPanels(center);
    menuBar->setIndicators(center);
    menuBar->menuBar().setControlShown(shell::MenuBar::Control::Bluetooth, true);
    frame();
    for (const auto &[panel, icon] : {std::pair {Panel::Volume, menuBar->volumeIcon()},
                                      std::pair {Panel::Bluetooth, menuBar->bluetoothIcon()},
                                      std::pair {Panel::Network, menuBar->networkIcon()},
                                      std::pair {Panel::ControlCenter, menuBar->controlIcon()}}) {
        ASSERT_TRUE(icon->isVisible());
        const ui::PointF origin = icon->mapToWindow({0, 0});
        click(origin.x + icon->geometry().width / 2, 16);
        test::runFor(std::chrono::milliseconds(50));
        frame();
        EXPECT_TRUE(center->isOpen(panel)) << int(panel);
        ASSERT_NE(nullptr, center->popupWindow(panel)) << int(panel);
        EXPECT_NE(nullptr, center->popupWindow(panel)->wmWindow()) << int(panel);
        EXPECT_TRUE(icon->isChecked());
    }
    menuBar->removePanels(center);
    menuBar->setIndicators(nullptr);
}

TEST_F(ControlCenterTest, TheControlCenterAndTheBarsPanelsTakeTheirOwnStyles)
{
    ShellStyle style;
    style.controlCenter.radius = 22;
    style.controlCenter.material.saturation = 1.6;
    style.menubarPanel.radius = 12;
    style.menubarPanel.material.blur = 3;
    restyle(style);

    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    const compositor::Surface *centre = center->popupWindow(Panel::ControlCenter)->surface();
    EXPECT_EQ(22, centre->backgroundBlurRadius());
    EXPECT_FLOAT_EQ(shell::glassFixed(1.6), centre->glass().saturation);
    EXPECT_FLOAT_EQ(shell::glassFixed(4), centre->glass().blurSigma);
    center->closePanels();
    test::runFor(std::chrono::milliseconds(5));

    center->openPanel(Panel::Network, bar.get(), item(293));
    frame();
    const compositor::Surface *network = center->popupWindow(Panel::Network)->surface();
    EXPECT_EQ(12, network->backgroundBlurRadius());
    EXPECT_FLOAT_EQ(shell::glassFixed(3), network->glass().blurSigma);
    EXPECT_FLOAT_EQ(shell::glassFixed(2.0), network->glass().saturation);
    // The rows keep one gap to the panel's corner.
    EXPECT_EQ(12 - shell::status_panel::kBackgroundMargin, center->statusPanel(Panel::Network)->rowRadius());
}

TEST_F(ControlCenterTest, WithoutAStyleThePanelsKeepTheirCorners)
{
    center->openPanel(Panel::Network, bar.get(), item(293));
    frame();
    EXPECT_EQ(16, center->popupWindow(Panel::Network)->surface()->backgroundBlurRadius());
    EXPECT_EQ(shell::status_panel::kBackgroundRadius, center->statusPanel(Panel::Network)->rowRadius());
}

TEST_F(ControlCenterTest, ADetailPageTakesTheControlCentersCorner)
{
    ShellStyle style;
    style.controlCenter.radius = 24;
    style.menubarPanel.radius = 10;
    restyle(style);
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    clickView(Panel::ControlCenter, center->controlCenterView()->wirelessCard());
    test::runFor(std::chrono::milliseconds(5));
    shell::StatusPanelView *page = center->controlCenterPager()->detailPage();
    ASSERT_NE(nullptr, page);
    EXPECT_EQ(24 - shell::status_panel::kBackgroundMargin, page->rowRadius());
}

TEST_F(ControlCenterTest, AMaterialChangeRestylesTheOpenPanelsAndACornerChangeClosesThem)
{
    center->openPanel(Panel::Network, bar.get(), item(293));
    frame();
    const compositor::Surface *network = center->popupWindow(Panel::Network)->surface();
    const render::GlassParams builtIn = network->glass();

    ShellStyle style;
    style.menubarPanel.material.blur = 2;
    restyle(style);
    ASSERT_TRUE(center->isOpen(Panel::Network));
    EXPECT_FLOAT_EQ(shell::glassFixed(2), network->glass().blurSigma);
    restyle({});
    EXPECT_EQ(builtIn, network->glass());

    style.menubarPanel.radius = 20;
    restyle(style);
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_FALSE(center->isOpen(Panel::Network));
    center->openPanel(Panel::Network, bar.get(), item(293));
    frame();
    EXPECT_EQ(20, center->popupWindow(Panel::Network)->surface()->backgroundBlurRadius());
}

TEST_F(ControlCenterTest, ALooksPackStandsInForTheArtworkItHolds)
{
    const std::string svg = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16"><path d="M2 2h12v12H2z"/></svg>)";
    test::TemporaryDirectory pack;
    ASSERT_TRUE(pack.write("icons/dark/camera.svg", svg));
    ASSERT_TRUE(pack.write("icons/light/camera.svg", svg));
    ASSERT_TRUE(pack.write("icons/dark/microphone.svg", svg));
    ASSERT_TRUE(pack.write("icons/light/network-wireless.svg", svg));
    ASSERT_TRUE(pack.write("icons/dark/network-wireless.svg", svg));
    ASSERT_TRUE(pack.write("icons/refresh.svg", svg));
    ASSERT_TRUE(pack.write("icons/dark/dark-mode.png", svg));
    ASSERT_TRUE(pack.write("icons/dark/do-not-disturb.svg", std::string(shell::panel::kPackIconBytes + 1, ' ')));
    const std::string icons = pack.filePath("icons");
    const auto builtIn = [](const std::string &file) { return shell::shellDataFile("controlcenter/" + file); };

    // Built in until the look asks for its pack's.
    EXPECT_EQ(builtIn("dark/camera.svg"), shell::panel::artwork("camera", true));
    EXPECT_FALSE(shell::panel::hasPackArtwork("network-wireless"));

    ShellStyle style;
    style.controlCenter.iconsDirectory = icons;
    restyle(style);
    EXPECT_EQ(icons + "/dark/camera.svg", shell::panel::artwork("camera", true));
    EXPECT_EQ(icons + "/light/camera.svg", shell::panel::artwork("camera", false));
    EXPECT_EQ(icons + "/refresh.svg", shell::panel::artwork("refresh"));
    // Each icon it lacks, in the variant it lacks, stays built in; so does
    // what is no SVG, and one too large to be an icon.
    EXPECT_EQ(icons + "/dark/microphone.svg", shell::panel::artwork("microphone", true));
    EXPECT_EQ(builtIn("light/microphone.svg"), shell::panel::artwork("microphone", false));
    EXPECT_EQ(builtIn("dark/dark-mode.svg"), shell::panel::artwork("dark-mode", true));
    EXPECT_EQ(builtIn("dark/do-not-disturb.svg"), shell::panel::artwork("do-not-disturb", true));
    EXPECT_EQ(builtIn("power-profile-balanced.svg"), shell::panel::artwork("power-profile-balanced"));
    EXPECT_FALSE(shell::panel::hasPackArtwork("microphone"));

    // The folder is listed once for a look: a file that comes later waits
    // for the next.
    ASSERT_TRUE(pack.write("icons/light/microphone.svg", svg));
    EXPECT_EQ(builtIn("light/microphone.svg"), shell::panel::artwork("microphone", false));

    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ControlCenterView *view = center->controlCenterView();
    EXPECT_EQ(icons + "/light/camera.svg", view->cameraCard()->artwork()->file());
    // Wi-Fi's glyph gives way to the pack's artwork.
    EXPECT_TRUE(view->wirelessCard()->artwork()->isVisible());
    EXPECT_EQ(icons + "/dark/network-wireless.svg", view->wirelessCard()->artwork()->file());

    // Another look's artwork opens with it.
    restyle({});
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));
    EXPECT_EQ(builtIn("dark/camera.svg"), shell::panel::artwork("camera", true));
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    EXPECT_FALSE(center->controlCenterView()->wirelessCard()->artwork()->isVisible());
    EXPECT_EQ(builtIn("light/camera.svg"), center->controlCenterView()->cameraCard()->artwork()->file());
}

TEST_F(ControlCenterTest, WithoutAPresenceTheControlCenterOpensWholeAndClosesAtOnce)
{
    const size_t windows = shell->windows().size();
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    ASSERT_NE(nullptr, window);
    const render::GlassParams whole = window->surface()->glass();
    EXPECT_TRUE(whole.enabled);
    EXPECT_GT(whole.blurSigma, 0);
    EXPECT_EQ(1, whole.opacity);
    const ui::View *content = center->controlCenterPager();
    EXPECT_EQ(1, content->opacity());
    EXPECT_TRUE(content->transform().isIdentity());
    EXPECT_FALSE(content->isLayered());
    EXPECT_FALSE(window->onDismissed);
    EXPECT_EQ(1, window->surface()->shadowOpacity());
    frames(std::chrono::milliseconds(64));
    EXPECT_EQ(whole, window->surface()->glass());
    EXPECT_EQ(1, content->opacity());

    center->closePanels();
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_EQ(windows, shell->windows().size());
}

TEST_F(ControlCenterTest, WithAPresenceTheControlCentersGlassComesAndGoesAndItsWindowStaysUntilItHasGone)
{
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    const render::GlassParams whole = center->popupWindow(Panel::ControlCenter)->surface()->glass();
    center->closePanels();
    test::runFor(std::chrono::milliseconds(5));
    const size_t windows = shell->windows().size();

    ShellStyle style;
    style.controlCenter.presence = presence();
    restyle(style);
    int changes = 0;
    base::Subscription subscription = center->panelsChanged.connect([&] { ++changes; });

    // It starts with nothing of it there.
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    ASSERT_TRUE(center->isOpen(Panel::ControlCenter));
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    const compositor::Surface *surface = window->surface();
    const ui::View *content = center->controlCenterPager();
    EXPECT_EQ(0, surface->glass().blurSigma);
    EXPECT_EQ(0, surface->glass().opacity);
    EXPECT_EQ(0, content->opacity());
    EXPECT_EQ(0, surface->shadowOpacity());
    EXPECT_DOUBLE_EQ(1.01, content->transform().scale);
    EXPECT_DOUBLE_EQ(-2, content->transform().translation.y);

    // The blur is there at once; the fill and the content follow.
    frames(std::chrono::milliseconds(64));
    EXPECT_EQ(whole.blurSigma, surface->glass().blurSigma);
    EXPECT_EQ(1, surface->glass().opacity);
    EXPECT_GT(surface->glass().tintAlpha, 0);
    EXPECT_LT(surface->glass().tintAlpha, whole.tintAlpha);
    EXPECT_GT(content->opacity(), 0);
    EXPECT_LT(content->opacity(), 1);
    EXPECT_TRUE(content->isLayered());
    // Its shadow comes with the content.
    EXPECT_FLOAT_EQ(float(content->opacity()), surface->shadowOpacity());
    EXPECT_EQ(base::Rect(base::Point(), window->size()), surface->backgroundBlurRect());
    frames(std::chrono::milliseconds(320));
    EXPECT_EQ(whole, surface->glass());
    EXPECT_EQ(1, content->opacity());
    EXPECT_EQ(1, surface->shadowOpacity());
    EXPECT_TRUE(content->transform().isIdentity());
    EXPECT_FALSE(content->isLayered());
    EXPECT_FALSE(surface->inputRegion());
    const base::PointF card = centre(Panel::ControlCenter, center->controlCenterView()->doNotDisturbCard());

    // Going, it is closed at once to the bar; its window stays, taking no
    // input, while the glass goes, the blur first.
    center->closePanels();
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));
    EXPECT_EQ(nullptr, center->popupWindow(Panel::ControlCenter));
    EXPECT_EQ(2, changes);
    ASSERT_EQ(windows + 1, shell->windows().size());
    EXPECT_TRUE(window->isShown());
    ASSERT_TRUE(surface->inputRegion());
    EXPECT_TRUE(surface->inputRegion()->isEmpty());
    frames(std::chrono::milliseconds(64));
    EXPECT_EQ(0, surface->glass().blurSigma);
    EXPECT_GT(surface->glass().tintAlpha, 0);
    EXPECT_LT(surface->glass().tintAlpha, whole.tintAlpha);
    click(card.x(), card.y());
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_FALSE(services->dnd);
    ASSERT_EQ(windows + 1, shell->windows().size());
    const double left = content->opacity();
    EXPECT_GT(left, 0);
    EXPECT_LT(left, 1);
    // And goes with it.
    EXPECT_FLOAT_EQ(float(left), surface->shadowOpacity());

    // Asked for again, it turns back from where it is.
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    ASSERT_TRUE(center->isOpen(Panel::ControlCenter));
    EXPECT_EQ(window, center->popupWindow(Panel::ControlCenter));
    EXPECT_EQ(3, changes);
    EXPECT_EQ(left, content->opacity());
    EXPECT_EQ(whole.blurSigma, surface->glass().blurSigma);
    EXPECT_FALSE(surface->inputRegion());
    frames(std::chrono::milliseconds(32));
    EXPECT_GT(content->opacity(), left);
    frames(std::chrono::milliseconds(320));
    EXPECT_EQ(whole, surface->glass());
    click(card.x(), card.y());
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_TRUE(services->dnd);

    // A press outside sends it out the same way.
    click(700, 600);
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));
    ASSERT_EQ(windows + 1, shell->windows().size());
    EXPECT_TRUE(window->isShown());
    frames(std::chrono::milliseconds(64));
    EXPECT_EQ(0, surface->glass().blurSigma);
    frames(std::chrono::milliseconds(240));
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_EQ(windows, shell->windows().size());
    EXPECT_EQ(4, changes);
}

TEST_F(ControlCenterTest, ALookChangeMidwayLeavesTheControlCenterWholeAndItStillCloses)
{
    const size_t windows = shell->windows().size();
    ShellStyle style;
    style.controlCenter.presence = presence();
    restyle(style);
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frames(std::chrono::milliseconds(64));
    const compositor::Surface *surface = center->popupWindow(Panel::ControlCenter)->surface();
    const ui::View *content = center->controlCenterPager();
    ASSERT_LT(content->opacity(), 1);

    ASSERT_LT(surface->shadowOpacity(), 1);

    // Without its presence it is whole, and closes at once.
    restyle({});
    ASSERT_TRUE(center->isOpen(Panel::ControlCenter));
    EXPECT_EQ(1, content->opacity());
    EXPECT_EQ(1, surface->shadowOpacity());
    EXPECT_TRUE(content->transform().isIdentity());
    EXPECT_EQ(1, surface->glass().opacity);
    EXPECT_GT(surface->glass().blurSigma, 0);
    frames(std::chrono::milliseconds(320));
    EXPECT_EQ(1, content->opacity());
    center->closePanels();
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_EQ(windows, shell->windows().size());

    // A presence given while it is open takes it out from whole.
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    content = center->controlCenterPager();
    restyle(style);
    EXPECT_EQ(1, content->opacity());
    center->closePanels();
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));
    ASSERT_EQ(windows + 1, shell->windows().size());
    frames(std::chrono::milliseconds(64));
    EXPECT_LT(content->opacity(), 1);

    // New corners take it down at once: it would come back with the old ones.
    style.controlCenter.radius = 22;
    restyle(style);
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_EQ(windows, shell->windows().size());
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frames(std::chrono::milliseconds(400));
    center->closePanels();
    frames(std::chrono::milliseconds(64));
    ASSERT_EQ(windows + 1, shell->windows().size());

    // Opened from another item meanwhile, a new one comes in its place.
    center->openPanel(Panel::ControlCenter, bar.get(), base::Rect(100, 0, 40, kMenuBar));
    ASSERT_TRUE(center->isOpen(Panel::ControlCenter));
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_EQ(windows + 1, shell->windows().size());
    EXPECT_EQ(103, center->popupWindow(Panel::ControlCenter)->drawnBounds().x());
    EXPECT_EQ(0, center->controlCenterPager()->opacity());
    center->closePanels();
    frames(std::chrono::milliseconds(320));
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_EQ(windows, shell->windows().size());
}

TEST_F(ControlCenterTest, SeparateModulesAreEachTheirOwnGlassOnAGrid)
{
    ShellStyle style;
    style.controlCenter.modules = ModulesStyle::Separate;
    restyle(style);
    services->mediaState.hasPlayer = true;
    services->mediaState.playing = true;
    services->mediaState.title = "Song";
    services->mediaState.canControl = true;
    services->mediaState.canPause = true;
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    ASSERT_NE(nullptr, window);
    shell::ControlCenterView *view = center->controlCenterView();
    ASSERT_TRUE(view->isSeparate());
    // Four cells wide, 16 from the edge and 16 below the bar, with no room
    // around the modules: no frost was asked for.
    const base::Rect bounds = window->drawnBounds();
    EXPECT_EQ(base::Rect(1440 - 292 - 16, 48, 292, bounds.height()), bounds);
    const render::GlassParams glass = window->surface()->glass();
    EXPECT_TRUE(glass.enabled);
    EXPECT_EQ(0, glass.auraSpread);
    EXPECT_NE(wm::StackingLayer::UnderPanel, wm::layerFor(window->wmWindow()));

    // Wi-Fi and Bluetooth as pills beside the media square, the two sliders,
    // and a row of circles.
    const double slider = view->soundSlider()->geometry().height;
    const std::vector<render::BackdropItem> &items = window->surface()->backgroundBlurItems();
    ASSERT_EQ(9u, items.size());
    EXPECT_EQ(base::RectF(0, 0, 140, 64), items[0].rect);
    EXPECT_EQ(32, items[0].radius);
    EXPECT_TRUE(items[0].circular);
    EXPECT_EQ(base::RectF(0, 76, 140, 64), items[1].rect);
    EXPECT_TRUE(items[1].circular);
    EXPECT_EQ(base::RectF(152, 0, 140, 140), items[2].rect);
    EXPECT_EQ(16, items[2].radius);
    EXPECT_FALSE(items[2].circular);
    EXPECT_EQ(base::RectF(0, 152, 292, slider), items[3].rect);
    EXPECT_EQ(base::RectF(0, 152 + slider + 12, 292, slider), items[4].rect);
    EXPECT_EQ(16, items[4].radius);
    const double row = 152 + 2 * (slider + 12);
    for (size_t i = 5; i < 9; ++i) {
        EXPECT_EQ(base::RectF((i - 5) * 76.0, row, 64, 64), items[i].rect) << i;
        EXPECT_EQ(32, items[i].radius);
        EXPECT_TRUE(items[i].circular);
    }
    EXPECT_EQ(row + 64, bounds.height());
    EXPECT_EQ(view->darkModeCard()->mapToWindow({0, 0}).x, items[5].rect.x());
    EXPECT_EQ(view->microphoneCard()->mapToWindow({0, 0}).x, items[8].rect.x());
    // Each wears the Control Center's own glass until the look gives the
    // modules one.
    const render::GlassParams panelGlass =
            shell::componentGlass(shell::ShellComponent::ControlCenter, shell::panel::panelGlass(), false);
    for (const render::BackdropItem &item : items) {
        ASSERT_TRUE(item.glass);
        EXPECT_EQ(panelGlass, *item.glass);
        EXPECT_EQ(1.0f, item.opacity);
    }
    EXPECT_EQ(panelGlass.blurSigma, glass.blurSigma);

    // The same modules, toggling the same services.
    clickView(Panel::ControlCenter, view->doNotDisturbCard());
    EXPECT_TRUE(services->dnd);
    EXPECT_TRUE(view->doNotDisturbCard()->isChecked());
    clickView(Panel::ControlCenter, view->cameraCard());
    EXPECT_TRUE(services->camera);
    clickView(Panel::ControlCenter, view->microphoneCard());
    EXPECT_TRUE(services->microphone);
    clickPlate(view->wirelessCard());
    EXPECT_FALSE(services->wireless);
    clickView(Panel::ControlCenter, view->media()->playButton());
    EXPECT_EQ(std::vector<std::string> {"pause"}, services->media_);

    // A press between two modules is on the Control Center still.
    click(bounds.x() + 146, bounds.y() + 30);
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_TRUE(center->isOpen(Panel::ControlCenter));

    // The look's module material goes over the Control Center's, on the
    // modules only.
    style.controlCenter.material.saturation = 1.4;
    style.controlCenter.module.refraction = 20;
    style.controlCenter.module.tintLight = GlassColor {0.2, 0.2, 0.2, 0.3};
    restyle(style);
    ASSERT_TRUE(center->isOpen(Panel::ControlCenter));
    const render::GlassParams pill = *window->surface()->backgroundBlurItems()[0].glass;
    EXPECT_FLOAT_EQ(shell::glassFixed(20), pill.displacement);
    EXPECT_FLOAT_EQ(shell::glassFixed(1.4), pill.saturation);
    EXPECT_NEAR(0.3, pill.tintAlpha, 0.001);
    EXPECT_EQ(panelGlass.displacement,
              shell::componentGlass(shell::ShellComponent::ControlCenter, shell::panel::panelGlass(), false)
                      .displacement);

    // The slider tiles and the media module take the radii the look gives
    // them; pills and circles stay round.
    style.controlCenter.moduleRadius = 22;
    restyle(style);
    const auto radii = [&] {
        std::vector<double> result;
        for (const render::BackdropItem &item : window->surface()->backgroundBlurItems())
            result.push_back(item.radius);
        return result;
    };
    EXPECT_EQ((std::vector<double> {32, 32, 22, 22, 22, 32, 32, 32, 32}), radii());
    style.controlCenter.mediaRadius = 28;
    restyle(style);
    EXPECT_EQ((std::vector<double> {32, 32, 28, 22, 22, 32, 32, 32, 32}), radii());
    style.controlCenter.moduleRadius.reset();
    restyle(style);
    EXPECT_EQ((std::vector<double> {32, 32, 28, 16, 16, 32, 32, 32, 32}), radii());

    // Without wireless hardware Bluetooth's pill moves up; the square stays.
    services->hardware = false;
    services->changed();
    frame();
    const std::vector<render::BackdropItem> &fewer = window->surface()->backgroundBlurItems();
    ASSERT_EQ(8u, fewer.size());
    EXPECT_EQ(base::RectF(0, 0, 140, 64), fewer[0].rect);
    EXPECT_EQ(base::RectF(152, 0, 140, 140), fewer[1].rect);
    EXPECT_EQ(bounds.height(), window->drawnBounds().height());
}

TEST_F(ControlCenterTest, SeparateModulesDrawTheirContentsAtTheirOwnSizes)
{
    ShellStyle style;
    style.controlCenter.modules = ModulesStyle::Separate;
    style.controlCenter.knob = KnobStyle::Lens;
    restyle(style);
    services->users = {{.name = "Meet", .camera = true}, {.name = "Recorder", .microphone = true}};
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ControlCenterView *view = center->controlCenterView();
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    const compositor::Surface *surface = window->surface();

    // A pill's disc keeps one gap to its edges, its glyph larger with it;
    // a circle is its glyph alone, larger still.
    EXPECT_EQ(ui::RectF(13, 13, 38, 38), view->wirelessCard()->plateRect());
    EXPECT_EQ(ui::RectF(13 + 10, 13 + 10, 18, 18), view->bluetoothCard()->artwork()->geometry());
    EXPECT_EQ(ui::RectF(0, 0, 64, 64), view->cameraCard()->plateRect());
    EXPECT_EQ(ui::RectF(20, 20, 24, 24), view->cameraCard()->artwork()->geometry());
    EXPECT_FALSE(view->cameraCard()->titleLabel()->isVisible());
    // The title starts just past the disc and runs up to the chevron, which
    // shows only under the pointer.
    const shell::CardItem *wireless = view->wirelessCard();
    EXPECT_EQ(13 + 38 + 7, wireless->titleLabel()->geometry().x);
    EXPECT_EQ(140 - 8 - 14 + 3, wireless->titleLabel()->geometry().x + wireless->titleLabel()->geometry().width);
    EXPECT_EQ(ui::RectF(140 - 8 - 14, 25, 14, 14), wireless->chevron()->geometry());
    EXPECT_EQ(0, wireless->chevron()->opacity());
    base::PointF point = centre(Panel::ControlCenter, wireless);
    move(point.x() + 20, point.y());
    frames(std::chrono::milliseconds(300));
    EXPECT_EQ(1, wireless->chevron()->opacity());

    // The device users are a capsule as wide as their names, centred over
    // the modules.
    const shell::DeviceUsersTile *users = view->deviceUsers();
    ASSERT_TRUE(users->isCapsule());
    EXPECT_EQ("Meet, Recorder", users->names()->text());
    EXPECT_EQ(26, users->geometry().height);
    EXPECT_LT(users->geometry().width, 292);
    EXPECT_NEAR(146, users->geometry().x + users->geometry().width / 2, 0.01);
    const std::vector<render::BackdropItem> &items = surface->backgroundBlurItems();
    ASSERT_EQ(10u, items.size());
    EXPECT_EQ(13, items[0].radius);
    EXPECT_TRUE(items[0].circular);
    EXPECT_EQ(26, items[0].rect.height());

    // The media square keeps 16 to its edges, its buttons larger.
    EXPECT_EQ(ui::RectF(16, 140 - 8 - 32, 32, 32), view->media()->previousButton()->geometry());
    EXPECT_EQ(ui::RectF(140 - 16 - 32, 140 - 8 - 32, 32, 32), view->media()->nextButton()->geometry());
    EXPECT_EQ(16, view->media()->titleLabel()->geometry().x);

    // A slider module is one cell high: its title over a thin line with an
    // icon at each end.
    shell::TileSlider *sound = view->soundSlider();
    shell::LevelSlider *slider = sound->slider();
    ASSERT_TRUE(sound->isModule());
    EXPECT_EQ(64, sound->geometry().height);
    EXPECT_TRUE(slider->isLine());
    EXPECT_EQ(shell::shellDataFile("controlcenter/dark/audio-volume-low-symbolic.svg"), sound->smallIcon()->file());
    EXPECT_EQ(shell::shellDataFile("controlcenter/dark/audio-volume-high-symbolic.svg"), sound->largeIcon()->file());
    EXPECT_EQ(shell::shellDataFile("controlcenter/dark/brightness.svg"), view->brightnessSlider()->smallIcon()->file());
    EXPECT_EQ(ui::RectF(16, 42 - 6, 12, 12), sound->smallIcon()->geometry());
    EXPECT_EQ(ui::RectF(292 - 12 - 18, 42 - 9, 18, 18), sound->largeIcon()->geometry());
    EXPECT_EQ(42, slider->geometry().y + slider->geometry().height / 2);
    EXPECT_GT(slider->geometry().x, 16 + 12);
    EXPECT_LT(slider->geometry().x + slider->geometry().width, 292 - 12 - 18);
    EXPECT_EQ(16, sound->titleLabel()->geometry().x);

    // Its knob shows only under the pointer.
    EXPECT_EQ(0, slider->knobOpacity());
    point = centre(Panel::ControlCenter, sound);
    move(point.x(), point.y() - 20);
    frames(std::chrono::milliseconds(300));
    EXPECT_EQ(1, slider->knobOpacity());
    EXPECT_EQ(1, sound->chevron()->opacity());

    // A press on the line brings the fill's end under the pointer, and the
    // small knob lifts into a lens a little larger.
    const ui::PointF origin = slider->mapToWindow({0, 0});
    const base::Rect bounds = window->drawnBounds();
    press(bounds.x() + origin.x + slider->geometry().width / 4, bounds.y() + origin.y + 11);
    frames(std::chrono::milliseconds(300));
    EXPECT_NEAR(0.25, services->volumeValue, 0.006);
    EXPECT_DOUBLE_EQ(1, slider->lift());
    // The line's track glass and the lifted lens; the resting knob's own
    // glass has faded into the lens.
    const auto lifted = std::find_if(surface->contentGlassItems().begin(), surface->contentGlassItems().end(),
                                     [](const render::BackdropItem &item) {
                                         return std::abs(item.rect.height() - 12 * 1.6) < 0.01
                                                 && std::abs(item.rect.width() - 18 * 1.6) < 0.01;
                                     });
    ASSERT_NE(lifted, surface->contentGlassItems().end());
    const render::BackdropItem lens = *lifted;
    EXPECT_NEAR(18 * 1.6, lens.rect.width(), 0.01);
    EXPECT_NEAR(12 * 1.6, lens.rect.height(), 0.01);
    EXPECT_NEAR(origin.x + slider->fillEnd(slider->position()), lens.rect.x() + lens.rect.width() / 2, 0.01);
    EXPECT_NEAR(origin.y + 11, lens.rect.y() + lens.rect.height() / 2, 0.01);
    ASSERT_TRUE(lens.glass);
    EXPECT_NEAR(12 * 1.6 / 2, lens.glass->bevel, 0.01);
    release();
    frames(std::chrono::milliseconds(300));
    // The lens is gone; the lines' track glass stays.
    EXPECT_FALSE(std::any_of(surface->contentGlassItems().begin(), surface->contentGlassItems().end(),
                             [](const render::BackdropItem &item) {
                                 return std::abs(item.rect.height() - 12 * 1.6) < 0.01;
                             }));
    EXPECT_FALSE(surface->contentGlassItems().empty());
    EXPECT_FALSE(center->controlCenterPager()->isShowingDetail());
    // Still under the pointer, on the line.
    EXPECT_EQ(1, slider->knobOpacity());

    // Away from the module the knob goes again.
    move(10, 500);
    frames(std::chrono::milliseconds(300));
    EXPECT_EQ(0, slider->knobOpacity());

    // A page beside separate modules: its link ends in an ellipsis, and its
    // slider is the modules' line, the knob always shown, between a quiet
    // and a loud speaker.
    view->onSoundDetail();
    frames(std::chrono::milliseconds(600));
    auto *page = dynamic_cast<shell::VolumePanel *>(center->controlCenterPager()->detailPage());
    ASSERT_TRUE(page);
    EXPECT_EQ(292, page->geometry().width);
    EXPECT_EQ("Sound Settings…", page->settingsText());
    EXPECT_TRUE(page->slider()->isLine());
    EXPECT_EQ(1, page->slider()->knobOpacity());
    EXPECT_EQ(16 + 14 + ui::Theme::current().smallSpacing * 1.5, page->slider()->geometry().x);
    center->closePanels();

    // Grouped, a page keeps its plain link and its capsule slider.
    restyle({});
    center->openPanel(Panel::Volume, bar.get(), item(293));
    frame();
    auto *panel = dynamic_cast<shell::VolumePanel *>(center->statusPanel(Panel::Volume));
    ASSERT_TRUE(panel);
    EXPECT_EQ("Sound Settings", panel->settingsText());
    EXPECT_FALSE(panel->slider()->isLine());
    EXPECT_EQ(16, panel->slider()->geometry().x);
}

TEST_F(ControlCenterTest, EachSeparateModulesLensFitsItsSize)
{
    ShellStyle style;
    style.controlCenter.modules = ModulesStyle::Separate;
    style.controlCenter.module.refraction = 50;
    style.controlCenter.module.bevel = 14;
    style.controlCenter.media.refraction = 76;
    style.controlCenter.media.bevel = 19;
    style.controlCenter.media.chroma = 0.02;
    restyle(style);
    services->users = {{.name = "Meet", .camera = true}};
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    const std::vector<render::BackdropItem> &items = window->surface()->backgroundBlurItems();
    ASSERT_EQ(10u, items.size());
    const render::GlassParams module = shell::panel::moduleGlass();
    // The pills, the sliders and the circles wear the module's material.
    for (size_t i : {1u, 2u, 4u, 5u, 6u, 9u})
        EXPECT_EQ(module, *items[i].glass) << i;
    // The media module, the largest, takes the look's wider lens over it.
    const render::GlassParams media = *items[3].glass;
    EXPECT_EQ(base::RectF(152, 38, 140, 140), items[3].rect);
    EXPECT_FLOAT_EQ(shell::glassFixed(76), media.displacement);
    EXPECT_FLOAT_EQ(shell::glassFixed(19), media.bevel);
    EXPECT_FLOAT_EQ(shell::glassFixed(0.02), media.chroma);
    EXPECT_EQ(module.tintAlpha, media.tintAlpha);
    EXPECT_EQ(module.saturation, media.saturation);
    // The small capsule keeps its lens within itself: a lip of half its
    // height that bends no further than nine tenths of it.
    const render::GlassParams capsule = *items[0].glass;
    EXPECT_EQ(26, items[0].rect.height());
    EXPECT_FLOAT_EQ(13, capsule.bevel);
    EXPECT_FLOAT_EQ(shell::glassFixed(0.9 * 26), capsule.displacement);
    EXPECT_LT(capsule.depth, module.depth);
    EXPECT_EQ(module.tintAlpha, capsule.tintAlpha);

    // Without a media material the media module wears the modules' own.
    style.controlCenter.media = {};
    restyle(style);
    ASSERT_TRUE(center->isOpen(Panel::ControlCenter));
    EXPECT_EQ(shell::panel::moduleGlass(), *window->surface()->backgroundBlurItems()[3].glass);
}

TEST_F(ControlCenterTest, GroupedModulesDrawNoGlassOfTheirOwn)
{
    // Module and frost values alone change nothing: the modules stay tiles
    // on the one panel.
    ShellStyle style;
    style.controlCenter.module.refraction = 20;
    style.controlCenter.frost = {2.0, 120.0, 0.1};
    restyle(style);
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    const base::Rect bounds = window->drawnBounds();
    EXPECT_EQ(base::Rect(1440 - 330 - 6, 38, 330, bounds.height()), bounds);
    EXPECT_TRUE(window->surface()->backgroundBlurItems().empty());
    EXPECT_EQ(base::Rect(0, 0, 330, bounds.height()), window->surface()->backgroundBlurRect());
    EXPECT_EQ(shell::panel::panelGlass(), window->surface()->glass());
    EXPECT_EQ(0, window->surface()->glass().auraSpread);
    EXPECT_FALSE(center->controlCenterView()->isSeparate());
    EXPECT_EQ(shell::CardItem::Shape::Tile, center->controlCenterView()->darkModeCard()->shape());
    EXPECT_EQ(ui::RectF(0, 0, 330, bounds.height()), center->controlCenterPager()->geometry());
}

TEST_F(ControlCenterTest, ALookKeepsTheControlCenterDarkWhateverTheAppearance)
{
    ASSERT_FALSE(ui::Theme::current().darkMode);
    ShellStyle style;
    style.controlCenter.appearance = PanelAppearance::Dark;
    style.controlCenter.modules = ModulesStyle::Separate;
    style.controlCenter.material.tintDark = GlassColor {0.1, 0.1, 0.1, 0.5};
    style.controlCenter.material.tintLight = GlassColor {0.9, 0.9, 0.9, 0.5};
    style.controlCenter.module.tintDark = GlassColor {0.2, 0.2, 0.2, 0.1};
    restyle(style);
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ControlCenterView *view = center->controlCenterView();
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);

    // The modules wear the dark glass and the dark tint, their ink white.
    EXPECT_TRUE(shell::panel::dark(view->wirelessCard()));
    EXPECT_EQ(ui::Theme::dark().text, shell::panel::ink(view->soundSlider()));
    EXPECT_EQ(ui::Theme::dark().text, shell::panel::textColor(view->media()));
    EXPECT_EQ(ui::Theme::current().highlight, shell::panel::palette(view).highlight);
    const std::vector<render::BackdropItem> &items = window->surface()->backgroundBlurItems();
    ASSERT_FALSE(items.empty());
    ASSERT_TRUE(items[0].glass);
    EXPECT_NEAR(0.2, items[0].glass->tintRed, 0.001);
    EXPECT_NEAR(0.1, items[0].glass->tintAlpha, 0.002);

    // So does a page of it.
    view->onSoundDetail();
    frames(std::chrono::milliseconds(600));
    shell::StatusPanelView *page = center->controlCenterPager()->detailPage();
    ASSERT_TRUE(page);
    EXPECT_TRUE(shell::panel::dark(page));
    const std::vector<render::BackdropItem> &paged = window->surface()->backgroundBlurItems();
    ASSERT_EQ(1u, paged.size());
    ASSERT_TRUE(paged[0].glass);
    EXPECT_EQ(shell::componentGlass(shell::ShellComponent::ControlCenter, shell::panel::panelGlass(true), true),
              *paged[0].glass);
    EXPECT_NEAR(0.1, paged[0].glass->tintRed, 0.002);
    center->closePanels();

    // A panel of the bar's own follows the appearance.
    center->openPanel(Panel::Volume, bar.get(), item(293));
    frame();
    shell::StatusPanelView *panel = center->statusPanel(Panel::Volume);
    ASSERT_TRUE(panel);
    EXPECT_FALSE(shell::panel::dark(panel));
    EXPECT_FALSE(shell::panel::ink(panel));
    EXPECT_EQ(shell::panel::panelGlass(false), center->popupWindow(Panel::Volume)->surface()->glass());
    center->closePanels();

    // Following, nothing in the Control Center takes a palette of its own.
    style.controlCenter.appearance = PanelAppearance::Follow;
    restyle(style);
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    EXPECT_FALSE(shell::panel::dark(center->controlCenterView()->wirelessCard()));
    EXPECT_FALSE(shell::panel::ink(center->controlCenterView()->soundSlider()));
}

TEST_F(ControlCenterTest, ALookLightsWhatIsSwitchedOnInWhite)
{
    const ui::Color accent = ui::Theme::current().highlight;
    const ui::Color white = ui::Color::rgb(0xFFFFFF);
    services->bluetooth = true;
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ControlCenterView *view = center->controlCenterView();
    ASSERT_TRUE(view->bluetoothCard()->isChecked());
    // In the accent with a white glyph, the artwork as it is.
    EXPECT_EQ(accent, shell::panel::moduleOnColor(view->bluetoothCard()));
    EXPECT_EQ(white, shell::panel::moduleOnGlyphColor(view->bluetoothCard()));
    EXPECT_EQ(shell::shellDataFile("controlcenter/dark/bluetooth-symbolic.svg"), view->bluetoothCard()->artwork()->file());
    EXPECT_FALSE(view->bluetoothCard()->artwork()->tint());
    center->closePanels();

    ShellStyle style;
    style.controlCenter.moduleOn = ModuleOnStyle::White;
    style.controlCenter.modules = ModulesStyle::Separate;
    restyle(style);
    services->dnd = true;
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    view = center->controlCenterView();
    // A pill's disc white, its glyph in the accent; a circle, all disc, takes
    // a dark glyph.
    EXPECT_EQ(white, shell::panel::moduleOnColor(view->bluetoothCard()));
    EXPECT_NE(white, shell::panel::moduleOnColor(view->bluetoothCard(), true));
    EXPECT_EQ(accent, view->bluetoothCard()->artwork()->tint());
    ASSERT_TRUE(view->doNotDisturbCard()->isChecked());
    EXPECT_EQ(ui::Theme::light().text, view->doNotDisturbCard()->artwork()->tint());
    // What is off keeps its own.
    ASSERT_FALSE(view->cameraCard()->isChecked());
    EXPECT_NE(accent, view->cameraCard()->artwork()->tint());

    // A chosen row of its page is lit the same.
    view->onSoundDetail();
    frames(std::chrono::milliseconds(600));
    shell::StatusPanelView *page = center->controlCenterPager()->detailPage();
    ASSERT_TRUE(page);
    EXPECT_EQ(white, shell::panel::moduleOnColor(page));
    EXPECT_EQ(accent, shell::panel::moduleOnGlyphColor(page));
    center->closePanels();

    // The bar's own panels keep the accent.
    center->openPanel(Panel::Volume, bar.get(), item(293));
    frame();
    EXPECT_EQ(accent, shell::panel::moduleOnColor(center->statusPanel(Panel::Volume)));
    EXPECT_EQ(white, shell::panel::moduleOnGlyphColor(center->statusPanel(Panel::Volume)));
}

TEST_F(ControlCenterTest, SeparateModulesWearThePaletteUnlessTheLookColoursThem)
{
    ASSERT_FALSE(ui::Theme::current().darkMode);
    ShellStyle style;
    style.controlCenter.modules = ModulesStyle::Separate;
    style.controlCenter.moduleOn = ModuleOnStyle::White;
    restyle(style);
    services->dnd = true;
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ControlCenterView *view = center->controlCenterView();
    const shell::CardItem *card = view->cameraCard();
    // The palette's text, a tile's disc and its secondary text; the line is
    // the level track's own.
    EXPECT_EQ(ui::Theme::current().text, shell::panel::moduleTextColor(card));
    EXPECT_EQ(shell::panel::plateColor(card), shell::panel::moduleFillColor(card));
    EXPECT_EQ(shell::panel::plateColor(card, true), shell::panel::moduleFillColor(card, true));
    EXPECT_EQ(shell::panel::secondaryTextColor(card), shell::panel::moduleChevronColor(card));
    EXPECT_FALSE(shell::panel::moduleTrackColor(view->soundSlider()));
    EXPECT_FALSE(shell::panel::moduleKnobColor(view->soundSlider()));
    EXPECT_FALSE(shell::panel::moduleKnobShadowColor(view->soundSlider()));
    EXPECT_EQ(shell::panel::shade(ui::Color::rgb(0xFFFFFF), 0.2), shell::panel::moduleOnColor(card, true));
    EXPECT_EQ(ui::Theme::light().text, shell::panel::moduleOnGlyphColor(card, true));
    center->closePanels();

    // The look's own for the appearance; the other appearance's are not worn.
    ModuleColors &light = style.controlCenter.colorsLight;
    light.ink = GlassColor {0, 0, 1, 1};
    light.fill = GlassColor {0, 0, 0, 0.2};
    light.fillPressed = GlassColor {0, 0, 0, 0.4};
    light.chevron = GlassColor {0, 1, 0, 0.6};
    light.track = GlassColor {1, 0, 0, 0.2};
    light.knob = GlassColor {1, 0, 0, 1};
    light.knobShadow = GlassColor {0, 0, 0, 0.2};
    light.onPressed = GlassColor {0.8, 0.8, 1, 1};
    light.onGlyph = GlassColor {0, 0, 0.2, 1};
    style.controlCenter.colorsDark.ink = GlassColor {1, 1, 0, 1};
    style.controlCenter.colorsDark.knob = GlassColor {0, 1, 1, 1};
    restyle(style);
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    view = center->controlCenterView();
    card = view->cameraCard();
    EXPECT_EQ((ui::Color {0, 0, 255, 255}), shell::panel::moduleTextColor(card));
    EXPECT_EQ((ui::Color {0, 0, 0, 51}), shell::panel::moduleFillColor(card));
    EXPECT_EQ((ui::Color {0, 0, 0, 102}), shell::panel::moduleFillColor(card, true));
    EXPECT_EQ((ui::Color {0, 255, 0, 153}), shell::panel::moduleChevronColor(card));
    EXPECT_EQ((ui::Color {255, 0, 0, 51}), shell::panel::moduleTrackColor(view->soundSlider()));
    EXPECT_EQ((ui::Color {255, 0, 0, 255}), shell::panel::moduleKnobColor(view->soundSlider()));
    EXPECT_EQ((ui::Color {0, 0, 0, 51}), shell::panel::moduleKnobShadowColor(view->soundSlider()));
    EXPECT_EQ((ui::Color {204, 204, 255, 255}), shell::panel::moduleOnColor(card, true));
    EXPECT_EQ(ui::Color::rgb(0xFFFFFF), shell::panel::moduleOnColor(card));
    ASSERT_TRUE(view->doNotDisturbCard()->isChecked());
    EXPECT_EQ((ui::Color {0, 0, 51, 255}), view->doNotDisturbCard()->artwork()->tint());
    center->closePanels();

    // Kept dark, the Control Center wears the dark ones.
    style.controlCenter.appearance = PanelAppearance::Dark;
    restyle(style);
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    view = center->controlCenterView();
    EXPECT_EQ((ui::Color {255, 255, 0, 255}), shell::panel::moduleTextColor(view->cameraCard()));
    EXPECT_EQ((ui::Color {0, 255, 255, 255}), shell::panel::moduleKnobColor(view->soundSlider()));
    EXPECT_EQ(shell::panel::plateColor(view->cameraCard()), shell::panel::moduleFillColor(view->cameraCard()));
    EXPECT_FALSE(shell::panel::moduleTrackColor(view->soundSlider()));
}

TEST_F(ControlCenterTest, AFrostGivesSeparateModulesRoomToFadeOutIn)
{
    ShellStyle style;
    style.controlCenter.modules = ModulesStyle::Separate;
    style.controlCenter.frost = {2.0, 100.0, 0.1};
    restyle(style);
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    ASSERT_NE(nullptr, window);
    // The modules where they were, in margins the frost fades out in: its
    // spread to the left and below, up to the screen's top, behind the bar,
    // and up to the screen's edge.
    const base::Rect bounds = window->drawnBounds();
    const int modules = bounds.height() - 48 - 100;
    EXPECT_EQ(base::Rect(1440 - 16 - 292 - 100, 0, 100 + 292 + 16, bounds.height()), bounds);
    EXPECT_EQ(ui::RectF(100, 48, 292, modules), center->controlCenterPager()->geometry());
    const std::vector<render::BackdropItem> &items = window->surface()->backgroundBlurItems();
    ASSERT_EQ(9u, items.size());
    EXPECT_EQ(base::RectF(100, 48, 140, 64), items[0].rect);
    // The bar draws over the frost, and both over the windows.
    EXPECT_EQ(wm::StackingLayer::UnderPanel, wm::layerFor(window->wmWindow()));
    const std::vector<wm::Window *> &order = manager.windows();
    const auto at = [&](const wm::Window *w) { return std::find(order.begin(), order.end(), w) - order.begin(); };
    EXPECT_LT(at(window->wmWindow()), at(bar->wmWindow()));

    // One field behind all the modules, with its own blur and shade; the
    // modules keep theirs.
    const render::GlassParams glass = window->surface()->glass();
    EXPECT_EQ(100, glass.auraSpread);
    EXPECT_FLOAT_EQ(shell::glassFixed(2), glass.auraSigma);
    EXPECT_FLOAT_EQ(0.1f, glass.auraTint[3]);
    EXPECT_EQ(0, glass.auraTint[0]);
    EXPECT_TRUE(glass.auraJoined);
    EXPECT_FALSE(glass.itemsReadAura);
    EXPECT_EQ(shell::panel::panelGlass().blurSigma, glass.blurSigma);

    // A frost that reaches another way moves the window, not the modules.
    style.controlCenter.frost.spread = 40;
    style.controlCenter.frost.blur.reset();
    restyle(style);
    ASSERT_TRUE(center->isOpen(Panel::ControlCenter));
    EXPECT_EQ(base::Rect(1440 - 16 - 292 - 40, 8, 40 + 292 + 16, 40 + modules + 40), window->drawnBounds());
    EXPECT_EQ(base::RectF(40, 40, 140, 64), window->surface()->backgroundBlurItems()[0].rect);
    EXPECT_EQ(40, window->surface()->glass().auraSpread);
    EXPECT_EQ(0, window->surface()->glass().auraSigma);

    // A press in the margin, beside the modules, closes it as one outside does.
    click(1440 - 16 - 292 - 20, 100);
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));

    // Near the left edge the margin stops at the screen's edge.
    center->openPanel(Panel::ControlCenter, bar.get(), base::Rect(0, 0, 40, kMenuBar));
    frame();
    EXPECT_EQ(base::Rect(0, 8, 16 + 292 + 40, 40 + modules + 40),
              center->popupWindow(Panel::ControlCenter)->drawnBounds());
    EXPECT_EQ(16, center->controlCenterPager()->geometry().x);

    // Reduce Transparency leaves the modules with no frost and no room for one.
    center->closePanels();
    test::runFor(std::chrono::milliseconds(5));
    render::setOpaqueBackdrop(render::Color {0.5, 0.5, 0.5, 1});
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    EXPECT_EQ(292, center->popupWindow(Panel::ControlCenter)->drawnBounds().width());
    EXPECT_EQ(0, center->popupWindow(Panel::ControlCenter)->surface()->glass().auraSpread);
    render::setOpaqueBackdrop(std::nullopt);
}

TEST_F(ControlCenterTest, ChangingHowTheModulesAreDrawnClosesTheControlCenter)
{
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    ShellStyle style;
    style.controlCenter.modules = ModulesStyle::Separate;
    restyle(style);
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    EXPECT_EQ(292, center->popupWindow(Panel::ControlCenter)->drawnBounds().width());
    restyle({});
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));
}

TEST_F(ControlCenterTest, WithAPresenceEachSeparateModulesGlassComesAndGoes)
{
    ShellStyle style;
    style.controlCenter.modules = ModulesStyle::Separate;
    style.controlCenter.frost = {2.0, 100.0, 0.1};
    restyle(style);
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    const render::GlassParams whole = center->popupWindow(Panel::ControlCenter)->surface()->glass();
    const std::vector<render::BackdropItem> wholeItems =
            center->popupWindow(Panel::ControlCenter)->surface()->backgroundBlurItems();
    center->closePanels();
    test::runFor(std::chrono::milliseconds(5));
    const size_t windows = shell->windows().size();

    style.controlCenter.presence = presence();
    restyle(style);
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    const compositor::Surface *surface = window->surface();
    const ui::View *content = center->controlCenterPager();
    frame();
    // Nothing of it there yet: neither blur nor frost.
    EXPECT_EQ(0, surface->glass().blurSigma);
    EXPECT_EQ(0, surface->glass().auraOpacity);
    EXPECT_EQ(0, content->opacity());

    // The blur and the frost are there at once. Each module's own glass
    // fills in at its place, a touch larger and higher as its content is.
    frames(std::chrono::milliseconds(64));
    EXPECT_EQ(whole, surface->glass());
    ASSERT_EQ(wholeItems.size(), surface->backgroundBlurItems().size());
    const render::BackdropItem pill = surface->backgroundBlurItems()[0];
    ASSERT_TRUE(pill.glass);
    EXPECT_EQ(1, pill.opacity);
    EXPECT_GT(pill.glass->tintAlpha, 0);
    EXPECT_LT(pill.glass->tintAlpha, wholeItems[0].glass->tintAlpha);
    EXPECT_LT(pill.glass->displacement, wholeItems[0].glass->displacement);
    EXPECT_EQ(whole.blurSigma, pill.glass->blurSigma);
    EXPECT_GT(pill.rect.width(), 140);
    EXPECT_LT(pill.rect.y(), 48);
    EXPECT_GT(content->opacity(), 0);
    EXPECT_LT(content->opacity(), 1);
    frames(std::chrono::milliseconds(320));
    EXPECT_EQ(whole, surface->glass());
    EXPECT_EQ(wholeItems, surface->backgroundBlurItems());

    // Going, the blur and the frost leave at once and the modules' glass
    // drains; the window stays until it has gone.
    center->closePanels();
    EXPECT_FALSE(center->isOpen(Panel::ControlCenter));
    frames(std::chrono::milliseconds(64));
    ASSERT_EQ(windows + 1, shell->windows().size());
    EXPECT_EQ(0, surface->glass().blurSigma);
    EXPECT_EQ(0, surface->glass().auraOpacity);
    const render::BackdropItem going = surface->backgroundBlurItems()[0];
    EXPECT_GT(going.glass->tintAlpha, 0);
    EXPECT_LT(going.glass->tintAlpha, wholeItems[0].glass->tintAlpha);
    EXPECT_GT(going.rect.width(), 140);
    frames(std::chrono::milliseconds(240));
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_EQ(windows, shell->windows().size());
}

TEST_F(ControlCenterTest, ADetailPageSlidesOverSeparateModulesOnThePanelsGlass)
{
    ShellStyle style;
    style.controlCenter.modules = ModulesStyle::Separate;
    style.controlCenter.radius = 20;
    style.controlCenter.module.refraction = 20;
    restyle(style);
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    const compositor::Surface *surface = window->surface();
    shell::ControlCenterPager *pager = center->controlCenterPager();
    const render::GlassParams panelGlass =
            shell::componentGlass(shell::ShellComponent::ControlCenter, shell::panel::panelGlass(), false);

    center->controlCenterView()->onSoundDetail();
    frames(std::chrono::milliseconds(100));
    ASSERT_GT(pager->progress(), 0);
    ASSERT_LT(pager->progress(), 1);
    // The modules' glass fades out as they slide away, kept inside the
    // frame; the page's fades in over the whole of it, in the panel's own
    // material and corner.
    const std::vector<render::BackdropItem> sliding = surface->backgroundBlurItems();
    ASSERT_EQ(10u, sliding.size());
    const base::Rect bounds = window->drawnBounds();
    const base::RectF frame(0, 0, bounds.width(), bounds.height());
    EXPECT_FLOAT_EQ(float(1 - pager->progress()), sliding[0].opacity);
    EXPECT_LT(sliding[0].rect.x(), 0);
    EXPECT_EQ(frame, sliding[0].clip);
    EXPECT_FLOAT_EQ(shell::glassFixed(20), sliding[0].glass->displacement);
    EXPECT_EQ(frame, sliding[9].rect);
    EXPECT_EQ(20, sliding[9].radius);
    EXPECT_FALSE(sliding[9].circular);
    EXPECT_FLOAT_EQ(float(pager->progress()), sliding[9].opacity);
    EXPECT_EQ(panelGlass, *sliding[9].glass);
    // The page is as wide as the modules' grid.
    EXPECT_EQ(292, bounds.width());

    frames(std::chrono::milliseconds(400));
    const std::vector<render::BackdropItem> page = surface->backgroundBlurItems();
    ASSERT_EQ(1u, page.size());
    EXPECT_EQ(base::RectF(0, 0, 292, window->drawnBounds().height()), page[0].rect);
    EXPECT_EQ(1, page[0].opacity);

    key(KEY_ESC);
    frames(std::chrono::milliseconds(500));
    ASSERT_TRUE(center->isOpen(Panel::ControlCenter));
    EXPECT_EQ(9u, surface->backgroundBlurItems().size());
    EXPECT_EQ(292, window->drawnBounds().width());
}

TEST_F(ControlCenterTest, ADetailPageGrowsOutOfItsTileOnTheOnePanel)
{
    ShellStyle style;
    style.controlCenter.details = DetailsStyle::FromModule;
    restyle(style);
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ControlCenterView *view = center->controlCenterView();
    shell::ControlCenterPager *pager = center->controlCenterPager();
    ASSERT_TRUE(pager->growsFromModule());
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    const int mainHeight = window->drawnBounds().height();
    const ui::RectF tile = view->wirelessCard()->geometry();

    clickView(Panel::ControlCenter, view->wirelessCard());
    test::runFor(std::chrono::milliseconds(5));
    shell::StatusPanelView *page = pager->detailPage();
    ASSERT_NE(nullptr, page);
    frames(std::chrono::milliseconds(100));
    ASSERT_GT(pager->progress(), 0);
    ASSERT_LT(pager->progress(), 1);
    // From the tile's place and corner towards the page's own, clipping the
    // page, whose contents fade in later than it grows.
    const ui::RectF growing = pager->sheetRect();
    EXPECT_LT(growing.x, tile.x);
    EXPECT_GT(growing.x, 0);
    EXPECT_LT(growing.y, tile.y);
    EXPECT_GT(growing.width, tile.width);
    EXPECT_LT(growing.width, 330);
    EXPECT_GT(growing.height, tile.height);
    EXPECT_GT(pager->sheetRadius(), 12);
    EXPECT_LT(pager->sheetRadius(), 16);
    const ui::View *sheet = page->parent();
    ASSERT_NE(pager, sheet);
    EXPECT_NEAR(growing.width, sheet->geometry().width, 0.5);
    EXPECT_TRUE(sheet->clipsChildren());
    EXPECT_DOUBLE_EQ(std::clamp((pager->progress() - 0.25) / 0.6, 0.0, 1.0), page->opacity());
    // The modules fade out where they are, sooner than the page arrives.
    EXPECT_TRUE(view->transform().isIdentity());
    EXPECT_TRUE(page->transform().isIdentity());
    EXPECT_DOUBLE_EQ(1 - std::clamp(pager->progress() / 0.35, 0.0, 1.0), view->opacity());
    // The one panel's glass goes from the modules' size to the page's as a
    // piece of the window's room, which stays as it is meanwhile: neither
    // the window nor the blur behind it is made again each frame.
    const base::Rect room = window->drawnBounds();
    const base::Rect blurred = window->surface()->backgroundBlurRect();
    EXPECT_EQ(330, room.width());
    EXPECT_EQ(std::max(mainHeight, int(std::lround(page->shownBottom()))), room.height());
    EXPECT_EQ(base::Rect(0, 0, room.width(), room.height()), blurred);
    ASSERT_EQ(1u, window->surface()->backgroundBlurItems().size());
    const render::BackdropItem first = window->surface()->backgroundBlurItems()[0];
    EXPECT_EQ(0, first.rect.x());
    EXPECT_EQ(330, first.rect.width());
    EXPECT_EQ(16, first.radius);
    frames(std::chrono::milliseconds(48));
    ASSERT_LT(pager->progress(), 1);
    EXPECT_EQ(room, window->drawnBounds());
    EXPECT_EQ(blurred, window->surface()->backgroundBlurRect());
    ASSERT_EQ(1u, window->surface()->backgroundBlurItems().size());
    EXPECT_EQ(0, window->surface()->backgroundBlurItems()[0].rect.x());
    EXPECT_EQ(330, window->surface()->backgroundBlurItems()[0].rect.width());

    frames(std::chrono::milliseconds(400));
    EXPECT_TRUE(window->surface()->backgroundBlurItems().empty());
    EXPECT_EQ(base::Rect(0, 0, 330, window->drawnBounds().height()), window->surface()->backgroundBlurRect());
    EXPECT_EQ(1, pager->progress());
    EXPECT_EQ(ui::RectF(0, 0, 330, window->drawnBounds().height()), pager->sheetRect());
    EXPECT_EQ(16, pager->sheetRadius());
    EXPECT_EQ(1, page->opacity());
    EXPECT_FALSE(view->isVisible());
    EXPECT_EQ(330, window->drawnBounds().width());

    // Back into its tile.
    key(KEY_ESC);
    frames(std::chrono::milliseconds(100));
    ASSERT_TRUE(center->isOpen(Panel::ControlCenter));
    EXPECT_LT(pager->sheetRect().x, tile.x);
    EXPECT_GT(pager->sheetRect().x, 0);
    EXPECT_EQ(room, window->drawnBounds());
    frames(std::chrono::milliseconds(400));
    EXPECT_EQ(nullptr, pager->detailPage());
    EXPECT_EQ(1, view->opacity());
    EXPECT_EQ(base::Size(330, mainHeight), window->drawnBounds().size());

    // A page no module asked for fades in at its own place.
    view->onSoundDetail();
    frames(std::chrono::milliseconds(100));
    ASSERT_LT(pager->progress(), 1);
    EXPECT_EQ(0, pager->sheetRect().x);
    EXPECT_EQ(330, pager->sheetRect().width);
    EXPECT_EQ(16, pager->sheetRadius());
}

TEST_F(ControlCenterTest, ADetailPageGrowsOutOfItsSeparateModulesGlass)
{
    ShellStyle style;
    style.controlCenter.modules = ModulesStyle::Separate;
    style.controlCenter.details = DetailsStyle::FromModule;
    style.controlCenter.radius = 20;
    style.controlCenter.module.refraction = 40;
    style.controlCenter.module.rim = 0.4;
    restyle(style);
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::ControlCenterView *view = center->controlCenterView();
    shell::ControlCenterPager *pager = center->controlCenterPager();
    shell::ShellWindow *window = center->popupWindow(Panel::ControlCenter);
    const compositor::Surface *surface = window->surface();
    const render::BackdropItem bluetooth = surface->backgroundBlurItems()[1];
    const render::GlassParams module = *bluetooth.glass;
    const render::GlassParams panelGlass =
            shell::componentGlass(shell::ShellComponent::ControlCenter, shell::panel::panelGlass(), false);

    const base::PointF text = centre(Panel::ControlCenter, view->bluetoothCard());
    click(text.x() + 20, text.y());
    test::runFor(std::chrono::milliseconds(5));
    ASSERT_TRUE(pager->isShowingDetail());
    frames(std::chrono::milliseconds(16));
    ASSERT_GT(pager->progress(), 0);
    ASSERT_LT(pager->progress(), shell::ControlCenterPager::kFadeOut);
    // The pill's own glass has become the page's, growing from its place with a
    // corner and a material on their way to the panel's; the other modules'
    // fades out.
    const std::vector<render::BackdropItem> growing = surface->backgroundBlurItems();
    ASSERT_EQ(9u, growing.size());
    for (size_t i = 0; i < 8; ++i) {
        EXPECT_NE(bluetooth.rect, growing[i].rect) << i;
        EXPECT_LT(growing[i].opacity, 1) << i;
        EXPECT_GT(growing[i].opacity, 0) << i;
    }
    const render::BackdropItem &sheet = growing[8];
    EXPECT_EQ(1, sheet.opacity);
    EXPECT_FALSE(sheet.circular);
    EXPECT_NEAR(pager->sheetRect().y, sheet.rect.y(), 0.5);
    EXPECT_LT(sheet.rect.y(), bluetooth.rect.y());
    EXPECT_GT(sheet.rect.width(), 140);
    EXPECT_GT(sheet.rect.height(), 64);
    EXPECT_NEAR(pager->sheetRadius(), sheet.radius, 1e-6);
    EXPECT_LT(sheet.radius, 32);
    EXPECT_GT(sheet.radius, 20);
    EXPECT_LT(sheet.glass->displacement, std::max(module.displacement, panelGlass.displacement));
    EXPECT_GT(sheet.glass->displacement, std::min(module.displacement, panelGlass.displacement));
    EXPECT_LT(sheet.glass->rim, module.rim);
    EXPECT_GT(sheet.glass->rim, panelGlass.rim);

    // The window has the room for the whole way at once: the page is as
    // wide as the modules' grid, so it grows where they are.
    const base::Rect room = window->drawnBounds();
    const base::Rect blurred = surface->backgroundBlurRect();
    EXPECT_EQ(292, room.width());
    EXPECT_EQ(base::Rect(0, 0, room.width(), room.height()), blurred);
    EXPECT_EQ(0, growing[0].rect.x());

    // The modules gone, the page's glass is alone, in the same room behind
    // the same blur.
    frames(std::chrono::milliseconds(120));
    ASSERT_LT(pager->progress(), 1);
    EXPECT_EQ(1u, surface->backgroundBlurItems().size());
    EXPECT_EQ(room, window->drawnBounds());
    EXPECT_EQ(blurred, surface->backgroundBlurRect());
    frames(std::chrono::milliseconds(400));
    const std::vector<render::BackdropItem> page = surface->backgroundBlurItems();
    ASSERT_EQ(1u, page.size());
    EXPECT_EQ(base::RectF(0, 0, 292, window->drawnBounds().height()), page[0].rect);
    EXPECT_EQ(20, page[0].radius);
    EXPECT_EQ(panelGlass, *page[0].glass);

    // And back into the pill, the modules there again.
    key(KEY_ESC);
    frames(std::chrono::milliseconds(500));
    ASSERT_EQ(9u, surface->backgroundBlurItems().size());
    EXPECT_EQ(bluetooth, surface->backgroundBlurItems()[1]);
}

TEST_F(ControlCenterTest, AHeldSliderKnobStaysSolidUntilTheLookLiftsItIntoALens)
{
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    shell::LevelSlider *slider = center->controlCenterView()->soundSlider()->slider();
    const compositor::Surface *surface = center->popupWindow(Panel::ControlCenter)->surface();
    base::PointF point = centre(Panel::ControlCenter, slider);
    press(point.x(), point.y());
    frames(std::chrono::milliseconds(300));
    EXPECT_TRUE(slider->isPressed());
    EXPECT_EQ(0, slider->lift());
    // At rest the sliders wear their track and knob glass; holding the knob
    // solid changes none of it.
    EXPECT_FALSE(surface->contentGlassItems().empty());
    EXPECT_EQ(4u, surface->contentGlassItems().size());
    release();
    frames(std::chrono::milliseconds(300));

    ShellStyle style;
    style.controlCenter.knob = KnobStyle::Lens;
    restyle(style);
    ASSERT_TRUE(center->isOpen(Panel::ControlCenter));
    // Held: the knob grows into a clear lens over the panel's own content.
    point = centre(Panel::ControlCenter, slider);
    press(point.x(), point.y());
    frames(std::chrono::milliseconds(300));
    EXPECT_DOUBLE_EQ(1, slider->lift());
    const double side = shell::LevelSlider::kHeight * shell::LevelSlider::kLiftedScale;
    const auto lifted = std::find_if(surface->contentGlassItems().begin(), surface->contentGlassItems().end(),
                                     [side](const render::BackdropItem &item) {
                                         return std::abs(item.rect.width() - side) < 0.01
                                                 && std::abs(item.rect.height() - side) < 0.01;
                                     });
    ASSERT_NE(lifted, surface->contentGlassItems().end());
    const render::BackdropItem lens = *lifted;
    EXPECT_NEAR(side, lens.rect.height(), 0.01);
    EXPECT_NEAR(side, lens.rect.width(), 0.01);
    EXPECT_TRUE(lens.circular);
    EXPECT_EQ(1, lens.opacity);
    // About the knob's own centre, at the level's end.
    const ui::PointF track = slider->mapToWindow({0, 0});
    const double travel = slider->geometry().width - shell::LevelSlider::kHeight;
    EXPECT_NEAR(track.x + shell::LevelSlider::kHeight / 2 + travel * slider->position(),
                lens.rect.x() + lens.rect.width() / 2, 0.01);
    EXPECT_NEAR(track.y + shell::LevelSlider::kHeight / 2, lens.rect.y() + lens.rect.height() / 2, 0.01);
    // The lens itself: neither blur nor tint, and no further than it bends.
    // All the sliders' glass shares one capture, wide enough for the widest
    // bend among them.
    const render::GlassParams glass = surface->contentGlass();
    EXPECT_EQ(shell::panel::sliderGlassBackdrop(), glass);
    ASSERT_TRUE(lens.glass);
    EXPECT_EQ(shell::LevelSlider::knobGlassParams(side), *lens.glass);
    EXPECT_EQ(0, lens.glass->blurSigma);
    EXPECT_EQ(0, lens.glass->tintAlpha);
    EXPECT_GT(lens.glass->displacement, 0);
    EXPECT_GT(lens.glass->sampleReach, 0);
    EXPECT_LT(lens.glass->sampleReach, 30);
    // Nor does Reduce Transparency make it a solid over the track.
    render::setOpaqueBackdrop(render::Color {0.5, 0.5, 0.5, 1});
    EXPECT_FALSE(render::usesOpaqueBackdrop(shell::LevelSlider::knobGlassParams(side)));
    EXPECT_FALSE(render::usesOpaqueBackdrop(glass));
    render::setOpaqueBackdrop(std::nullopt);
    // The panel's own glass is as it was.
    EXPECT_EQ(shell::panel::panelGlass(), center->popupWindow(Panel::ControlCenter)->surface()->glass());

    // Dragged, the lens follows the knob.
    move(point.x() + 40, point.y());
    frames(std::chrono::milliseconds(50));
    const auto dragged = std::find_if(surface->contentGlassItems().begin(), surface->contentGlassItems().end(),
                                      [side](const render::BackdropItem &item) {
                                          return std::abs(item.rect.width() - side) < 0.01;
                                      });
    ASSERT_NE(dragged, surface->contentGlassItems().end());
    EXPECT_NEAR(lens.rect.x() + 40, dragged->rect.x(), 2);

    // Let go: back to the solid knob, the lens gone.
    release();
    frames(std::chrono::milliseconds(32));
    const auto settling = std::find_if(surface->contentGlassItems().begin(), surface->contentGlassItems().end(),
                                       [&lens](const render::BackdropItem &item) {
                                           return std::abs(item.rect.x() + item.rect.width() / 2
                                                           - (lens.rect.x() + lens.rect.width() / 2))
                                                   < std::abs(item.rect.width() - lens.rect.width()) + 10
                                                   && item.glass && item.glass->tintAlpha == 0
                                                   && item.rect.width() <= lens.rect.width() + 0.01
                                                   && item.rect.width() > 0;
                                       });
    ASSERT_NE(settling, surface->contentGlassItems().end());
    EXPECT_LT(settling->opacity, 1);
    EXPECT_LT(settling->rect.width(), side);
    frames(std::chrono::milliseconds(300));
    EXPECT_DOUBLE_EQ(0, slider->lift());
    EXPECT_FALSE(std::any_of(surface->contentGlassItems().begin(), surface->contentGlassItems().end(),
                             [side](const render::BackdropItem &item) {
                                 return std::abs(item.rect.width() - side) < 0.01
                                         && std::abs(item.rect.height() - side) < 0.01;
                             }));
}

TEST_F(ControlCenterTest, GoingLetsGoOfAHeldSliderAndItsLens)
{
    ShellStyle style;
    style.controlCenter.knob = KnobStyle::Lens;
    style.controlCenter.presence = presence();
    restyle(style);
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frames(std::chrono::milliseconds(400));
    shell::LevelSlider *slider = center->controlCenterView()->soundSlider()->slider();
    const compositor::Surface *surface = center->popupWindow(Panel::ControlCenter)->surface();
    const base::PointF point = centre(Panel::ControlCenter, slider);
    press(point.x(), point.y());
    frames(std::chrono::milliseconds(300));
    ASSERT_TRUE(slider->isPressed());
    ASSERT_FALSE(surface->contentGlassItems().empty());

    center->closePanels();
    EXPECT_FALSE(slider->isPressed());
    EXPECT_EQ(0, slider->lift());
    frame();
    // The lens let go with the press; the going panel's sliders keep theirs.
    const double side = shell::LevelSlider::kHeight * shell::LevelSlider::kLiftedScale;
    EXPECT_FALSE(std::any_of(surface->contentGlassItems().begin(), surface->contentGlassItems().end(),
                             [side](const render::BackdropItem &item) {
                                 return std::abs(item.rect.width() - side) < 0.01
                                         && std::abs(item.rect.height() - side) < 0.01;
                             }));
    frames(std::chrono::milliseconds(400));
    release();
}

TEST_F(ControlCenterTest, DefaultPanelFollowsDeviceChangesWhileOpen)
{
    using Ethernet = shell::NetworkDevices::Ethernet;
    services->mediaState.hasPlayer = true;
    services->mediaState.playing = true;
    services->mediaState.canControl = true;
    services->mediaState.canPause = true;
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frame();
    auto *view = center->controlCenterView();
    auto *window = center->popupWindow(Panel::ControlCenter);
    const auto full = window->drawnBounds();
    const double scaledHeight = view->windowHeight(1.75);
    const auto sound = view->soundSlider()->geometry();
    services->bluetoothAdapter = false;
    services->changed();
    frame();
    EXPECT_EQ(sound, view->soundSlider()->geometry());
    clickView(Panel::ControlCenter, view->media()->playButton());
    services->wifiAdapter = false;
    services->ethernet = Ethernet::Connecting;
    services->changed();
    frame();
    EXPECT_EQ(full, window->drawnBounds());
    EXPECT_FALSE(view->wirelessCard()->isVisible());
    EXPECT_TRUE(view->ethernetCard()->isVisible());
    const auto *ethernetIcon = view->ethernetCard()->artwork();
    EXPECT_TRUE(ethernetIcon->isVisible());
    EXPECT_TRUE(std::filesystem::is_regular_file(ethernetIcon->file()));
    clickPlate(view->ethernetCard());
    frames(std::chrono::milliseconds(420));
    auto *page = dynamic_cast<shell::EthernetPanel *>(center->controlCenterPager()->detailPage());
    ASSERT_NE(nullptr, page);
    const double connecting = page->contentHeight();
    services->ethernet = Ethernet::Connected;
    services->ipv4 = "192.0.2.1";
    services->ipv6 = "2001:db8::1";
    services->changed();
    frames(std::chrono::milliseconds(420));
    EXPECT_GT(page->contentHeight(), connecting);
    EXPECT_TRUE(view->ethernetCard()->isChecked());
    EXPECT_EQ(shell::shellDataFile("controlcenter/dark/network-wired-symbolic.svg"), ethernetIcon->file());
    EXPECT_TRUE(std::filesystem::is_regular_file(ethernetIcon->file()));
    EXPECT_EQ(0, services->scans);
    key(KEY_ESC);
    frames(std::chrono::milliseconds(420));

    services->ethernet = Ethernet::NoCarrier;
    services->changed();
    frames(std::chrono::milliseconds(80));
    EXPECT_LT(window->drawnBounds().height(), full.height());
    EXPECT_GT(window->drawnBounds().height(), full.height() - 66);
    frames(std::chrono::milliseconds(420));
    EXPECT_EQ(base::Rect(full.x(), full.y(), 330, full.height() - 66), window->drawnBounds());
    EXPECT_EQ(base::Rect(0, 0, 330, full.height() - 66), window->surface()->backgroundBlurRect());
    EXPECT_EQ(sound.y - 66, view->soundSlider()->geometry().y);
    EXPECT_EQ(scaledHeight - 66, view->windowHeight(1.75));
    clickView(Panel::ControlCenter, view->media()->playButton());

    services->wifiAdapter = services->bluetoothAdapter = true;
    services->changed();
    frames(std::chrono::milliseconds(420));
    EXPECT_EQ(full, window->drawnBounds());
    EXPECT_EQ(sound, view->soundSlider()->geometry());
    clickView(Panel::ControlCenter, view->media()->playButton());
    EXPECT_EQ((std::vector<std::string> {"pause", "pause", "pause"}), services->media_);

    services->wifiAdapter = false;
    services->ethernet = Ethernet::Connected;
    services->adjustable = services->sink = false;
    services->changed();
    frame();
    EXPECT_FALSE(view->brightnessSlider()->isVisible());
    EXPECT_FALSE(view->soundSlider()->isVisible());
    EXPECT_TRUE(view->cameraCard()->isVisible());
    EXPECT_TRUE(view->microphoneCard()->isVisible());
    clickView(Panel::ControlCenter, view->ethernetCard());
    frames(std::chrono::milliseconds(420));
    ASSERT_NE(nullptr, center->controlCenterPager()->detailPage());
    clickView(Panel::ControlCenter, center->controlCenterPager()->detailPage()->settingsLink());
    ASSERT_FALSE(services->settings.empty());
    EXPECT_EQ((std::vector<std::string> {"-m", "ethernet"}), services->settings.back());
}
