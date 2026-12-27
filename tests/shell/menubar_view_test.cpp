// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <ctime>
#include <thread>

#include <linux/input-event-codes.h>

#include <gtest/gtest.h>

#include "base/file.h"
#include "compositor/compositor.h"
#include "compositor/menu_model.h"
#include "compositor/surface.h"
#include "dbus_test_client.h"
#include "fake_renderer.h"
#include "input/input_manager.h"
#include "input/keyboard_settings.h"
#include "input/seat.h"
#include "loop_test_util.h"
#include "process_test_util.h"
#include "scene/node.h"
#include "scene/scene.h"
#include "render/renderer.h"
#include "shell/shell.h"
#include "shell/shell_data.h"
#include "shell/shell_window.h"
#include "shell/menubar/bar_item.h"
#include "shell/menubar/battery.h"
#include "shell/menubar/menu_popup.h"
#include "shell/menubar/device_usage.h"
#include "shell/menubar/menu_bar.h"
#include "shell/menubar/menu_bar_backdrop.h"
#include "shell/wallpaper/wallpaper.h"
#include "shell/menubar/menu_bar_window.h"
#include "shell/menubar/status_icon.h"
#include "shell/menubar/status_items_view.h"
#include "shell/menubar/system_tray_view.h"
#include "shell_test_util.h"
#include "shm_test_util.h"
#include "menubar_fakes.h"
#include "temporary_directory.h"
#include "ui/bitmap.h"
#include "ui/embedded_window.h"
#include "ui/menu.h"
#include "ui/theme.h"
#include "wm/status_items.h"
#include "wm/window.h"
#include "wm/window_manager.h"
#include "wm/window_visual_controller.h"

using namespace cutefish;
namespace dbus = base::dbus;
using Panel = shell::MenuBarPanels::Panel;

namespace {

input::Timestamp at(int ms)
{
    return input::Timestamp(std::chrono::milliseconds(ms));
}

const base::Rect kOutput(0, 0, 1440, 960);

dbus::Connection *sessionBus()
{
    return dbus::Connection::session(core::mainLoop());
}

class FakeIndicators final : public shell::MenuBarIndicators
{
public:
    Audio audio() const override { return m_audio; }
    Network network() const override { return m_network; }
    Bluetooth bluetooth() const override { return m_bluetooth; }

    Audio m_audio;
    Network m_network;
    Bluetooth m_bluetooth;
};

class FakePanels final : public shell::MenuBarPanels
{
public:
    bool hasPanel(Panel panel) const override { return panel != Panel::NotificationCenter; }

    void openPanel(Panel panel, shell::ShellWindow *bar, const base::Rect &anchor) override
    {
        opened.push_back(panel);
        m_open = panel;
        m_isOpen = true;
        lastBar = bar;
        lastAnchor = anchor;
        panelsChanged();
    }

    void closePanels() override
    {
        ++closes;
        if (!m_isOpen)
            return;
        m_isOpen = false;
        panelsChanged();
    }

    bool isOpen(Panel panel) const override { return m_isOpen && m_open == panel; }

    std::vector<Panel> opened;
    int closes = 0;
    shell::ShellWindow *lastBar = nullptr;
    base::Rect lastAnchor;

private:
    Panel m_open = Panel::ControlCenter;
    bool m_isOpen = false;
};

class MenuBarViewTest : public testing::Test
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
    input::KeyboardSettings keyboard {directory.filePath("compositor.conf")};
    std::unique_ptr<shell::Shell> shell;
    shell::MenuBarWindow *bar = nullptr;
    int time = 1000;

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
        apps->scan();
        shell->setApplications(std::move(apps));
        shell->setTaskWindows(std::make_unique<test::FakeTaskWindows>());
        directory.write("shell.conf", "");
        auto backend = std::make_unique<shell::MenuBar>(sessionBus(), dbus::Connection::system(core::mainLoop()),
                                                        &shell->tasks(), directory.filePath("shell.conf"));
        bar = shell->addComponent(std::make_unique<shell::MenuBarWindow>(shell.get(), std::move(backend), &keyboard));
        frame();
    }

    void TearDown() override
    {
        shell.reset();
        seat.shutdown();
    }

    void frame() { compositor.updateTextures(renderer); }

    void move(double x, double y)
    {
        input.onPointerMotionAbsolute(at(time += 20), {x, y});
        frame();
    }

    void key(uint32_t code)
    {
        input.onKey(at(time += 20), code, true);
        input.onKey(at(time += 20), code, false);
        frame();
    }

    void click(double x, double y, uint32_t button = BTN_LEFT)
    {
        move(x, y);
        input.onPointerButton(at(time += 20), button, true);
        input.onPointerButton(at(time += 20), button, false);
        frame();
    }

    static ui::RectF onScreen(const ui::View *view)
    {
        const ui::PointF origin = view->mapToWindow({0, 0});
        return {origin.x, origin.y, view->geometry().width, view->geometry().height};
    }
};

} // namespace

TEST_F(MenuBarViewTest, TheBarIsAPanelAlongThePrimaryOutputsTop)
{
    wm::Window *window = bar->window()->wmWindow();
    ASSERT_NE(nullptr, window);
    EXPECT_EQ(wm::WindowRole::Panel, window->role());
    EXPECT_EQ(wm::FocusPolicy::NoFocus, window->focusPolicy());
    EXPECT_EQ(base::Rect(0, 0, 1440, 32), window->bounds());
    EXPECT_EQ(base::Rect(0, 32, 1440, 928), shell->workArea(*shell->output({})));

    manager.setOutputBounds({0, 0, 1280, 800});
    test::runFor(std::chrono::milliseconds(20));
    frame();
    EXPECT_EQ(base::Rect(0, 0, 1280, 32), bar->window()->wmWindow()->bounds());
}

