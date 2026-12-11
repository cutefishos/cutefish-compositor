// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_CONTROLCENTER_CONTROL_CENTER_VIEW_H_
#define CUTEFISH_SHELL_CONTROLCENTER_CONTROL_CENTER_VIEW_H_

#include <functional>
#include <memory>
#include <vector>

#include "render/glass.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/glass_presence.h"
#include "ui/view.h"

namespace cutefish::ui {
class Animation;
} // namespace cutefish::ui

namespace cutefish::shell {

class CardItem;
class ControlCenterServices;
class DeviceUsersTile;
class MediaTile;
class StatusPanelView;
class TileSlider;

// The Control Center's modules: tiles on its panel, or, where the look has
// them separate, each a piece of glass the window's backdrop draws
// (appendGlass()) with only its contents painted here.
class ControlCenterView : public ui::View
{
public:
    static constexpr double kWidth = 360;
    static constexpr double kGap = 10;
    // Separate modules fill a grid four cells wide, edge to edge.
    static constexpr double kSeparateWidth = 4 * panel::kModuleCell + 3 * panel::kModuleGap;

    explicit ControlCenterView(ControlCenterServices &services);
    ~ControlCenterView() override;

    void refresh();
    void retranslate();
    double windowHeight(double scale) const;
    bool isSeparate() const { return m_separate; }
    double width() const { return m_separate ? kSeparateWidth : kWidth; }
    // Each shown module's glass, in window coordinates.
    void appendGlass(std::vector<render::BackdropItem> &items, float opacity, const GlassPresence &presence) const;
    double radiusOf(const ui::View *module) const;
    // A separate module's glass, fitted to its size.
    render::GlassParams glassOf(const ui::View *module) const;

    CardItem *wirelessCard() const { return m_wireless; }
    CardItem *bluetoothCard() const { return m_bluetooth; }
    CardItem *darkModeCard() const { return m_darkMode; }
    CardItem *doNotDisturbCard() const { return m_doNotDisturb; }
    CardItem *cameraCard() const { return m_camera; }
    CardItem *microphoneCard() const { return m_microphone; }
    DeviceUsersTile *deviceUsers() const { return m_users; }
    MediaTile *media() const { return m_media; }
    TileSlider *brightnessSlider() const { return m_brightness; }
    TileSlider *soundSlider() const { return m_sound; }

    std::function<void()> onWirelessDetail;
    std::function<void()> onBluetoothDetail;
    std::function<void()> onSoundDetail;
    std::function<void()> onHeightChanged;

protected:
    void layout() override;

private:
    double layoutHeight() const;
    double separateHeight() const;
    void layoutSeparate();
    std::vector<CardItem *> pills() const;
    std::vector<CardItem *> circles() const;

    ControlCenterServices &m_services;
    DeviceUsersTile *m_users;
    CardItem *m_wireless;
    CardItem *m_bluetooth;
    CardItem *m_darkMode;
    CardItem *m_doNotDisturb;
    CardItem *m_camera;
    CardItem *m_microphone;
    MediaTile *m_media;
    TileSlider *m_brightness;
    TileSlider *m_sound;
    bool m_darkModeShown = false;
    // As the look had it when this was made.
    bool m_separate = false;
};

class ControlCenterPager : public ui::View
{
public:
    static constexpr double kSlide = 90;

    explicit ControlCenterPager(std::unique_ptr<ControlCenterView> main);
    ~ControlCenterPager() override;

    ControlCenterView *mainPage() const { return m_main; }
    // Null unless shown or sliding away.
    StatusPanelView *detailPage() const { return m_detail; }
    bool isShowingDetail() const { return m_detail && m_target == 1; }
    bool isSliding() const;
    // 0 at the tiles, 1 at the detail page.
    double progress() const { return m_progress; }

    void showDetail(std::unique_ptr<StatusPanelView> page);
    void showMain();

    double windowWidth() const;
    double windowHeight(double scale) const;
    double pageWidth() const;

    // The modules' glass and the page's, in window coordinates, where the
    // modules are separate.
    std::vector<render::BackdropItem> glass(const GlassPresence &presence) const;

    std::function<void()> onSizeChanged;
    // What glass() gives changed with the layout.
    std::function<void()> onGlassChanged;

protected:
    void layout() override;
    void childrenLaidOut() override;

private:
    void slideTo(double target);
    void setProgress(double progress);
    void settle();
    void sizeChanged();

    ControlCenterView *m_main;
    StatusPanelView *m_detail = nullptr;
    std::unique_ptr<ui::Animation> m_tween;
    double m_progress = 0;
    double m_from = 0;
    double m_target = 0;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_CONTROLCENTER_CONTROL_CENTER_VIEW_H_
