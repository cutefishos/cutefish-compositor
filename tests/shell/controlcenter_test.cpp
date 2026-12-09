// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "controlcenter_test_fixture.h"

TEST_F(ControlCenterTest, CardsToggleTheirServices)
{
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frames(std::chrono::milliseconds(500));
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
    clickView(Panel::ControlCenter, view->darkModeCard());
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_TRUE(services->dnd);
    EXPECT_EQ(1, services->darkRequested);
    EXPECT_TRUE(view->doNotDisturbCard()->isChecked());
    // A pill now: its title whole beside its disc, on two lines, its state under it.
    for (const auto &child : view->doNotDisturbCard()->children()) {
        if (auto *label = dynamic_cast<const ui::Label *>(child.get()); label && label->isVisible()) {
            EXPECT_FALSE(label->isElided()) << label->text();
            EXPECT_LE(label->geometry().y + label->geometry().height, view->doNotDisturbCard()->geometry().height);
        }
    }

    const int before = center->popupWindow(Panel::ControlCenter)->drawnBounds().height();
    services->hardware = false;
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
    frames(std::chrono::milliseconds(500));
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

    // Off the disc, the pill's title opens the detail.
    const base::PointF card = centre(Panel::ControlCenter, wireless);
    EXPECT_GT(card.x() - window->drawnBounds().x(), wireless->mapToWindow({0, 0}).x + wireless->plateRect().width + 13);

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
    EXPECT_LT(view->opacity(), 1);
    // One size for the whole morph, not a resize each frame.
    const base::Size morphSize = window->drawnBounds().size();
    frames(std::chrono::milliseconds(50));
    EXPECT_EQ(morphSize, window->drawnBounds().size());
    // The page grows out of the Wi-Fi pill, in the modules' width and margins.
    EXPECT_EQ(kSide + 292 + kEdge, window->drawnBounds().width());
    EXPECT_EQ(1440 - 6, window->drawnBounds().right() - 6);
    const ui::RectF growing = pager->sheetRect();
    const ui::RectF pill = wireless->geometry();
    EXPECT_GT(growing.width, pill.width);
    EXPECT_LT(growing.width, 292);
    EXPECT_GT(pager->sheetRadius(), shell::ControlCenterPager::kPageRadius - 0.01);
    EXPECT_LT(pager->sheetRadius(), 32);
    // The other modules fade out, the pill's own glass becomes the page's.
    const std::vector<render::BackdropItem> &morphing = window->surface()->backgroundBlurItems();
    ASSERT_EQ(8u, morphing.size());
    EXPECT_LT(morphing.front().opacity, 1.0f);
    EXPECT_EQ(1.0f, morphing.back().opacity);
    EXPECT_NEAR(pager->sheetRadius(), morphing.back().radius, 1e-6);
    frames(std::chrono::milliseconds(500));
    EXPECT_EQ(1, pager->progress());
    EXPECT_FALSE(view->isVisible());
    EXPECT_EQ(1, panel->opacity());
    const int detailHeight = int(std::lround(panel->shownBottom()));
    EXPECT_NE(mainHeight, detailHeight);
    EXPECT_EQ(base::Rect(1440 - kEdge - 292 - kSide, 0, kSide + 292 + kEdge, kTop + detailHeight + kSide), window->drawnBounds());
    ASSERT_EQ(1u, window->surface()->backgroundBlurItems().size());
    const render::BackdropItem page = window->surface()->backgroundBlurItems().front();
    EXPECT_EQ(base::RectF(kSide, kTop, 292, detailHeight), page.rect);
    EXPECT_EQ(shell::ControlCenterPager::kPageRadius, page.radius);
    EXPECT_EQ(1.0f, page.opacity);
    ASSERT_TRUE(page.glass);
    EXPECT_EQ(shell::shellGlass(shell::GlassRole::Module, {292, double(detailHeight)}),
              *page.glass);
    ASSERT_EQ(2u, panel->rows().size());
    EXPECT_EQ(292 - 2 * 6, panel->rows()[0]->geometry().width);
    expectFooterGaps(panel, panel->rows().back());

    // A click on the Control Center's bar item goes back to the modules.
    EXPECT_TRUE(center->backFromDetail(Panel::ControlCenter));
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_TRUE(center->isOpen(Panel::ControlCenter));
    EXPECT_FALSE(pager->isShowingDetail());
    frames(std::chrono::milliseconds(500));
    EXPECT_EQ(nullptr, pager->detailPage());
    EXPECT_TRUE(view->isVisible());
    EXPECT_EQ(1, view->opacity());
    EXPECT_EQ(base::Rect(1440 - kEdge - 292 - kSide, 0, kSide + 292 + kEdge, mainHeight), window->drawnBounds());
    EXPECT_FALSE(center->backFromDetail(Panel::ControlCenter));

    // Under the pointer a pill with a page shows its chevron, and a slider
    // tile its knob and, when it has a page, its chevron.
    shell::TileSlider *sound = view->soundSlider();
    shell::CardItem *bluetoothPill = view->bluetoothCard();
    EXPECT_EQ(0, bluetoothPill->chevron()->shown());
    const base::PointF pillCentre = centre(Panel::ControlCenter, bluetoothPill);
    move(pillCentre.x(), pillCentre.y());
    frames(std::chrono::milliseconds(200));
    EXPECT_EQ(1, bluetoothPill->chevron()->shown());
    EXPECT_EQ(0, sound->chevron()->shown());
    EXPECT_EQ(0, sound->slider()->knobOpacity());
    const base::PointF soundCentre = centre(Panel::ControlCenter, sound);
    move(soundCentre.x(), soundCentre.y() - 16);
    frames(std::chrono::milliseconds(200));
    EXPECT_EQ(0, bluetoothPill->chevron()->shown());
    EXPECT_EQ(1, sound->chevron()->shown());
    EXPECT_EQ(1, sound->slider()->knobOpacity());
    EXPECT_EQ(0, view->brightnessSlider()->chevron()->shown());

    // Anywhere on Sound but its line opens its page: no button of its own.
    EXPECT_TRUE(sound->hasDetail());
    EXPECT_FALSE(view->brightnessSlider()->hasDetail());
    const auto *soundTitle = static_cast<const ui::Label *>(sound->children().front().get());
    const ui::PointF soundOrigin = sound->mapToWindow({soundTitle->geometry().x + 4, soundTitle->geometry().y + 4});
    click(popup.x() + soundOrigin.x, popup.y() + soundOrigin.y);
    frames(std::chrono::milliseconds(500));
    auto *volume = dynamic_cast<shell::VolumePanel *>(pager->detailPage());
    ASSERT_NE(nullptr, volume);
    ASSERT_EQ(2u, volume->rows().size());
    EXPECT_EQ(292 - 2 * 6, volume->rows()[0]->geometry().width);
    EXPECT_EQ(1, volume->slider()->knobOpacity());
    EXPECT_EQ(int(std::lround(volume->shownBottom())) + kTop + kSide, window->drawnBounds().height());
    key(KEY_ESC);
    frames(std::chrono::milliseconds(420));
    EXPECT_EQ(nullptr, pager->detailPage());
    EXPECT_TRUE(center->isOpen(Panel::ControlCenter));

    services->devices = {{"/dev/a", "AirPods", "audio-headphones", true, false, 72}};
    shell::CardItem *bluetooth = view->bluetoothCard();
    clickView(Panel::ControlCenter, bluetooth);
    frames(std::chrono::milliseconds(500));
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
    frames(std::chrono::milliseconds(500));
    frame();
    shell::ControlCenterView *view = center->controlCenterView();
    shell::LevelSlider *sound = view->soundSlider()->slider();
    EXPECT_NEAR(0.36, sound->position(), 1e-9);

    // The pointer sets the level where it presses.
    const ui::PointF origin = sound->mapToWindow({0, 0});
    const base::Rect popup = center->popupWindow(Panel::ControlCenter)->drawnBounds();
    click(popup.x() + origin.x + sound->geometry().width * 0.5, popup.y() + origin.y + 11);
    EXPECT_NEAR(0.5, services->volumeValue, 0.011);
    EXPECT_FALSE(services->mutedValue);

    input.onPointerAxis(at(time += 5), base::PointF(0, -10), true);
    frame();
    EXPECT_NEAR(0.55, services->volumeValue, 0.011);

    shell::LevelSlider *display = view->brightnessSlider()->slider();
    const ui::PointF displayOrigin = display->mapToWindow({0, 0});
    click(popup.x() + displayOrigin.x + 0.5, popup.y() + displayOrigin.y + 11);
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
    EXPECT_EQ(base::Rect(1440 - 293 + 40 - 3 - 320, 38, 320, shown), bounds);
    EXPECT_EQ(base::Rect(1440 - 293 + 40 - 3 - 320, 38, 320, 960 - kMenuBar - kDock - 12),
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
    test::runFor(std::chrono::milliseconds(100));
    frame();
    EXPECT_LT(panel->shownBottom(), open);
    EXPECT_GT(panel->shownBottom(), panel->contentHeight());
    window = center->popupWindow(Panel::Network);
    const int shrinking = int(std::lround(panel->shownBottom()));
    EXPECT_EQ(shrinking, window->geometry().height());
    EXPECT_EQ(base::Rect(0, 0, 320, shrinking), window->surface()->backgroundBlurRect());
    test::runFor(std::chrono::milliseconds(400));
    frame();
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
    frames(std::chrono::milliseconds(500));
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

TEST_F(ControlCenterTest, TheDeviceUsersCapsuleNamesWhoUsesTheCameraAndOpensItsPage)
{
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frames(std::chrono::milliseconds(500));
    frame();
    shell::ControlCenterView *view = center->controlCenterView();
    const int before = center->popupWindow(Panel::ControlCenter)->drawnBounds().height();
    const ui::RectF cards = view->wirelessCard()->geometry();
    services->users = {{"Camera", "org.example.Camera", true, true, false}};
    services->changed();
    test::runFor(std::chrono::milliseconds(5));
    frame();
    // A capsule as wide as its badge and name, centred over the modules, and
    // the gap below; its own glass on top.
    shell::DeviceUsersTile *users = view->deviceUsers();
    const ui::RectF capsule = users->geometry();
    EXPECT_EQ(shell::DeviceUsersTile::kHeight, capsule.height);
    EXPECT_LT(capsule.width, shell::ControlCenterView::kWidth / 2);
    EXPECT_NEAR(shell::ControlCenterView::kWidth / 2, capsule.x + capsule.width / 2, 0.01);
    const ui::Label *names = nullptr;
    for (const auto &child : users->children()) {
        if (auto *label = dynamic_cast<const ui::Label *>(child.get()))
            names = label;
    }
    ASSERT_NE(nullptr, names);
    EXPECT_EQ("Camera", names->text());
    EXPECT_FALSE(names->isElided());
    const int after = center->popupWindow(Panel::ControlCenter)->drawnBounds().height();
    EXPECT_NEAR(before + capsule.height + 12, after, 1);
    EXPECT_NEAR(cards.y + capsule.height + 12, view->wirelessCard()->geometry().y, 0.01);
    test::runFor(std::chrono::milliseconds(5));
    frame();
    const std::vector<render::BackdropItem> &items =
            center->popupWindow(Panel::ControlCenter)->surface()->backgroundBlurItems();
    ASSERT_EQ(9u, items.size());
    EXPECT_EQ(base::RectF(kSide + capsule.x, kTop, capsule.width, capsule.height), items.front().rect);
    EXPECT_EQ(capsule.height / 2, items.front().radius);
    EXPECT_TRUE(items.front().circular);

    // Pressed, it opens the page that allows each, growing out of it.
    clickView(Panel::ControlCenter, users);
    frames(std::chrono::milliseconds(500));
    ASSERT_TRUE(center->controlCenterPager()->isShowingDetail());
    EXPECT_EQ(users, view->detailSource());
    EXPECT_NE(nullptr, dynamic_cast<shell::PrivacyPanel *>(center->controlCenterPager()->detailPage()));
    EXPECT_FALSE(services->camera);
}

TEST_F(ControlCenterTest, TheCameraAndMicrophoneOpenAPageThatAllowsEachAndNamesWhoUsesIt)
{
    services->microphone = true;
    services->users = {{"Meet", "org.example.Meet", false, true, false}};
    center->openPanel(Panel::ControlCenter, bar.get(), item(178));
    frames(std::chrono::milliseconds(500));
    shell::ControlCenterView *view = center->controlCenterView();
    shell::CardItem *privacy = view->privacyCard();
    EXPECT_EQ(shell::CardItem::Shape::Circle, privacy->shape());
    EXPECT_FALSE(privacy->isChecked());

    // A press opens the page rather than toggling either.
    clickView(Panel::ControlCenter, privacy);
    frames(std::chrono::milliseconds(500));
    EXPECT_FALSE(services->camera);
    EXPECT_TRUE(services->microphone);
    ASSERT_TRUE(center->controlCenterPager()->isShowingDetail());
    EXPECT_EQ(privacy, view->detailSource());
    auto *page = dynamic_cast<shell::PrivacyPanel *>(center->controlCenterPager()->detailPage());
    ASSERT_NE(nullptr, page);
    EXPECT_FALSE(page->cameraRow()->isActive());
    EXPECT_TRUE(page->microphoneRow()->isActive());

    clickView(Panel::ControlCenter, page->cameraRow());
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_TRUE(services->camera);
    EXPECT_TRUE(page->cameraRow()->isActive());
    clickView(Panel::ControlCenter, page->microphoneRow());
    test::runFor(std::chrono::milliseconds(5));
    EXPECT_FALSE(services->microphone);
    EXPECT_FALSE(page->microphoneRow()->isActive());

    key(KEY_ESC);
    frames(std::chrono::milliseconds(500));
    EXPECT_FALSE(center->controlCenterPager()->isShowingDetail());
    EXPECT_TRUE(center->isOpen(Panel::ControlCenter));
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

TEST_F(ControlCenterTest, AMenuBarPanelHangsFromItsItemsEdge)
{
    // With room to its right, from the item's left edge.
    center->openPanel(Panel::Volume, bar.get(), item(600));
    frames(std::chrono::milliseconds(500));
    const int width = int(shell::status_panel::kWidth);
    EXPECT_EQ(kOutput.width() - 600 + 3, center->popupWindow(Panel::Volume)->geometry().x());
    center->closePanels();
    frames(std::chrono::milliseconds(500));

    // Near the screen's right, from the item's right edge rather than the
    // screen's.
    center->openPanel(Panel::Volume, bar.get(), item(240));
    frames(std::chrono::milliseconds(500));
    EXPECT_EQ(kOutput.width() - 240 + 40 - 3 - width, center->popupWindow(Panel::Volume)->geometry().x());
}