TEST_F(MenuBarViewTest, ItemsAbutTheEdgeAndEachOther)
{
    const ui::RectF clock = onScreen(bar->clock());
    EXPECT_NEAR(1440, clock.x + clock.width, 1);
    EXPECT_DOUBLE_EQ(32, clock.height);
    // 6 + text + 12 + 12.
    EXPECT_GT(clock.width, 30);

    // The control centre's icon: 12 + 16 + 12, right before the clock.
    const ui::RectF control = onScreen(bar->controlIcon());
    EXPECT_DOUBLE_EQ(40, control.width);
    EXPECT_DOUBLE_EQ(clock.x, control.x + control.width);
    EXPECT_EQ(shell::shellDataFile("menubar/light/control.svg").empty(), false);

    move(control.x + 20, 16);
    EXPECT_FALSE(bar->controlIcon()->isPlateShown());
    bar->controlIcon()->setChecked(true);
    EXPECT_TRUE(bar->controlIcon()->isPlateShown());
    const ui::RectF plate = bar->controlIcon()->plateRect();
    EXPECT_DOUBLE_EQ(3, plate.x);
    EXPECT_DOUBLE_EQ(34, plate.width);
    EXPECT_DOUBLE_EQ(4, plate.y);
    EXPECT_DOUBLE_EQ(24, plate.height);
    EXPECT_FALSE(bar->lightContents());
    EXPECT_EQ(26, bar->controlIcon()->plateColor().a);
    EXPECT_EQ(0, bar->controlIcon()->plateColor().r);
    bar->controlIcon()->setChecked(false);

    EXPECT_FALSE(bar->volumeIcon()->isVisible());
    EXPECT_FALSE(bar->networkIcon()->isVisible());
    EXPECT_EQ(bar->menuBar().battery().isAvailable(), bar->batteryIcon()->isVisible());
}

TEST_F(MenuBarViewTest, AnUnchangedClockDrawsNoFrame)
{
    // Not across a minute's end.
    if (std::time(nullptr) % 60 >= 58)
        std::this_thread::sleep_for(std::chrono::seconds(3));
    bar->updateClock();
    frame();

    const ui::FrameStatistics &statistics = bar->window()->window()->frameStatistics();
    const uint64_t rendered = statistics.rendered;
    bar->updateClock();
    frame();
    EXPECT_EQ(rendered, statistics.rendered);
    move(onScreen(bar->clock()).x + 20, 16);
    EXPECT_EQ(rendered, statistics.rendered);

    bar->clock()->setChecked(true);
    frame();
    EXPECT_GT(statistics.rendered, rendered);
}

TEST_F(MenuBarViewTest, IndicatorsPickTheIcons)
{
    FakeIndicators indicators;
    indicators.m_audio = {true, false, 0.5};
    indicators.m_network = {true, true, false, "Home", "network-wireless-connected-66"};
    bar->setIndicators(&indicators);
    frame();
    EXPECT_TRUE(bar->volumeIcon()->isVisible());
    EXPECT_EQ("audio-volume-medium-symbolic", bar->volumeIcon()->iconName());
    EXPECT_EQ("network-wireless-connected-66", bar->networkIcon()->glyph());

    indicators.m_audio = {true, false, 0.2};
    indicators.m_network = {true, true, false, "", ""};
    indicators.changed();
    EXPECT_EQ("audio-volume-low-symbolic", bar->volumeIcon()->iconName());
    EXPECT_EQ("network-wireless-connected-00", bar->networkIcon()->glyph());

    indicators.m_audio = {true, true, 0.9};
    indicators.m_network = {true, false, false, "", ""};
    indicators.changed();
    EXPECT_EQ("audio-volume-muted-symbolic", bar->volumeIcon()->iconName());
    EXPECT_EQ("network-wireless-disabled", bar->networkIcon()->glyph());

    indicators.m_audio = {true, false, 0.9};
    indicators.m_network = {true, true, true, "", ""};
    indicators.changed();
    EXPECT_EQ("audio-volume-high-symbolic", bar->volumeIcon()->iconName());
    EXPECT_EQ("network-wireless-hotspot", bar->networkIcon()->glyph());

    indicators.m_network = {true, true, false, "Home", "network-wireless-connected-66", true};
    indicators.changed();
    EXPECT_EQ("network-wired-symbolic", bar->networkIcon()->iconName());
    EXPECT_TRUE(bar->networkIcon()->glyph().empty());

    indicators.m_network = {false, false, false, "", "", true};
    indicators.changed();
    EXPECT_TRUE(bar->networkIcon()->isVisible());
    EXPECT_EQ("network-wired-symbolic", bar->networkIcon()->iconName());

    indicators.m_network = {true, true, false, "Home", "network-wireless-connected-66"};
    indicators.changed();
    EXPECT_EQ("network-wireless-connected-66", bar->networkIcon()->glyph());

    bar->setDeviceUsage(std::make_unique<shell::DeviceUsage>(nullptr, nullptr, nullptr));
    bar->deviceUsage()->setUsesForTesting({{shell::DeviceUse::Microphone, 42, {}, "recorder"}});
    frame();
    EXPECT_DOUBLE_EQ(12 + 16 + 6 + 6 + 12, onScreen(bar->controlIcon()).width);
    ASSERT_EQ(1u, bar->deviceUsage()->applications().size());
    EXPECT_EQ("recorder", bar->deviceUsage()->applications().front().name);
    EXPECT_TRUE(bar->deviceUsage()->applications().front().microphone);

    bar->menuBar().setControlShown(shell::MenuBar::Control::WiFi, false);
    bar->menuBar().setControlShown(shell::MenuBar::Control::Sound, false);
    bar->menuBar().setControlShown(shell::MenuBar::Control::Battery, false);
    EXPECT_FALSE(bar->volumeIcon()->isVisible());
    EXPECT_FALSE(bar->networkIcon()->isVisible());
    EXPECT_FALSE(bar->batteryIcon()->isVisible());
    bar->menuBar().setControlShown(shell::MenuBar::Control::WiFi, true);
    bar->menuBar().setControlShown(shell::MenuBar::Control::Sound, true);
    EXPECT_TRUE(bar->volumeIcon()->isVisible());
    EXPECT_TRUE(bar->networkIcon()->isVisible());

    indicators.m_bluetooth = {true, false};
    indicators.changed();
    EXPECT_FALSE(bar->bluetoothIcon()->isVisible());
    bar->menuBar().setControlShown(shell::MenuBar::Control::Bluetooth, true);
    EXPECT_TRUE(bar->bluetoothIcon()->isVisible());
    EXPECT_EQ("bluetooth-disabled-symbolic", bar->bluetoothIcon()->iconName());
    indicators.m_bluetooth.enabled = true;
    indicators.changed();
    EXPECT_EQ("bluetooth-symbolic", bar->bluetoothIcon()->iconName());
    indicators.m_bluetooth.available = false;
    indicators.changed();
    EXPECT_FALSE(bar->bluetoothIcon()->isVisible());

    indicators.m_network.wirelessHwEnabled = false;
    indicators.m_audio.hasSink = false;
    indicators.changed();
    EXPECT_FALSE(bar->volumeIcon()->isVisible());
    EXPECT_FALSE(bar->networkIcon()->isVisible());
    bar->setIndicators(nullptr);
}

