// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell_components_test_fixture.h"

TEST_F(ShellComponentsTest, TheOsdShowsTopCentreBelowTheBarAndGoes)
{
    auto levels = std::make_unique<FakeLevels>();
    FakeLevels *values = levels.get();
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));
    EXPECT_FALSE(osd->isShown());

    // Steps of 4 %: 0.36 is step 9, up is step 10.
    osd->volumeUp();
    ASSERT_TRUE(osd->isShown());
    wm::Window *window = osd->window()->wmWindow();
    ASSERT_NE(nullptr, window);
    EXPECT_EQ(wm::WindowRole::Osd, window->role());
    EXPECT_EQ(wm::FocusPolicy::NoFocus, window->focusPolicy());
    // With no bar to hang from, top centre below it.
    EXPECT_EQ(base::Rect((1440 - 292) / 2, kMenuBar + 6, 292, 64), window->bounds());
    EXPECT_NEAR(0.40, values->m_volume, 1e-9);
    EXPECT_NEAR(0.40, osd->slider()->visualValue(), 1e-9);
    EXPECT_EQ(25, osd->steps());
    EXPECT_EQ(shell::shellDataFile("audio-volume-medium-symbolic.svg"), osd->iconFile());
    // A Control Center module on its own: coming in as the Control Center
    // does, then its glass whole, with no frost behind it.
    EXPECT_LT(osd->presence().value, 1);
    frames(std::chrono::milliseconds(500));
    EXPECT_EQ(1, osd->presence().value);
    const std::vector<render::BackdropItem> &items = osd->window()->surface()->backgroundBlurItems();
    ASSERT_EQ(1u, items.size());
    EXPECT_EQ(base::RectF(0, 0, 292, 64), items[0].rect);
    EXPECT_EQ(shell::panel::kModuleRadius, items[0].radius);
    EXPECT_EQ(shell::shellGlass(shell::GlassRole::Module, {292, 64}), items[0].glass);
    EXPECT_EQ(0, osd->window()->surface()->glass().auraOpacity);
    // White ink and a white level.
    EXPECT_EQ(255, shell::panel::textColor(osd->title()).r);
    EXPECT_EQ(shell::panel::moduleOnColor(), shell::panel::levelFillColor(osd->slider()));
    frame();

    osd->toggleMute();
    EXPECT_TRUE(values->m_muted);
    EXPECT_EQ(0, osd->slider()->visualValue());
    EXPECT_EQ(shell::shellDataFile("audio-volume-muted-symbolic.svg"), osd->iconFile());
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

    // Out after its delay, as the Control Center goes.
    frames(shell::Osd::kHideDelay - std::chrono::milliseconds(200));
    EXPECT_FALSE(osd->isClosing());
    EXPECT_TRUE(test::runUntil([&] {
        frame();
        return osd->isClosing();
    }));
    frames(std::chrono::milliseconds(500));
    EXPECT_FALSE(osd->isShown());
    EXPECT_EQ(nullptr, osd->window()->wmWindow());
}

TEST_F(ShellComponentsTest, TheOsdVolumeUpKeepsAVolumeAboveNormal)
{
    auto levels = std::make_unique<FakeLevels>();
    FakeLevels *values = levels.get();
    values->m_volume = 1.5;
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));

    osd->volumeUp();
    EXPECT_NEAR(1.5, values->m_volume, 1e-9);
    EXPECT_EQ(1, osd->slider()->position());

    osd->volumeDown();
    EXPECT_NEAR(1.48, values->m_volume, 1e-9);

    values->m_volume = 0.98;
    frames(std::chrono::milliseconds(2000));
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
    EXPECT_EQ(shell::shellDataFile("microphone-muted.svg"), osd->iconFile());
    // No key steps the microphone's level.
    EXPECT_EQ(0, osd->steps());
}

class FakeLevelItems final : public shell::MenuBarLevelItems
{
public:
    shell::ShellWindow *levelBar() const override { return nullptr; }
    std::optional<base::Rect> levelAnchor(Item item) const override
    {
        if (item == Item::Sound)
            return soundShown ? std::optional<base::Rect>(base::Rect(1100, 0, 36, kMenuBar)) : std::nullopt;
        return base::Rect(1180, 0, 36, kMenuBar);
    }
    void showLevel(std::optional<Item> item, const std::string &icon) override
    {
        lit = item;
        this->icon = icon;
    }
    bool showsLevelControls(Level level) const override
    {
        return controlCenterOpen || (level == Level::Volume && soundOpen);
    }

