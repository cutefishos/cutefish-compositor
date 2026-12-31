// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "fake_control_center_services.h"
#include "shell/controlcenter/control_center_view.h"
#include "shell/controlcenter/level_slider.h"
#include "shell/controlcenter/status_panel.h"
#include "shell/controlcenter/tiles.h"
#include "shell/shell_data.h"
#include "shell/shell_style.h"
#include "toolkit/toolkit_host.h"
#include "ui/embedded_window.h"
#include "ui/label.h"

using namespace cutefish;

TEST(ControlCenterLayout, ChangingOrClearingAnIconTintDamagesItOnlyOnce)
{
    toolkit::application();
    ui::EmbeddedWindow window;
    auto icon = std::make_unique<shell::SvgIcon>();
    auto *view = icon.get();
    window.setContentView(std::move(icon));
    window.setSize({24, 24});
    window.render();
    for (std::optional<ui::Color> tint : {std::optional(ui::Color::rgb(0x374045)),
                                          std::optional(ui::Color::rgb(0xFFFFFF)), std::optional<ui::Color>()}) {
        view->setTint(tint);
        EXPECT_TRUE(window.needsRender());
        window.render();
        view->setTint(tint);
        EXPECT_FALSE(window.needsRender());
    }
}

TEST(ControlCenterLayout, MutingChangesTheSoundIconsWithoutMovingTheSliders)
{
    toolkit::application();
    shell::setShellDataDirectoryForTesting(CUTEFISH_SOURCE_DIR "/data/shell");
    for (auto modules : {ModulesStyle::Grouped, ModulesStyle::Separate}) {
        ShellStyle style;
        style.controlCenter.modules = modules;
        shell::setShellStyle(style);
        test::FakeServices services;
        services.volumeValue = 0.75;
        ui::EmbeddedWindow window;
        window.setScale(1.75);
        auto content = std::make_unique<shell::ControlCenterView>(services);
        auto *view = content.get();
        window.setContentView(std::move(content));
        window.setSize({view->width(), view->windowHeight(1.75)});
        auto *sound = view->soundSlider();
        shell::VolumePanel panel(services);

        for (bool muted : {false, true, false}) {
            services.mutedValue = muted;
            view->refresh();
            window.render();
            panel.refresh();
            const auto icon = shell::panel::artwork(
                    muted ? "audio-volume-muted-symbolic" : "audio-volume-medium-symbolic", false);
            EXPECT_EQ(sound->slider()->icon(), icon);
            EXPECT_EQ(panel.slider()->icon(), icon);
            EXPECT_DOUBLE_EQ(sound->slider()->position(), 0.75);
            EXPECT_DOUBLE_EQ(panel.slider()->position(), 0.75);
            if (modules == ModulesStyle::Separate) {
                const auto small = shell::panel::artwork(
                        muted ? "audio-volume-muted-symbolic" : "audio-volume-low-symbolic", true);
                EXPECT_EQ(sound->smallIcon()->file(), small);
                const auto track = sound->slider()->geometry();
                const auto speaker = sound->smallIcon()->geometry();
                EXPECT_GT(speaker.height, 0);
                EXPECT_DOUBLE_EQ(speaker.y + speaker.height / 2, track.y + track.height / 2);
            }
        }
    }
    shell::setShellStyle({});
}

