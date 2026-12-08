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

// The Control Center's modules, each its own piece of glass the window's
// backdrop draws (appendGlass()); the view paints only what sits on them.
class ControlCenterView : public ui::View
{
public:
    static constexpr double kCell = panel::kModuleCell;
    static constexpr double kGap = panel::kModuleGap;
    static constexpr double kWidth = 4 * kCell + 3 * kGap;

    explicit ControlCenterView(ControlCenterServices &services);
    ~ControlCenterView() override;

    void refresh();
    void retranslate();
    double contentHeight(double scale) const;
    // Each shown module's glass in window coordinates, but `skip`'s.
    void appendGlass(std::vector<render::BackdropItem> &items, float opacity,
                     const ui::View *skip = nullptr) const;
    // How far the modules' glass has come in, as its glass comes and goes.
    void setPresence(const GlassPresence &presence) { m_presence = presence; }
    const GlassPresence &presence() const { return m_presence; }
    // The module whose detail page was asked for last, and its corner radius.
    ui::View *detailSource() const { return m_detailSource; }
    double radiusOf(const ui::View *module) const;

    CardItem *wirelessCard() const { return m_wireless; }
    CardItem *bluetoothCard() const { return m_bluetooth; }
    CardItem *darkModeCard() const { return m_darkMode; }
    CardItem *doNotDisturbCard() const { return m_doNotDisturb; }
    CardItem *privacyCard() const { return m_privacy; }
    DeviceUsersTile *deviceUsers() const { return m_users; }
    MediaTile *media() const { return m_media; }
    TileSlider *brightnessSlider() const { return m_brightness; }
    TileSlider *soundSlider() const { return m_sound; }

    std::function<void()> onWirelessDetail;
    std::function<void()> onBluetoothDetail;
    std::function<void()> onSoundDetail;
    std::function<void()> onPrivacyDetail;
    std::function<void()> onHeightChanged;

protected:
    void layout() override;

private:
    double layoutHeight() const;
    std::vector<CardItem *> pills() const;
    std::vector<CardItem *> circles() const;

    ControlCenterServices &m_services;
    DeviceUsersTile *m_users;
    CardItem *m_wireless;
    CardItem *m_bluetooth;
    CardItem *m_doNotDisturb;
    CardItem *m_darkMode;
    CardItem *m_privacy;
    MediaTile *m_media;
    TileSlider *m_brightness;
    TileSlider *m_sound;
    ui::View *m_detailSource = nullptr;
    GlassPresence m_presence;
    bool m_darkModeShown = false;
};

// The modules and a detail page that slides over them, inside margins where
// the modules' frost fades out.
class ControlCenterPager : public ui::View
{
public:
    // The page's corners once it has grown out of its module.
    static constexpr double kPageRadius = panel::kModuleRadius;

    explicit ControlCenterPager(std::unique_ptr<ControlCenterView> main);
    ~ControlCenterPager() override;

    ControlCenterView *mainPage() const { return m_main; }
    // Null unless shown or sliding away.
    StatusPanelView *detailPage() const { return m_detail; }
    bool isShowingDetail() const { return m_detail && m_target == 1; }
    bool isSliding() const;
    // 0 at the modules, 1 at the detail page.
    double progress() const { return m_progress; }

    void showDetail(std::unique_ptr<StatusPanelView> page);
    void showMain();

    // Around the modules or the page, in the window.
    void setMargins(const ui::Margins &margins);
    const ui::Margins &margins() const { return m_margins; }
    // The modules' or the page's size, enough for both while morphing.
    double frameWidth() const;
    double frameHeight(double scale) const;
    // In the window.
    ui::RectF frameRect() const;
    // The glass of the modules and the page, in window coordinates.
    std::vector<render::BackdropItem> glass() const;
    // For the modules and the page; their contents fade together.
    void setPresence(const GlassPresence &presence);
    const GlassPresence &presence() const { return m_main->presence(); }
    // The page's glass, in the frame, from its module's (0) to its own (1).
    ui::RectF sheetRect() const;
    double sheetRadius() const;

    std::function<void()> onSizeChanged;

protected:
    void layout() override;

private:
    void slideTo(double target);
    void setProgress(double progress);
    void settle();
    void sizeChanged();

    double detailHeight() const;

    ui::View *m_frame;
    ui::View *m_sheet;
    ControlCenterView *m_main;
    StatusPanelView *m_detail = nullptr;
    ui::RectF m_source;
    double m_sourceRadius = 0;
    const ui::View *m_sourceView = nullptr;
    std::unique_ptr<ui::Animation> m_tween;
    ui::Margins m_margins;
    double m_progress = 0;
    double m_from = 0;
    double m_target = 0;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_CONTROLCENTER_CONTROL_CENTER_VIEW_H_