TEST_F(MenuBarViewTest, KeyboardLayoutMenuSelectsVariantsAndHidesForOneLayout)
{
    auto *icon = bar->keyboardLayoutIcon();
    EXPECT_FALSE(icon->isVisible());
    keyboard.setLayoutsApplier([](const std::vector<std::string> &, const std::string &) { return true; });
    ASSERT_TRUE(keyboard.setLayouts({"us", "us-intl"}));
    ASSERT_TRUE(keyboard.setLayout("us"));
    frame();
    ASSERT_TRUE(icon->isVisible());
    EXPECT_EQ("US", icon->label());
    using Item = shell::MenuBarLevelItems::Item;
    ASSERT_TRUE(bar->levelAnchor(Item::KeyboardLayout));
    bar->showLevel(Item::KeyboardLayout);
    EXPECT_TRUE(icon->isChecked());
    bar->showLevel(std::nullopt);
    EXPECT_FALSE(icon->isChecked());

    const ui::RectF bounds = onScreen(icon);
    click(bounds.x + bounds.width / 2, 16);
    ASSERT_NE(nullptr, bar->controlMenu());
    ASSERT_TRUE(bar->controlMenu()->isOpen());
    key(KEY_DOWN);
    key(KEY_DOWN);
    key(KEY_ENTER);
    EXPECT_EQ("us-intl", keyboard.layout());
    EXPECT_EQ("US-INTL", icon->label());

    const ui::RectF variant = onScreen(icon);
    click(variant.x + variant.width / 2, 16);
    ASSERT_TRUE(bar->controlMenu()->isOpen());
    ASSERT_TRUE(keyboard.setLayouts({"us-intl"}));
    frame();
    EXPECT_FALSE(bar->controlMenu()->isOpen());
    EXPECT_FALSE(icon->isVisible());
    EXPECT_FALSE(bar->levelAnchor(Item::KeyboardLayout));
}

TEST_F(MenuBarViewTest, AppliedKeyboardLayoutChangesHighlightTheIndicatorBriefly)
{
    using namespace std::chrono_literals;
    using Item = shell::MenuBarLevelItems::Item;
    keyboard.setLayoutsApplier([](const std::vector<std::string> &, const std::string &) { return true; });
    ASSERT_TRUE(keyboard.setLayout("us"));
    ASSERT_TRUE(keyboard.setLayouts({"us", "ru"}));
    frame();
    auto *icon = bar->keyboardLayoutIcon();
    ASSERT_TRUE(icon->isVisible());
    EXPECT_FALSE(icon->isPlateShown());
    keyboard.layoutChanged();
    EXPECT_FALSE(icon->isPlateShown());

    ASSERT_TRUE(keyboard.setLayout("ru"));
    EXPECT_TRUE(icon->isPlateShown());
    test::runFor(400ms);
    EXPECT_TRUE(icon->isPlateShown());
    ASSERT_TRUE(keyboard.setLayout("us"));
    test::runFor(250ms);
    EXPECT_TRUE(icon->isPlateShown()); // The second change renewed the timeout.
    test::runFor(400ms);
    EXPECT_FALSE(icon->isPlateShown());

    ASSERT_TRUE(keyboard.setLayout("ru"));
    bar->showLevel(Item::KeyboardLayout);
    test::runFor(700ms);
    EXPECT_TRUE(icon->isPlateShown()); // An open OSD may keep the item lit.
    bar->showLevel(std::nullopt);
    EXPECT_FALSE(icon->isPlateShown());

    ASSERT_TRUE(keyboard.setLayout("us"));
    ASSERT_TRUE(keyboard.setLayouts({"us"}));
    EXPECT_FALSE(icon->isVisible());
    EXPECT_FALSE(icon->isPlateShown());
    ASSERT_TRUE(keyboard.setLayouts({"us", "ru"}));
    EXPECT_FALSE(icon->isPlateShown());
}

