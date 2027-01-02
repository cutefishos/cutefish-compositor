// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_DOCK_DOCK_STATUS_H_
#define CUTEFISH_SHELL_DOCK_DOCK_STATUS_H_

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "base/signal.h"
#include "base/timer.h"
#include "shell/menubar/bar_item.h"
#include "shell/menubar/menu_bar.h"
#include "shell/menubar/menu_bar_panels.h"
#include "shell/menubar/system_tray_view.h"
#include "ui/view.h"

namespace cutefish::ui {
class RowLayout;
} // namespace cutefish::ui

namespace cutefish::wm {
class StatusItems;
} // namespace cutefish::wm

namespace cutefish::shell {

class ClockItem;
class MenuBarIndicators;
class StatusIcon;
class StatusItemsView;
class StopItem;
class SystemTrayModel;

// The menu bar's status cluster, shown in the dock while the bar is hidden:
// stop buttons, status items, tray, volume, network, Bluetooth, battery, the
// control center, the user menu and the clock.
class DockStatus : public ui::View, public BarContext
{
public:
    DockStatus();
    ~DockStatus() override;

    DockStatus(const DockStatus &) = delete;
    DockStatus &operator=(const DockStatus &) = delete;

    // Both may be null. The status stays empty until a menu bar is set.
    void setMenuBar(MenuBar *menuBar);
    void setIndicators(MenuBarIndicators *indicators);
    void setRecording(bool recording);
    void setAgentControl(bool active);
    void setStatusItems(wm::StatusItems *items);
    void setTray(SystemTrayModel *model, SystemTrayView::Host host);
    void setStatusItemsActive(bool active);
    void setDeviceUsage(bool camera, bool microphone, bool systemAudio);
    void closeMenus();

    double preferredWidth() const;
    double preferredHeight() const;
    void updateLook();

    std::function<void()> onWidthChanged;
    std::function<void(MenuBarPanels::Panel, ui::View *)> onPanelRequested;
    std::function<void(StatusIcon *)> onUserMenuRequested;
    std::function<void(StatusIcon *, MenuBar::Control)> onControlMenuRequested;
    std::function<void()> onStopRecording;
    std::function<void()> onStopAgentControl;

    bool lightContents() const override;

protected:
    void layout() override;
    ui::SizeF sizeHint() const override;

private:
    void updateBattery();
    void updateIndicators();
    void updateClockFormat();
    void updateClock();
    void updateOptionalVisibility();
    void updateLayout();
    void armClock();

    MenuBar *m_menuBar = nullptr;
    MenuBarIndicators *m_indicators = nullptr;
    ui::RowLayout *m_row = nullptr;
    StopItem *m_recording = nullptr;
    StopItem *m_agentControl = nullptr;
    StatusItemsView *m_statusItems = nullptr;
    SystemTrayView *m_tray = nullptr;
    StatusIcon *m_volume = nullptr;
    StatusIcon *m_bluetooth = nullptr;
    StatusIcon *m_network = nullptr;
    StatusIcon *m_battery = nullptr;
    StatusIcon *m_control = nullptr;
    StatusIcon *m_user = nullptr;
    ClockItem *m_clock = nullptr;
    base::Timer m_clockTimer;
    base::Subscription m_indicatorsChanged;
    std::vector<base::Subscription> m_subscriptions;
    std::string m_clockFormat;
    double m_lastWidth = -1;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_DOCK_DOCK_STATUS_H_