TEST(ControlCenterLayout, DefaultPanelFitsTheAvailableConnections)
{
    toolkit::application();
    shell::setShellDataDirectoryForTesting(CUTEFISH_SOURCE_DIR "/data/shell");
    shell::setShellStyle({});
    using Ethernet = shell::NetworkDevices::Ethernet;
    enum Card { Wifi, Wired, Bluetooth, None };
    struct Case {
        bool wifi;
        bool bluetooth;
        bool carrier;
        Card first;
        Card second;
    };
    const Case cases[] = {
        {true, true, true, Wifi, Bluetooth},
        {true, true, false, Wifi, Bluetooth},
        {true, false, true, Wifi, Wired},
        {true, false, false, Wifi, None},
        {false, true, true, Wired, Bluetooth},
        {false, true, false, Bluetooth, None},
        {false, false, true, Wired, None},
        {false, false, false, None, None},
    };

    for (const Case &row : cases) {
        SCOPED_TRACE(testing::Message() << row.wifi << row.bluetooth << row.carrier);
        test::FakeServices services;
        services.hardware = false;
        services.wifiAdapter = row.wifi;
        services.bluetoothAdapter = row.bluetooth;
        services.ethernet = row.carrier ? Ethernet::Connecting : Ethernet::NoCarrier;
        services.wireless = false;
        services.bluetooth = false;
        ui::EmbeddedWindow window;
        window.setScale(1.75);
        auto content = std::make_unique<shell::ControlCenterView>(services);
        auto *view = content.get();
        window.setContentView(std::move(content));
        window.setSize({view->width(), view->windowHeight(1.75)});
        window.render();

        shell::CardItem *cards[] = {view->wirelessCard(), view->ethernetCard(), view->bluetoothCard()};
        for (int i = 0; i < None; ++i) {
            const auto *card = cards[i];
            const bool shown = row.first == i || row.second == i;
            EXPECT_EQ(shown, card->isVisible());
            if (!shown)
                continue;
            EXPECT_DOUBLE_EQ(56, card->geometry().height);
            const auto plate = card->plateRect();
            EXPECT_DOUBLE_EQ(card->geometry().height / 2, plate.y + plate.height / 2);
            const auto chevron = card->chevron()->geometry();
            EXPECT_DOUBLE_EQ(card->geometry().height / 2, chevron.y + chevron.height / 2);
            EXPECT_FALSE(card->isChecked());
        }

        for (const auto *toggle : {view->darkModeCard(), view->doNotDisturbCard(), view->cameraCard(),
                                   view->microphoneCard()}) {
            EXPECT_DOUBLE_EQ(56, toggle->geometry().height);
            EXPECT_DOUBLE_EQ(150, toggle->geometry().width);
        }

        auto *media = view->media();
        const bool stacked = row.second != None;
        if (stacked) {
            EXPECT_EQ(ui::RectF(10, 10, 150, 56), cards[row.first]->geometry());
            EXPECT_EQ(ui::RectF(10, 76, 150, 56), cards[row.second]->geometry());
            EXPECT_EQ(ui::RectF(170, 10, 150, 122), media->geometry());
            EXPECT_DOUBLE_EQ(view->darkModeCard()->geometry().width, cards[row.first]->geometry().width);
            EXPECT_DOUBLE_EQ(view->cameraCard()->geometry().width, cards[row.second]->geometry().width);
            EXPECT_DOUBLE_EQ(view->doNotDisturbCard()->geometry().x, media->geometry().x);
            EXPECT_DOUBLE_EQ(view->microphoneCard()->geometry().x, media->geometry().x);
        } else {
            if (row.first != None)
                EXPECT_EQ(ui::RectF(10, 10, 310, 56), cards[row.first]->geometry());
            EXPECT_EQ(ui::RectF(10, row.first == None ? 10 : 76, 310, 56), media->geometry());
        }
        EXPECT_EQ(row.first == None ? 76 : 142, view->darkModeCard()->geometry().y);
        services.adjustable = services.sink = false;
        view->refresh();
        window.setSize({view->width(), view->windowHeight(1.75)});
        window.render();
        const auto bottom = view->cameraCard()->geometry();
        for (double scale : {1.25, 1.75})
            EXPECT_DOUBLE_EQ(10, view->windowHeight(scale) - bottom.y - bottom.height);

        EXPECT_FALSE(media->playButton()->isEnabled());
        const auto idleCover = media->cover()->geometry();
        if (stacked) {
            EXPECT_EQ(ui::RectF(12, 12, 32, 32), idleCover);
            const auto first = cards[row.first]->geometry();
            EXPECT_NEAR(first.y + first.height / 2, media->geometry().y + idleCover.y + idleCover.height / 2, 0.5);
            const auto title = media->titleLabel()->geometry();
            EXPECT_DOUBLE_EQ(idleCover.x, title.x);
            EXPECT_GE(title.y - idleCover.y - idleCover.height, 10);
            EXPECT_LE(title.y + title.height, media->playButton()->geometry().y);
            const auto play = media->playButton()->geometry();
            const auto ink = media->titleLabel()->inkBoundingRect();
            const double inkTop = title.y + media->titleLabel()->baselineOffset() + ink.y;
            const double above = inkTop - (idleCover.y + idleCover.height);
            const double below = play.y + play.height / 4 - (inkTop + ink.height);
            EXPECT_NEAR(above, below, 0.5);
        }

        auto &state = services.mediaState;
        state.hasPlayer = state.playing = state.canControl = state.canPause = true;
        state.title = std::string(200, 'T');
        state.artist = std::string(200, 'A');
        state.artUrl = "/missing/cover.png";
        view->refresh();
        window.render();
        EXPECT_TRUE(media->playButton()->isEnabled());
        const auto title = media->titleLabel()->geometry();
        const auto previous = media->previousButton()->geometry();
        const auto play = media->playButton()->geometry();
        const auto next = media->nextButton()->geometry();
        EXPECT_DOUBLE_EQ(play.x - previous.x, next.x - play.x);
        EXPECT_LE(previous.x + previous.width, play.x);
        EXPECT_LE(play.x + play.width, next.x);
        EXPECT_LE(next.x + next.width, media->geometry().width);
        if (stacked) {
            EXPECT_GE(previous.x, 0);
            EXPECT_DOUBLE_EQ(previous.x, media->geometry().width - next.x - next.width);
            const auto cover = media->cover()->geometry();
            for (const auto &button : {previous, play, next}) {
                const double glyphBottom = button.y + 3 * button.height / 4;
                EXPECT_DOUBLE_EQ(cover.y, media->geometry().height - glyphBottom);
                EXPECT_LE(button.y + button.height, media->geometry().height);
            }
            const auto artist = media->artistLabel()->geometry();
            EXPECT_GT(cover.width, 0);
            EXPECT_LE(cover.width, idleCover.width);
            EXPECT_DOUBLE_EQ(cover.x, title.x);
            EXPECT_DOUBLE_EQ(8, play.x - previous.x - previous.width);
            EXPECT_DOUBLE_EQ(title.x, artist.x);
            EXPECT_GE(title.y - cover.y - cover.height, 10);
            EXPECT_LE(title.y + title.height, artist.y);
            EXPECT_LT(artist.y + artist.height, previous.y);
            EXPECT_EQ(32, play.width);
        } else {
            EXPECT_DOUBLE_EQ(28, play.y + play.height / 2);
            EXPECT_LT(title.x + title.width, previous.x);
        }
    }
}