TEST_F(MenuBarViewTest, KeyboardLayoutLabelIsHorizontallyCentred)
{
    keyboard.setLayoutsApplier([](const std::vector<std::string> &, const std::string &) { return true; });
    ASSERT_TRUE(keyboard.setLayouts({"us", "ru"}));
    ASSERT_TRUE(keyboard.setLayout("ru"));
    frame();

    auto *icon = bar->keyboardLayoutIcon();
    ASSERT_TRUE(icon->isVisible());
    ASSERT_EQ("RU", icon->label());
    ASSERT_EQ(icon->children().size(), 1u);
    const auto &children = icon->children().front()->children();
    EXPECT_EQ(std::count_if(children.begin(), children.end(), [](const auto &view) {
                  return view->isVisible();
              }), 1);
    const auto label = std::find_if(children.begin(), children.end(), [](const auto &view) {
        return dynamic_cast<shell::BarLabel *>(view.get());
    });
    ASSERT_NE(label, children.end());
    const auto bounds = onScreen(icon);
    const auto textBounds = onScreen(label->get());
    EXPECT_NEAR(bounds.x + bounds.width / 2, textBounds.x + textBounds.width / 2, 0.5);
}

TEST_F(MenuBarViewTest, KeyboardLayoutMenuOpensKeyboardSettings)
{
    // An isolated executable records the real launcher arguments without
    // opening any Settings window or relying on an installed application.
    const std::string arguments = directory.filePath("settings-arguments");
    ASSERT_TRUE(directory.write("cutefish-settings",
                                "#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$CUTEFISH_TEST_SETTINGS_ARGS\"\n"));
    std::filesystem::permissions(directory.filePath("cutefish-settings"),
                                 std::filesystem::perms::owner_all);
    const test::ScopedEnvironmentVariable path("PATH", directory.path());
    const test::ScopedEnvironmentVariable destination("CUTEFISH_TEST_SETTINGS_ARGS", arguments);

    keyboard.setLayoutsApplier([](const std::vector<std::string> &, const std::string &) { return true; });
    ASSERT_TRUE(keyboard.setLayouts({"us", "us-intl"}));
    ASSERT_TRUE(keyboard.setLayout("us"));
    frame();
    auto *icon = bar->keyboardLayoutIcon();
    const ui::RectF bounds = onScreen(icon);
    click(bounds.x + bounds.width / 2, 16);
    ASSERT_NE(nullptr, bar->controlMenu());
    ASSERT_TRUE(bar->controlMenu()->isOpen());

    // Optional native popup capture, like the existing Launchpad preview.
    if (const char *preview = std::getenv("CUTEFISH_KEYBOARD_MENU_PREVIEW"); preview && *preview) {
        const ui::Image image = bar->controlMenu()->window()->grab();
        ASSERT_FALSE(image.isNull());
        EXPECT_TRUE(image.savePng(preview));
    }

    key(KEY_END);
    key(KEY_ENTER);
    EXPECT_TRUE(test::runUntil([&] {
        return base::file::read(arguments).value_or(std::string()) == "-m\nkeyboard\n";
    }));
    EXPECT_FALSE(bar->controlMenu()->isOpen());
    EXPECT_EQ("us", keyboard.layout());
    EXPECT_EQ("US", icon->label());
}

TEST_F(MenuBarViewTest, ARightClickOnAControlOffersToRemoveIt)
{
    FakePanels panels;
    bar->addPanels(&panels);
    FakeIndicators indicators;
    indicators.m_audio = {true, false, 0.5};
    indicators.m_network = {true, true, false, "", ""};
    bar->setIndicators(&indicators);
    frame();
    ASSERT_TRUE(bar->networkIcon()->isVisible());

    const ui::RectF network = onScreen(bar->networkIcon());
    click(network.x + network.width / 2, 16, BTN_RIGHT);
    ASSERT_NE(nullptr, bar->controlMenu());
    EXPECT_TRUE(bar->controlMenu()->isOpen());
    EXPECT_TRUE(bar->networkIcon()->isPlateShown());
    EXPECT_FALSE(bar->panelOpen());
    EXPECT_TRUE(panels.opened.empty());

    click(network.x + network.width / 2, 16, BTN_RIGHT);
    EXPECT_FALSE(bar->controlMenu()->isOpen());
    EXPECT_FALSE(bar->networkIcon()->isPlateShown());

    click(network.x + network.width / 2, 16, BTN_RIGHT);
    ASSERT_TRUE(bar->controlMenu()->isOpen());
    key(KEY_DOWN);
    key(KEY_ENTER);
    EXPECT_FALSE(bar->controlMenu()->isOpen());
    EXPECT_FALSE(bar->menuBar().isControlShown(shell::MenuBar::Control::WiFi));
    EXPECT_FALSE(bar->networkIcon()->isVisible());

    ASSERT_FALSE(bar->menuBar().battery().showPercentage());
    bar->batteryIcon()->setVisible(true);
    frame();
    const ui::RectF battery = onScreen(bar->batteryIcon());
    click(battery.x + battery.width / 2, 16, BTN_RIGHT);
    ASSERT_TRUE(bar->controlMenu()->isOpen());
    key(KEY_DOWN);
    key(KEY_ENTER);
    EXPECT_TRUE(bar->menuBar().battery().showPercentage());
    EXPECT_TRUE(bar->menuBar().isControlShown(shell::MenuBar::Control::Battery));

    const ui::RectF control = onScreen(bar->controlIcon());
    click(control.x + 20, 16, BTN_RIGHT);
    EXPECT_FALSE(bar->controlMenu()->isOpen());
    EXPECT_EQ(std::vector<Panel> {Panel::ControlCenter}, panels.opened);

    bar->setIndicators(nullptr);
    bar->removePanels(&panels);
}