    bool controlCenterOpen = false;
    bool soundOpen = false;
    bool soundShown = true;
    std::optional<Item> lit;
    std::string icon;
};

TEST_F(ShellComponentsTest, TheOsdHangsCentredFromItsMenuBarItemAndLightsIt)
{
    using Item = shell::MenuBarLevelItems::Item;
    auto levels = std::make_unique<FakeLevels>();
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));
    FakeLevelItems items;
    osd->setBarItems(&items);

    // Volume from the Sound item, its own icon kept.
    osd->volumeUp();
    EXPECT_EQ(base::Rect(1100 + 18 - 146, kMenuBar + 6, 292, 64), osd->window()->wmWindow()->bounds());
    EXPECT_EQ(Item::Sound, items.lit);
    EXPECT_EQ("", items.icon);

    // Brightness from the Control Center's item, wearing a display.
    osd->brightnessUp();
    EXPECT_EQ(base::Rect(1180 + 18 - 146, kMenuBar + 6, 292, 64), osd->window()->wmWindow()->bounds());
    EXPECT_EQ(Item::ControlCenter, items.lit);
    EXPECT_EQ("display", items.icon);
    EXPECT_EQ("Display", osd->title()->text());

    // Without a Sound item, volume goes there too.
    items.soundShown = false;
    osd->volumeUp();
    EXPECT_EQ(Item::ControlCenter, items.lit);
    EXPECT_EQ("audio-volume-medium-symbolic", items.icon);

    // Gone, the item goes dark again.
    osd->dismiss();
    EXPECT_EQ(std::nullopt, items.lit);
    frames(std::chrono::milliseconds(500));
    EXPECT_FALSE(osd->isShown());

    // With the Control Center open the keys move its own sliders: nothing
    // pops up. The Sound panel does so for the volume alone.
    items.soundShown = true;
    items.controlCenterOpen = true;
    osd->volumeUp();
    osd->brightnessUp();
    EXPECT_FALSE(osd->isShown());
    // It has no microphone or keyboard backlight: those still show.
    osd->keyboardBrightnessUp();
    EXPECT_TRUE(osd->isShown());
    osd->dismiss();
    frames(std::chrono::milliseconds(500));
    items.controlCenterOpen = false;
    items.soundOpen = true;
    osd->volumeUp();
    EXPECT_FALSE(osd->isShown());
    osd->brightnessUp();
    EXPECT_TRUE(osd->isShown());
    EXPECT_EQ(Item::ControlCenter, items.lit);

    // Over full-screen content the bar is away: at the height it would hang
    // from, centred across the screen, no item lit.
    items.soundOpen = false;
    bool covered = true;
    osd->setBarCovered([&covered](const base::Rect &) { return covered; });
    osd->volumeUp();
    EXPECT_EQ(base::Rect((1440 - 292) / 2, kMenuBar + 6, 292, 64), osd->window()->wmWindow()->bounds());
    EXPECT_EQ(std::nullopt, items.lit);
    covered = false;
    osd->volumeUp();
    EXPECT_EQ(Item::Sound, items.lit);
    osd->setBarCovered(nullptr);
    osd->setBarItems(nullptr);
}

TEST_F(ShellComponentsTest, TheOsdGoesAtOnceWithItsBarWithoutCallingIt)
{
    auto levels = std::make_unique<FakeLevels>();
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));
    FakeLevelItems items;
    osd->setBarItems(&items);
    osd->volumeUp();
    ASSERT_EQ(shell::MenuBarLevelItems::Item::Sound, items.lit);

    osd->setBarItems(nullptr);
    EXPECT_FALSE(osd->isShown());
    EXPECT_EQ(shell::MenuBarLevelItems::Item::Sound, items.lit);
}

