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