TEST_F(MenuBarViewTest, AnIconTogglesItsPanelUnderItsPlate)
{
    FakePanels panels;
    bar->addPanels(&panels);
    const ui::RectF control = onScreen(bar->controlIcon());
    click(control.x + 20, 16);
    ASSERT_EQ(1u, panels.opened.size());
    EXPECT_EQ(Panel::ControlCenter, panels.opened.front());
    EXPECT_EQ(bar->window(), panels.lastBar);
    EXPECT_EQ(int(control.x), panels.lastAnchor.x());
    EXPECT_EQ(32, panels.lastAnchor.height());
    EXPECT_TRUE(bar->controlIcon()->isChecked());
    EXPECT_TRUE(bar->panelOpen());

    const compositor::Surface *surface = bar->window()->surface();
    const auto blurBehind = [&](const shell::BarItem *item) {
        const ui::RectF plate = item->plateRect();
        const ui::PointF origin = item->mapToWindow({plate.x, plate.y});
        const int left = int(std::floor(origin.x));
        return base::Rect(left, 4, int(std::ceil(origin.x + plate.width)) - left, 24);
    };
    EXPECT_EQ(blurBehind(bar->controlIcon()), surface->backgroundBlurRect());
    EXPECT_EQ(8, surface->backgroundBlurRadius());
    EXPECT_FALSE(surface->glass().enabled);
    EXPECT_FALSE(surface->backgroundBlurShape().isEmpty());
    EXPECT_FALSE(wm::WindowVisualController::evaluate(*bar->window()->wmWindow()).drawOutline);

    const ui::RectF clock = onScreen(bar->clock());

    click(control.x + 20, 16);
    EXPECT_EQ(1u, panels.opened.size());
    EXPECT_FALSE(bar->controlIcon()->isChecked());
    EXPECT_FALSE(bar->panelOpen());

    EXPECT_FALSE(bar->controlIcon()->isPlateShown());
    EXPECT_TRUE(surface->backgroundBlurRect().isEmpty());
    move(clock.x + 20, 16);
    EXPECT_FALSE(bar->clock()->isPlateShown());
    EXPECT_TRUE(surface->backgroundBlurRect().isEmpty());

    click(clock.x + 20, 16);
    EXPECT_EQ(1u, panels.opened.size());
    bar->removePanels(&panels);
}

TEST_F(MenuBarViewTest, ThePictureBehindTheBarPicksItsColours)
{
    using Backdrop = shell::MenuBarBackdrop;
    Backdrop::Sample sample;
    sample.valid = true;
    sample.red = sample.green = sample.blue = 20;
    Backdrop::Style style = Backdrop::styleForSample(sample);
    EXPECT_TRUE(style.useLightForeground);
    EXPECT_FALSE(style.gradientVisible);
    sample.red = sample.green = sample.blue = 170;
    style = Backdrop::styleForSample(sample);
    EXPECT_FALSE(style.useLightForeground);
    EXPECT_TRUE(style.gradientVisible);
    EXPECT_EQ(115, style.gradientColor.a);
    sample.detail = 9;
    sample.red = sample.green = sample.blue = 150;
    style = Backdrop::styleForSample(sample);
    EXPECT_TRUE(style.useLightForeground);
    EXPECT_TRUE(style.gradientVisible);
    EXPECT_EQ(77, style.gradientColor.a);

    ui::Bitmap stripes(512, 64, ui::Bitmap::Format::Argb32Premultiplied);
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 512; ++x)
            stripes.setPixel(x, y, y < 32 ? 0xff102030u : 0xffffffffu);
    }
    const Backdrop::Sample flat = Backdrop::sampleImage(stripes, 32);
    EXPECT_TRUE(flat.valid);
    EXPECT_NEAR(0x10, flat.red, 0.5);
    EXPECT_NEAR(0x30, flat.blue, 0.5);
    EXPECT_NEAR(0, flat.detail, 1e-9);

    bar->backdrop().setColor(ui::Color::rgb(0x101820));
    EXPECT_TRUE(bar->lightContents());
    EXPECT_EQ(ui::Color::rgb(0xFFFFFF), bar->textColor());
    ui::Bitmap light(64, 64, ui::Bitmap::Format::Argb32Premultiplied);
    light.fill(0xfff0f0f0u);
    ASSERT_TRUE(light.savePng(directory.filePath("light.png")));
    auto *wallpaper = shell->addComponent(std::make_unique<shell::Wallpaper>(shell.get(), directory.filePath("cache")));
    shell::Wallpaper::Background background;
    background.path = directory.filePath("light.png");
    wallpaper->setBackground(background);
    bar->setWallpaper(wallpaper);
    EXPECT_TRUE(test::runUntil([&] { return !bar->lightContents(); }));
    EXPECT_EQ((ui::Color {0, 0, 0, 217}), bar->textColor());
    EXPECT_EQ(ui::Color::rgb(0x000000), bar->menuTextColor());
    bar->setWallpaper(nullptr);
    bar->backdrop().setUnavailable();
    EXPECT_FALSE(bar->backdrop().isValid());

    render::setOpaqueBackdrop(render::Color {0.9f, 0.9f, 0.9f, 1});
    bar->backdrop().setColor(ui::Color::rgb(0x203040));
    EXPECT_EQ(ui::Color::rgb(0xDADADA), bar->fill());
    EXPECT_FALSE(bar->lightContents());
    render::setOpaqueBackdrop(std::nullopt);
    bar->backdrop().setColor(ui::Color::rgb(0xAAAAAA));
    EXPECT_EQ((ui::Color {0, 0, 0, 0}), bar->fill());
    bar->backdrop().setUnavailable();
}

