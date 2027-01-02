// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/dock/dock_status.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <utility>

#include "base/locale.h"
#include "core/main_loop.h"
#include "cutefish/powerprofiles/power_profiles.h"
#include "shell/menubar/battery.h"
#include "shell/menubar/clock_format.h"
#include "shell/menubar/menu_bar.h"
#include "shell/menubar/menu_bar_panels.h"
#include "shell/menubar/status_icon.h"
#include "shell/menubar/status_items_view.h"
#include "ui/cell_layout.h"
#include "ui/event.h"
#include "ui/theme.h"

namespace cutefish::shell {

DockStatus::DockStatus()
    : m_clockTimer(core::mainLoop())
{
    m_row = addChild<ui::RowLayout>();
    m_row->setSpacing(0);

    m_recording = m_row->addChild<StopItem>(this);
    m_recording->setName("recording");
    m_recording->setVisible(false);
    m_recording->onClicked = [this](const ui::PointerEvent &) {
        if (onStopRecording)
            onStopRecording();
    };
    m_agentControl = m_row->addChild<StopItem>(this);
    m_agentControl->setName("agent-control");
    m_agentControl->setVisible(false);
    m_agentControl->onClicked = [this](const ui::PointerEvent &) {
        if (onStopAgentControl)
            onStopAgentControl();
    };
    m_statusItems = m_row->addChild<StatusItemsView>(this, nullptr);
    m_statusItems->setName("status-items");
    m_statusItems->setActive(false);
    m_statusItems->setVisible(false);
    m_statusItems->onWidthChanged = [this] {
        updateOptionalVisibility();
        updateLayout();
    };
    m_tray = m_row->addChild<SystemTrayView>(this, nullptr, SystemTrayView::Host {});
    m_tray->setName("tray");
    m_tray->setVisible(false);
    m_tray->onCountChanged = [this] {
        updateOptionalVisibility();
        updateLayout();
    };
    m_volume = m_row->addChild<StatusIcon>(this);
    m_volume->setName("volume");
    m_bluetooth = m_row->addChild<StatusIcon>(this);
    m_bluetooth->setName("bluetooth");
    m_network = m_row->addChild<StatusIcon>(this);
    m_network->setName("network");
    m_battery = m_row->addChild<StatusIcon>(this);
    m_battery->setName("battery");
    m_battery->setIconWidth(BarContext::kIconSize + 6);
    m_control = m_row->addChild<StatusIcon>(this);
    m_control->setName("control");
    m_control->setIconName("control");
    m_user = m_row->addChild<StatusIcon>(this);
    m_user->setName("user");
    m_user->setIconName("user");
    m_clock = m_row->addChild<ClockItem>(this);

    for (StatusIcon *icon : {m_volume, m_bluetooth, m_network, m_battery, m_control, m_user})
        icon->onPreferredWidthChanged = [this] { updateLayout(); };
    m_clock->onPreferredWidthChanged = [this] { updateLayout(); };

    const auto request = [this](MenuBarPanels::Panel panel, ui::View *item) {
        closeMenus();
        if (onPanelRequested)
            onPanelRequested(panel, item);
    };
    const auto statusClick = [this, request](StatusIcon *icon, MenuBarPanels::Panel panel,
                                             std::optional<MenuBar::Control> control) {
        return [this, icon, panel, control, request](const ui::PointerEvent &event) {
            if (event.button == ui::MouseButton::Right && control) {
                closeMenus();
                if (onControlMenuRequested)
                    onControlMenuRequested(icon, *control);
                return;
            }
            request(panel, icon);
        };
    };
    m_volume->onClicked = statusClick(m_volume, MenuBarPanels::Panel::Volume, MenuBar::Control::Sound);
    m_bluetooth->onClicked = statusClick(m_bluetooth, MenuBarPanels::Panel::Bluetooth, MenuBar::Control::Bluetooth);
    m_network->onClicked = statusClick(m_network, MenuBarPanels::Panel::Network, MenuBar::Control::WiFi);
    m_battery->onClicked = statusClick(m_battery, MenuBarPanels::Panel::Battery, MenuBar::Control::Battery);
    m_control->onClicked = [request, this](const ui::PointerEvent &) {
        request(MenuBarPanels::Panel::ControlCenter, m_control);
    };
    m_user->onClicked = [this](const ui::PointerEvent &) {
        closeMenus();
        if (onUserMenuRequested)
            onUserMenuRequested(m_user);
    };
    m_clock->onClicked = [request, this](const ui::PointerEvent &) {
        request(MenuBarPanels::Panel::NotificationCenter, m_clock);
    };

    m_clockTimer.setSingleShot(true);
    m_clockTimer.onTimeout = [this] { updateClock(); };

    updateLook();
}

DockStatus::~DockStatus()
{
    m_clockTimer.stop();
    m_indicatorsChanged.reset();
    m_subscriptions.clear();
}

void DockStatus::setMenuBar(MenuBar *menuBar)
{
    if (menuBar == m_menuBar)
        return;
    m_menuBar = menuBar;
    m_subscriptions.clear();
    if (m_menuBar) {
        m_subscriptions.push_back(m_menuBar->timeFormatChanged.connect([this] {
            updateClockFormat();
            updateClock();
        }));
        Battery &battery = m_menuBar->battery();
        m_subscriptions.push_back(battery.changed.connect([this] { updateBattery(); }));
        m_subscriptions.push_back(battery.showPercentageChanged.connect([this] { updateBattery(); }));
        m_subscriptions.push_back(m_menuBar->powerProfiles().activeProfileChanged.connect([this] {
            updateBattery();
        }));
        m_subscriptions.push_back(m_menuBar->controlsChanged.connect([this] {
            updateBattery();
            updateIndicators();
        }));
    }
    updateBattery();
    updateIndicators();
    updateClockFormat();
    updateClock();
    updateLook();
}

void DockStatus::setRecording(bool recording)
{
    if (m_recording->isVisible() == recording)
        return;
    m_recording->setVisible(recording);
    updateLayout();
}

void DockStatus::setAgentControl(bool active)
{
    if (m_agentControl->isVisible() == active)
        return;
    m_agentControl->setVisible(active);
    updateLayout();
}

void DockStatus::setStatusItems(wm::StatusItems *items)
{
    m_statusItems->setItems(items);
    updateOptionalVisibility();
    updateLayout();
}

void DockStatus::setTray(SystemTrayModel *model, SystemTrayView::Host host)
{
    m_tray->setModel(model, std::move(host));
    updateOptionalVisibility();
    updateLayout();
}

void DockStatus::setStatusItemsActive(bool active)
{
    m_statusItems->setActive(active);
    if (active)
        updateLayout();
}

void DockStatus::setDeviceUsage(bool camera, bool microphone, bool systemAudio)
{
    m_control->setIndicatorColor(camera            ? std::optional<ui::Color>(ui::accent::green)
                                 : microphone      ? std::optional<ui::Color>(ui::accent::orange)
                                 : systemAudio     ? std::optional<ui::Color>(ui::accent::purple)
                                                   : std::nullopt);
    updateLayout();
}

void DockStatus::closeMenus()
{
    m_tray->closeMenu();
}

void DockStatus::setIndicators(MenuBarIndicators *indicators)
{
    if (indicators == m_indicators)
        return;
    m_indicatorsChanged.reset();
    m_indicators = indicators;
    if (m_indicators)
        m_indicatorsChanged = m_indicators->changed.connect([this] { updateIndicators(); });
    updateIndicators();
}

double DockStatus::preferredWidth() const
{
    double width = 0;
    if (m_recording->isVisible())
        width += m_recording->preferredWidth();
    if (m_agentControl->isVisible())
        width += m_agentControl->preferredWidth();
    if (m_statusItems->isVisible())
        width += m_statusItems->preferredWidth();
    if (m_tray->isVisible())
        width += m_tray->preferredWidth();
    for (StatusIcon *icon : {m_volume, m_bluetooth, m_network, m_battery, m_control, m_user}) {
        if (icon->isVisible())
            width += icon->preferredWidth();
    }
    if (m_clock->isVisible())
        width += m_clock->preferredWidth();
    return width;
}

double DockStatus::preferredHeight() const
{
    // The items fill the row's height, so the row has none of its own: give
    // it the icon's and keep the cluster inside the dock's input band.
    return BarContext::kIconSize + BarContext::kSmallSpacing * 2;
}

bool DockStatus::lightContents() const
{
    return ui::Theme::current().darkMode;
}

void DockStatus::updateLook()
{
    m_recording->updateLook();
    m_agentControl->updateLook();
    m_statusItems->barChanged();
    m_tray->barChanged();
    for (StatusIcon *icon : {m_volume, m_bluetooth, m_network, m_battery, m_control, m_user})
        icon->updateLook();
    m_clock->updateLook();
    updateLayout();
}

void DockStatus::updateBattery()
{
    if (!m_menuBar)
        return;
    const Battery &battery = m_menuBar->battery();
    const bool powerSaver = m_menuBar->powerProfiles().activeProfile() == "power-saver";
    m_battery->showBattery(battery, battery.showPercentage(), powerSaver);
    if (!m_menuBar->isControlShown(MenuBar::Control::Battery))
        m_battery->setVisible(false);
    updateLayout();
}

void DockStatus::updateIndicators()
{
    const MenuBarIndicators::Audio audio = m_indicators ? m_indicators->audio() : MenuBarIndicators::Audio();
    const bool soundShown = m_menuBar && m_menuBar->isControlShown(MenuBar::Control::Sound);
    // The dock keeps the sound button, muted, even before an output appears.
    m_volume->setVisible(soundShown);
    const double level = audio.hasSink ? audio.volume * 100.0 : -1;
    const char *volumeIcon = level <= 0 ? "audio-volume-muted-symbolic"
            : level <= 25              ? "audio-volume-low-symbolic"
            : level <= 75              ? "audio-volume-medium-symbolic"
                                       : "audio-volume-high-symbolic";
    m_volume->setIconName(audio.hasSink && !audio.muted ? volumeIcon : "audio-volume-muted-symbolic");

    m_network->showNetwork(m_indicators ? m_indicators->network() : MenuBarIndicators::Network());
    if (!m_menuBar || !m_menuBar->isControlShown(MenuBar::Control::WiFi))
        m_network->setVisible(false);

    m_bluetooth->showBluetooth(m_indicators ? m_indicators->bluetooth() : MenuBarIndicators::Bluetooth());
    if (!m_menuBar || !m_menuBar->isControlShown(MenuBar::Control::Bluetooth))
        m_bluetooth->setVisible(false);

    updateLayout();
}

void DockStatus::updateClockFormat()
{
    if (!m_menuBar)
        return;
    m_clockFormat = clock_format::timePattern(m_menuBar->timeLocale(), m_menuBar->twentyFourTime());
}

void DockStatus::updateClock()
{
    if (!m_menuBar)
        return;
    const auto now = std::chrono::system_clock::now();
    const int64_t seconds = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    const base::Locale locale(m_menuBar->timeLocale());
    const std::string &format = m_clockFormat.empty() ? m_menuBar->timeFormat() : m_clockFormat;
    m_clock->setText(locale.toString(base::DateTime::fromSecondsSinceEpoch(seconds), format));
    armClock();
}

void DockStatus::armClock()
{
    if (!m_menuBar)
        return;
    const auto now = std::chrono::system_clock::now();
    const auto seconds = std::chrono::time_point_cast<std::chrono::seconds>(now);
    const int64_t period = clock_format::showsSeconds(m_menuBar->timeFormat()) ? 1 : 60;
    const int64_t epoch = seconds.time_since_epoch().count();
    const int64_t next = (epoch / period + 1) * period;
    const int64_t wait = next > epoch ? next - epoch : 1;
    m_clockTimer.setInterval(std::chrono::seconds(wait));
    m_clockTimer.start();
}

void DockStatus::updateOptionalVisibility()
{
    m_statusItems->setVisible(m_statusItems->count() > 0);
    m_tray->setVisible(m_tray->count() > 0);
}

void DockStatus::updateLayout()
{
    const auto preferred = [](ui::View *view, double width) {
        ui::LayoutHints hints;
        hints.preferredWidth = width;
        hints.fillHeight = true;
        if (view->layoutHints().preferredWidth != width || !view->layoutHints().fillHeight)
            view->setLayoutHints(hints);
    };
    preferred(m_recording, m_recording->preferredWidth());
    preferred(m_agentControl, m_agentControl->preferredWidth());
    preferred(m_statusItems, m_statusItems->preferredWidth());
    preferred(m_tray, m_tray->preferredWidth());
    for (StatusIcon *icon : {m_volume, m_bluetooth, m_network, m_battery, m_control, m_user})
        preferred(icon, icon->preferredWidth());
    preferred(m_clock, m_clock->preferredWidth());
    m_row->requestLayout();
    const double width = preferredWidth();
    if (std::abs(width - m_lastWidth) < 1e-9)
        return;
    m_lastWidth = width;
    if (onWidthChanged)
        onWidthChanged();
}

void DockStatus::layout()
{
    if (m_row)
        m_row->setGeometry(localRect());
}

ui::SizeF DockStatus::sizeHint() const
{
    return {preferredWidth(), preferredHeight()};
}

} // namespace cutefish::shell
