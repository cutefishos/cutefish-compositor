// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_CONTROLCENTER_CONTROL_CENTER_VIEW_H_
#define CUTEFISH_SHELL_CONTROLCENTER_CONTROL_CENTER_VIEW_H_

#include <functional>
#include <memory>
#include <utility>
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
    static constexpr double kWidth = 330;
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
    // Each shown module's glass, in window coordinates, but `skip`'s.
    void appendGlass(std::vector<render::BackdropItem> &items, float opacity, const GlassPresence &presence,
                     const ui::View *skip = nullptr) const;
    double radiusOf(const ui::View *module) const;
    // A separate module's glass, fitted to its size.
    render::GlassParams glassOf(const ui::View *module) const;
    // The module whose detail page was asked for since the last call, if one
    // was.
    ui::View *takeDetailSource() { return std::exchange(m_detailSource, nullptr); }

    CardItem *wirelessCard() const { return m_wireless; }
    CardItem *ethernetCard() const { return m_ethernet; }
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
    std::function<void()> onEthernetDetail;
    std::function<void()> onBluetoothDetail;
    std::function<void()> onSoundDetail;
    std::function<void()> onHeightChanged;

protected:
    void layout() override;

private:
    static constexpr double kInnerWidth = kWidth - 2 * kGap;
    static constexpr double kColumn = (kInnerWidth - kGap) / 2;
    static constexpr double kRowStep = panel::kCardHeight + kGap;

    void updateConnections();
    double layoutHeight() const;
    double separateHeight() const;
    void layoutSeparate();
    std::vector<CardItem *> pills() const;
    std::vector<CardItem *> circles() const;

    ControlCenterServices &m_services;
    DeviceUsersTile *m_users;
    CardItem *m_wireless;
    CardItem *m_bluetooth;
    CardItem *m_ethernet;
    CardItem *m_darkMode;
    CardItem *m_doNotDisturb;
    CardItem *m_camera;
    CardItem *m_microphone;
    MediaTile *m_media;
    TileSlider *m_brightness;
    TileSlider *m_sound;
    std::vector<CardItem *> m_connections;
    double m_connectionExtent = 0;
    std::unique_ptr<ui::Animation> m_resize;
    ui::View *m_detailSource = nullptr;
    bool m_darkModeShown = false;
    // As the look had it when this was made.
    bool m_separate = false;
};

// The modules and their detail page, which slides in over them or, where the
// look has it so, grows out of its module.
class ControlCenterPager : public ui::View
{
public:
    static constexpr double kSlide = 90;
    // The share of the way a page has grown by which the other modules have
    // faded out, and those between which its own contents fade in.
    static constexpr double kFadeOut = 0.35;
    static constexpr double kContentFrom = 0.25;
    static constexpr double kContentTo = 0.85;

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

    double windowWidth() const { return m_main->width(); }
    double windowHeight(double scale) const;

    bool growsFromModule() const { return m_sheet != nullptr; }
    // A growing page's place and corner, from its module's (0) to its own
    // (1).
    ui::RectF sheetRect() const;
    double sheetRadius() const;

    // While a page grows out of its module the window holds the modules and
    // the page at once, so it is not resized each frame.
    bool holdsMorphRoom() const;
    ui::SizeF modulesSize(double scale) const;
    ui::SizeF pageSize() const;
    // Where the modules and the page start across that room.
    void setMorphOrigins(double modulesX, double pageX);
    // The one panel's place in that room on its way from the modules' to the
    // page's.
    ui::RectF morphPanelRect() const;

    // The modules' glass and the page's, in window coordinates, where the
    // modules are separate; the one panel's while it holds a morph's room.
    std::vector<render::BackdropItem> glass(const GlassPresence &presence) const;
    // Where glass() stays through a morph, in window coordinates; empty at
    // rest.
    base::RectF glassRoom() const;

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
    void layoutGrowing();
    void appendGrowingGlass(std::vector<render::BackdropItem> &items, const GlassPresence &presence) const;
    void appendPanelGlass(std::vector<render::BackdropItem> &items, const GlassPresence &presence) const;
    ui::RectF sourceRect() const;
    double sourceRadius() const;
    double detailHeight() const;
    double modulesX() const;
    double pageX() const;

    ControlCenterView *m_main;
    // Clips a page as it grows out of its module; null where pages slide.
    ui::View *m_sheet = nullptr;
    // The module the page grows out of; null for a page asked for by none,
    // which fades in at its own place.
    const ui::View *m_source = nullptr;
    StatusPanelView *m_detail = nullptr;
    std::unique_ptr<ui::Animation> m_tween;
    double m_progress = 0;
    double m_from = 0;
    double m_target = 0;
    double m_modulesX = 0;
    double m_pageX = 0;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_CONTROLCENTER_CONTROL_CENTER_VIEW_H_