TEST_F(ShellComponentsTest, TheOsdLetsGoOfAHeldSliderAsItGoes)
{
    auto levels = std::make_unique<FakeLevels>();
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));
    osd->volumeUp();
    frames(std::chrono::milliseconds(500));
    const base::Rect bounds = osd->window()->geometry();
    const ui::RectF slider = osd->slider()->geometry();
    const ui::PointF origin = osd->slider()->mapToWindow({0, 0});
    move(1, bounds.x() + origin.x + slider.width / 2, bounds.y() + origin.y + slider.height / 2);
    input.onPointerButton(at(2), BTN_LEFT, true);
    frames(std::chrono::milliseconds(200));
    ASSERT_TRUE(osd->slider()->isPressed());
    // Held, its knob lifts into a lens over the panel, as the Control Center's.
    EXPECT_EQ(1u, osd->window()->surface()->contentGlassItems().size());

    // Gone mid-drag, as a shortcut can make it, no release ever comes.
    osd->dismiss();
    frames(std::chrono::milliseconds(500));
    EXPECT_FALSE(osd->isShown());
    EXPECT_FALSE(osd->slider()->isPressed());
    EXPECT_EQ(0, osd->slider()->lift());
    move(3, 10, 500);
    osd->volumeUp();
    frames(shell::Osd::kHideDelay + shell::GlassPresence::kClose + std::chrono::milliseconds(200));
    EXPECT_FALSE(osd->isShown());
}

TEST_F(ShellComponentsTest, TheOsdStaysWhileThePointerIsOverIt)
{
    auto levels = std::make_unique<FakeLevels>();
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));
    osd->volumeUp();
    frames(std::chrono::milliseconds(500));
    const base::Rect bounds = osd->window()->geometry();
    // Its knob shows only under the pointer, as on the Control Center's modules.
    EXPECT_EQ(0, osd->slider()->knobOpacity());
    move(1, bounds.x() + 20, bounds.y() + 20);
    frames(std::chrono::milliseconds(300));
    EXPECT_EQ(1, osd->slider()->knobOpacity());
    const std::chrono::milliseconds gone = shell::Osd::kHideDelay + shell::GlassPresence::kClose
            + std::chrono::milliseconds(200);
    frames(gone);
    EXPECT_TRUE(osd->isShown());
    EXPECT_FALSE(osd->isClosing());

    // Left, it goes after its delay.
    move(2, 10, 500);
    frames(std::chrono::milliseconds(300));
    EXPECT_EQ(0, osd->slider()->knobOpacity());
    frames(gone);
    EXPECT_FALSE(osd->isShown());
}

TEST_F(ShellComponentsTest, TheOsdTurnsBackMidGoingWithoutAJumpInItsGlass)
{
    auto levels = std::make_unique<FakeLevels>();
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));
    osd->volumeUp();
    frames(std::chrono::milliseconds(500));
    osd->dismiss();
    frames(std::chrono::milliseconds(80));
    ASSERT_TRUE(osd->isClosing());
    const float blur = osd->window()->surface()->glass().blurSigma;
    const float lens = osd->window()->surface()->backgroundBlurItems().front().glass->displacement;

    osd->volumeUp();
    frames(std::chrono::milliseconds(16));
    EXPECT_FALSE(osd->isClosing());
    // The blur is back at once, as on any coming; the glass carries on.
    EXPECT_GT(osd->window()->surface()->glass().blurSigma, blur);
    EXPECT_NEAR(lens, osd->window()->surface()->backgroundBlurItems().front().glass->displacement, 3);
    frames(std::chrono::milliseconds(500));
    EXPECT_EQ(1, osd->presence().value);
}

TEST_F(ShellComponentsTest, TheOsdsKeyboardDotsSitWherePressesLand)
{
    auto levels = std::make_unique<FakeLevels>();
    FakeLevels *values = levels.get();
    values->m_keyboardMaximum = 15;
    values->m_keyboard = 0;
    auto *osd = shell->addComponent(std::make_unique<shell::Osd>(shell.get(), std::move(levels)));
    osd->keyboardBrightnessUp();
    ASSERT_EQ(2, values->m_keyboard);
    ASSERT_EQ(8, osd->steps());
    EXPECT_DOUBLE_EQ(2.0 / 15, osd->stepPosition(1));
    EXPECT_DOUBLE_EQ(14.0 / 15, osd->stepPosition(7));
    EXPECT_DOUBLE_EQ(1, osd->stepPosition(8));
}