TEST_F(MenuBarViewTest, ItsBackgroundTakesTheWallpapersMeanColour)
{
    EXPECT_EQ((ui::Color {0, 0, 0, 0}), bar->fill());
    compositor::Surface *surface = bar->window()->surface();
    EXPECT_TRUE(surface->backgroundBlurRect().isEmpty());
    bar->menuBar().setBackgroundShown(true);
    EXPECT_EQ(base::Rect(0, 0, bar->window()->geometry().width(), shell::MenuBarWindow::kHeight),
              surface->backgroundBlurRect());
    bar->backdrop().setColor(ui::Color::rgb(0x9CC8E2));
    EXPECT_EQ(ui::Color::rgb(0x9CC8E2).withAlpha(0.6), bar->fill());
    EXPECT_FALSE(bar->lightContents());
    bar->backdrop().setColor(ui::Color::rgb(0x203040));
    EXPECT_EQ(ui::Color::rgb(0x203040).withAlpha(0.6), bar->fill());
    EXPECT_TRUE(bar->lightContents());

    render::setOpaqueBackdrop(render::Color {0.9f, 0.9f, 0.9f, 1});
    bar->backdrop().setColor(ui::Color::rgb(0x203041));
    EXPECT_EQ(ui::Color::rgb(0xDADADA), bar->fill());
    render::setOpaqueBackdrop(std::nullopt);

    bar->menuBar().setBackgroundShown(false);
    EXPECT_EQ((ui::Color {0, 0, 0, 0}), bar->fill());
    EXPECT_TRUE(surface->backgroundBlurRect().isEmpty());
    bar->backdrop().setUnavailable();
}

TEST_F(MenuBarViewTest, TrayItemsSitRightToLeftAndTakeClicks)
{
    ASSERT_TRUE(bar->menuBar().registerServices());
    test::DBusTestClient application;
    test::FakeTrayItem item(application.connection.get());
    item.menuPath = "/MenuBar";
    item.iconName = "no-such-icon-anywhere";
    test::FakeMenuExporter exporter(application.connection.get(), "/MenuBar");
    exporter.layouts[0] = test::layout(0, {},
                                       {test::layout(1, {{"label", dbus::Variant(std::string("_Open"))}}),
                                        test::layout(2, {{"type", dbus::Variant(std::string("separator"))}}),
                                        test::layout(3, {{"label", dbus::Variant(std::string("_Quit"))}})});
    application.call("org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher",
                     "RegisterStatusNotifierItem", std::string("/StatusNotifierItem"));
    ASSERT_TRUE(test::runUntil([&] { return bar->tray()->count() == 1; }));
    frame();

    shell::TrayItemView *view = bar->tray()->item(0);
    const ui::RectF slot = onScreen(view);
    EXPECT_DOUBLE_EQ(40, slot.width);
    const ui::RectF tray = onScreen(bar->tray());
    EXPECT_DOUBLE_EQ(tray.x + tray.width, slot.x + slot.width);

    click(slot.x + 20, 16);
    ASSERT_TRUE(test::runUntil([&] { return !item.calls.empty(); }));
    EXPECT_EQ("Activate " + std::to_string(int(slot.x + 20)) + ",16", item.calls.front());

    ASSERT_TRUE(test::runUntil([&] { return bar->menuBar().systemTray().at(0)->menu(); }));
    click(slot.x + 20, 16, BTN_RIGHT);
    EXPECT_TRUE(view->isPlateShown());
    ASSERT_TRUE(test::runUntil([&] { return bar->tray()->openMenu() != nullptr; })) << item.calls.size();
    EXPECT_TRUE(view->isPlateShown());
    EXPECT_TRUE(test::runUntil([&] { return exporter.called("AboutToShow 0"); }));
    click(slot.x + 20, 16, BTN_RIGHT);
    EXPECT_EQ(nullptr, bar->tray()->openMenu());
    move(700, 500);
    EXPECT_FALSE(view->isPlateShown());
    EXPECT_TRUE(test::runUntil([&] { return exporter.called("Event 0 closed"); }));
}

TEST_F(MenuBarViewTest, ARightClickOpensTheTrayMenuOnce)
{
    ASSERT_TRUE(bar->menuBar().registerServices());
    test::DBusTestClient application;
    test::FakeTrayItem item(application.connection.get());
    item.menuPath = "/MenuBar";
    test::FakeMenuExporter exporter(application.connection.get(), "/MenuBar");
    exporter.layouts[0] = test::layout(0, {}, {test::layout(1, {{"label", dbus::Variant(std::string("_Open"))}})});
    application.call("org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher",
                     "RegisterStatusNotifierItem", std::string("/StatusNotifierItem"));
    ASSERT_TRUE(test::runUntil([&] { return bar->tray()->count() == 1; }));
    frame();
    ASSERT_TRUE(test::runUntil([&] { return bar->menuBar().systemTray().at(0)->menu(); }));
    ASSERT_TRUE(test::runUntil([&] { return exporter.called("GetLayout 0 1"); }));

    const ui::RectF slot = onScreen(bar->tray()->item(0));
    click(slot.x + 20, 16, BTN_RIGHT);
    ASSERT_TRUE(test::runUntil([&] { return bar->tray()->openMenu() != nullptr; }));
    ASSERT_TRUE(test::runUntil([&] { return exporter.called("Event 0 opened"); }));
    test::runFor(std::chrono::milliseconds(100));

    std::vector<std::string> events;
    for (const std::string &call : exporter.calls) {
        if (!call.starts_with("GetLayout"))
            events.push_back(call);
    }
    EXPECT_EQ((std::vector<std::string>{"AboutToShow 0", "Event 0 opened"}), events);
    EXPECT_TRUE(item.calls.empty());

    click(slot.x + 20, 16, BTN_RIGHT);
    EXPECT_EQ(nullptr, bar->tray()->openMenu());
    ASSERT_TRUE(test::runUntil([&] { return exporter.called("Event 0 closed"); }));
    test::runFor(std::chrono::milliseconds(50));
    EXPECT_EQ(1, std::count(exporter.calls.begin(), exporter.calls.end(), "Event 0 closed"));
}

TEST_F(MenuBarViewTest, ALeftClickOpensTheMenuOfAnItemThatIsOnlyAMenu)
{
    ASSERT_TRUE(bar->menuBar().registerServices());
    test::DBusTestClient application;
    test::FakeTrayItem item(application.connection.get());
    item.menuPath = "/MenuBar";
    item.itemIsMenu = true;
    test::FakeMenuExporter exporter(application.connection.get(), "/MenuBar");
    exporter.layouts[0] = test::layout(0, {}, {test::layout(1, {{"label", dbus::Variant(std::string("_Open"))}})});
    application.call("org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher",
                     "RegisterStatusNotifierItem", std::string("/StatusNotifierItem"));
    ASSERT_TRUE(test::runUntil([&] { return bar->tray()->count() == 1; }));
    frame();
    ASSERT_TRUE(test::runUntil([&] { return bar->menuBar().systemTray().at(0)->menu(); }));

    const ui::RectF slot = onScreen(bar->tray()->item(0));
    click(slot.x + 20, 16);
    ASSERT_TRUE(test::runUntil([&] { return bar->tray()->openMenu() != nullptr; }));
    EXPECT_TRUE(exporter.called("AboutToShow 0"));
    click(slot.x + 20, 16);
    EXPECT_EQ(nullptr, bar->tray()->openMenu());
    test::runFor(std::chrono::milliseconds(50));
    EXPECT_TRUE(item.calls.empty());

    item.itemIsMenu = false;
    item.object.emitSignal("NewTitle");
    test::runFor(std::chrono::milliseconds(100));
    click(slot.x + 20, 16);
    ASSERT_TRUE(test::runUntil([&] { return !item.calls.empty(); }));
    EXPECT_EQ("Activate " + std::to_string(int(slot.x + 20)) + ",16", item.calls.front());
    EXPECT_EQ(nullptr, bar->tray()->openMenu());
}

TEST_F(MenuBarViewTest, AnItemThatLeavesTakesItsOpenMenu)
{
    ASSERT_TRUE(bar->menuBar().registerServices());
    auto application = std::make_unique<test::DBusTestClient>();
    auto item = std::make_unique<test::FakeTrayItem>(application->connection.get());
    item->menuPath = "/MenuBar";
    auto exporter = std::make_unique<test::FakeMenuExporter>(application->connection.get(), "/MenuBar");
    exporter->layouts[0] = test::layout(0, {},
                                        {test::layout(1, {{"label", dbus::Variant(std::string("_Open"))}}),
                                         test::layout(2, {{"label", dbus::Variant(std::string("_Recent"))},
                                                          {"children-display", dbus::Variant(std::string("submenu"))}})});
    application->call("org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher",
                      "RegisterStatusNotifierItem", std::string("/StatusNotifierItem"));
    ASSERT_TRUE(test::runUntil([&] { return bar->tray()->count() == 1; }));
    frame();
    ASSERT_TRUE(test::runUntil([&] { return bar->menuBar().systemTray().at(0)->menu(); }));

    const ui::RectF slot = onScreen(bar->tray()->item(0));
    click(slot.x + 20, 16, BTN_RIGHT);
    ASSERT_TRUE(test::runUntil([&] { return bar->tray()->openMenu() != nullptr; }));

    exporter.reset();
    item.reset();
    application.reset();
    ASSERT_TRUE(test::runUntil([&] { return bar->tray()->count() == 0; }));
    frame();
    EXPECT_EQ(nullptr, bar->tray()->openMenu());
}

TEST_F(MenuBarViewTest, ApplicationItemsSitBeforeTheTrayOnWholePixels)
{
    std::shared_ptr<compositor::ShmPool> pool = testsupport::makePool(1 << 20);
    struct Heard {
        int height = 0;
        int maxWidth = 0;
        bool dark = true;
        uint32_t foreground = 0;
        bool highlighted = false;
        base::Rect place;
    };
    const auto client = [](Heard *heard) {
        wm::StatusItem::Client client;
        client.configure = [heard](int height, int maxWidth) {
            heard->height = height;
            heard->maxWidth = maxWidth;
            return 1u;
        };
        client.appearance = [heard](bool dark, uint32_t foreground) {
            heard->dark = dark;
            heard->foreground = foreground;
        };
        client.highlight = [heard](bool highlighted) { heard->highlighted = highlighted; };
        client.placed = [heard](const base::Rect &rect) { heard->place = rect; };
        return client;
    };
    const auto draw = [&](compositor::Surface *surface, int width) {
        surface->attach(pool->createBuffer({width, 32}, 0, width * 4, render::PixelFormat::Bgra8888, nullptr), {});
        surface->damage(base::Rect(0, 0, width, 32));
        surface->commit();
    };

    std::unique_ptr<compositor::Surface> firstSurface = compositor.createSurface();
    std::unique_ptr<compositor::Surface> secondSurface = compositor.createSurface();
    Heard firstHeard;
    Heard secondHeard;
    auto first = std::make_unique<wm::StatusItem>(manager.statusItems(), firstSurface.get(), "app", client(&firstHeard));
    auto second = std::make_unique<wm::StatusItem>(manager.statusItems(), secondSurface.get(), "app",
                                                   client(&secondHeard));
    EXPECT_EQ(32, firstHeard.height);
    EXPECT_EQ(480, firstHeard.maxWidth);
    EXPECT_EQ(bar->lightContents(), firstHeard.dark);
    EXPECT_EQ(bar->textColor().argb(), firstHeard.foreground);
    EXPECT_EQ(0, bar->statusItems()->count());

    ASSERT_TRUE(first->acknowledgeConfigure(1));
    ASSERT_TRUE(second->acknowledgeConfigure(1));
    draw(firstSurface.get(), 37);
    draw(secondSurface.get(), 52);
    frame();
    frame();
    ASSERT_EQ(2, bar->statusItems()->count());

    shell::StatusItemSlot *left = bar->statusItems()->slot(0);
    shell::StatusItemSlot *right = bar->statusItems()->slot(1);
    EXPECT_EQ(second.get(), left->item());
    EXPECT_EQ(first.get(), right->item());
    const ui::RectF leftSlot = onScreen(left);
    const ui::RectF rightSlot = onScreen(right);
    EXPECT_DOUBLE_EQ(58, leftSlot.width);
    EXPECT_DOUBLE_EQ(43, rightSlot.width);
    EXPECT_DOUBLE_EQ(leftSlot.x + leftSlot.width, rightSlot.x);
    const ui::RectF next = onScreen(bar->batteryIcon()->isVisible() ? static_cast<ui::View *>(bar->batteryIcon())
                                                                     : bar->controlIcon());
    EXPECT_NEAR(next.x, rightSlot.x + rightSlot.width, 1);
    EXPECT_EQ(base::Rect(int(leftSlot.x) + 3, 0, 52, 32), second->screenRect());
    EXPECT_DOUBLE_EQ(std::round(rightSlot.x + 3), rightSlot.x + 3);
    EXPECT_EQ(base::Rect(int(rightSlot.x) + 3, 0, 37, 32), first->screenRect());
    EXPECT_EQ(first->screenRect(), firstHeard.place);
    EXPECT_EQ(bar->window()->surface(), firstSurface->parentSurface());

    const int rightEdge = first->screenRect().right();
    draw(firstSurface.get(), 60);
    EXPECT_EQ(60, first->width());
    EXPECT_EQ(37, firstSurface->contentSize().width());
    frame();
    EXPECT_EQ(60, firstSurface->contentSize().width());
    EXPECT_EQ(rightEdge, first->screenRect().right());
    EXPECT_EQ(base::Rect(rightEdge - 60, 0, 60, 32), first->screenRect());
    EXPECT_EQ(first->screenRect().x() - 6 - 52, second->screenRect().x());
    draw(firstSurface.get(), 37);
    frame();
    EXPECT_EQ(rightEdge, first->screenRect().right());

    first->setHighlightRequested(true);
    frame();
    EXPECT_TRUE(firstHeard.highlighted);
    EXPECT_TRUE(right->isPlateShown());
    const ui::RectF plate = right->plateRect();
    EXPECT_DOUBLE_EQ(3, plate.x);
    EXPECT_DOUBLE_EQ(37, plate.width);

    second.reset();
    frame();
    ASSERT_EQ(1, bar->statusItems()->count());
    EXPECT_DOUBLE_EQ(rightSlot.x, onScreen(bar->statusItems()->slot(0)).x);
    first.reset();
    frame();
    EXPECT_EQ(0, bar->statusItems()->count());
    EXPECT_FALSE(bar->statusItems()->isVisible());
}

class FakeLevelPopup final : public shell::MenuBarLevelPopup
{
public:
    void setBarItems(shell::MenuBarLevelItems *items) override { this->items = items; }
    void dismiss() override { ++dismissed; }

    shell::MenuBarLevelItems *items = nullptr;
    int dismissed = 0;
};

TEST_F(MenuBarViewTest, AKeysLevelPopupHangsFromItsItemAndLightsIt)
{
    using Item = shell::MenuBarLevelItems::Item;
    using Level = shell::MenuBarLevelItems::Level;
    FakeIndicators indicators;
    indicators.m_audio = {true, false, 0.5};
    bar->setIndicators(&indicators);
    FakePanels panels;
    bar->addPanels(&panels);
    FakeLevelPopup popup;
    bar->setLevelPopup(&popup);
    ASSERT_EQ(static_cast<shell::MenuBarLevelItems *>(bar), popup.items);
    EXPECT_EQ(bar->window(), bar->levelBar());
    frame();

    // Anchored on the item, in the bar's coordinates.
    const std::optional<base::Rect> sound = bar->levelAnchor(Item::Sound);
    ASSERT_TRUE(sound);
    const ui::PointF origin = bar->volumeIcon()->mapToWindow({0, 0});
    EXPECT_EQ(int(std::lround(origin.x)), sound->x());
    EXPECT_EQ(int(std::lround(bar->volumeIcon()->geometry().width)), sound->width());
    ASSERT_TRUE(bar->levelAnchor(Item::ControlCenter));
    EXPECT_EQ(int(std::lround(bar->controlIcon()->mapToWindow({0, 0}).x)), bar->levelAnchor(Item::ControlCenter)->x());

    bar->showLevel(Item::Sound);
    EXPECT_TRUE(bar->volumeIcon()->isChecked());
    bar->showLevel(Item::ControlCenter);
    EXPECT_FALSE(bar->volumeIcon()->isChecked());
    EXPECT_TRUE(bar->controlIcon()->isChecked());
    bar->showLevel(std::nullopt);
    EXPECT_FALSE(bar->controlIcon()->isChecked());

    // An open panel has the levels' controls: the Control Center both, the
    // Sound panel the volume's.
    EXPECT_FALSE(bar->showsLevelControls(Level::Volume));
    EXPECT_FALSE(bar->showsLevelControls(Level::Display));
    bar->togglePanel(Panel::ControlCenter);
    EXPECT_TRUE(bar->showsLevelControls(Level::Volume));
    EXPECT_TRUE(bar->showsLevelControls(Level::Display));
    // Opening anything from the bar takes the popup down.
    EXPECT_EQ(1, popup.dismissed);
    bar->togglePanel(Panel::Volume);
    EXPECT_TRUE(bar->showsLevelControls(Level::Volume));
    EXPECT_FALSE(bar->showsLevelControls(Level::Display));
    bar->closePopups();
    EXPECT_EQ(3, popup.dismissed);

    bar->setLevelPopup(nullptr);
    EXPECT_EQ(nullptr, popup.items);
    bar->removePanels(&panels);
}

TEST(MenuPopupTest, LabelsLoseTheirMnemonics)
{
    EXPECT_EQ("File", compositor::plainMenuLabel("_File"));
    EXPECT_EQ("Save_As", compositor::plainMenuLabel("Save__As"));
    EXPECT_EQ("Tom & Jerry", compositor::plainMenuLabel("Tom & Jerry"));
}
