// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/menubar/menu_bar_window.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <optional>
#include <utility>

#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include "base/dbus.h"
#include "base/i18n.h"
#include "base/locale.h"
#include "core/main_loop.h"
#include "cutefish/powerprofiles/power_profiles.h"
#include "shell/shell_window.h"
#include "shell/menubar/clock_format.h"
#include "shell/menubar/device_usage.h"
#include "shell/menubar/menu_bar_backdrop.h"
#include "shell/menubar/status_icon.h"
#include "shell/menubar/status_items_view.h"
#include "shell/menubar/system_tray_view.h"
#include "shell/menubar/vpn_notifier.h"
#include "shell/wallpaper/wallpaper.h"
#include "ui/embedded_window.h"
#include "ui/cell_layout.h"
#include "ui/menu.h"
#include "ui/path.h"
#include "render/renderer.h"
#include "ui/theme.h"
#include "wm/status_items.h"
#include "wm/window.h"
#include "wm/window_manager.h"

using cutefish::i18n::tr;

namespace cutefish::shell {

using Panel = MenuBarPanels::Panel;

static constexpr double kMenuGap = 6;
static constexpr double kBackgroundAlpha = 0.6;

class MenuBarWindow::Root final : public ui::RowLayout
{
public:
    explicit Root(MenuBarWindow *bar)
        : m_bar(bar)
    {
        setName("menubar");
        setSpacing(0);
    }

    bool acceptsPointer() const override { return true; }

protected:
    void pointerPress(const ui::PointerEvent &) override { m_bar->closePopups(); }

    void layout() override
    {
        ui::RowLayout::layout();
        if (ui::Theme::generation() != m_themeGeneration) {
            m_themeGeneration = ui::Theme::generation();
            core::mainLoop()->post([bar = m_bar, alive = std::weak_ptr<bool>(m_bar->m_alive)] {
                if (alive.lock())
                    bar->updateLook();
            });
        }
    }

    void childrenLaidOut() override
    {
        if (m_bar->m_statusItems)
            m_bar->m_statusItems->placeItems();
        m_bar->updatePlateBlur();
    }

private:
    MenuBarWindow *m_bar;
    uint64_t m_themeGeneration = 0;
};

class MenuSlot final : public ui::View
{
protected:
    void layout() override
    {
        for (const auto &child : children())
            child->setGeometry(localRect());
    }
};

MenuBarWindow::MenuBarWindow(Shell *shell, std::unique_ptr<MenuBar> menuBar)
    : m_shell(shell)
    , m_menuBar(std::move(menuBar))
    , m_backdrop(std::make_unique<MenuBarBackdrop>())
{
    base::dbus::Connection *bus = m_shell->bus();
    m_vpnNotifier = std::make_unique<VpnNotifier>(bus);
    m_vpnNotifier->openSettings = [shell] { shell->openSettings({"-m", "vpn"}); };
    m_window = std::make_unique<ShellWindow>(shell, wm::WindowRole::Panel);
    m_window->setFocusPolicy(wm::FocusPolicy::NoFocus);
    m_window->window()->setBackgroundColor(ui::Color {0, 0, 0, 0});
    auto root = std::make_unique<Root>(this);
    m_root = root.get();

    m_menuSlot = m_root->addChild<MenuSlot>();
    m_menuSlot->setName("app-menus");
    ui::LayoutHints fill;
    fill.fillWidth = true;
    fill.fillHeight = true;
    m_menuSlot->setLayoutHints(fill);
    m_menuSlot->setClipsChildren(true);

    m_recording = m_root->addChild<StopItem>(this);
    m_recording->setName("recording");
    m_recording->setVisible(false);
    m_recording->onClicked = [this](const ui::PointerEvent &) {
        closePopups();
        if (onStopRecording)
            onStopRecording();
    };
    m_agentControl = m_root->addChild<StopItem>(this);
    m_agentControl->setName("agent-control");
    m_agentControl->setVisible(false);
    m_agentControl->onClicked = [this](const ui::PointerEvent &) {
        closePopups();
        if (onStopAgentControl)
            onStopAgentControl();
    };

    m_statusItems = m_root->addChild<StatusItemsView>(
            this, shell->windowManager() ? shell->windowManager()->statusItems() : nullptr);
    m_statusItems->setName("status-items");
    m_statusItems->onWidthChanged = [this] { layoutRow(); };

    SystemTrayView::Host trayHost;
    trayHost.closePanels = [this] {
        closePanels();
        closeControlMenu();
    };
    trayHost.closeAppMenus = [this] {
        if (m_appMenus)
            m_appMenus->closeMenu();
    };
    trayHost.closePopups = [this] { closePopups(); };
    trayHost.availableGeometry = [this] { return availableGeometry(); };
    trayHost.origin = [this] {
        const base::Point origin = m_window->geometry().topLeft();
        return ui::PointF {double(origin.x()), double(origin.y())};
    };
    trayHost.shortcutText = [shell](const std::string &key, uint32_t modifiers) {
        return shell->shortcutText(key, modifiers, false);
    };
    m_tray = m_root->addChild<SystemTrayView>(this, &m_menuBar->systemTray(), std::move(trayHost));
    m_tray->setName("tray");
    m_tray->onCountChanged = [this] { layoutRow(); };

    const auto statusIcon = [this](const char *name, Panel panel, std::optional<MenuBar::Control> control) {
        StatusIcon *icon = m_root->addChild<StatusIcon>(this);
        icon->setName(name);
        icon->onClicked = [this, icon, panel, control](const ui::PointerEvent &event) {
            if (event.button == ui::MouseButton::Right && control)
                toggleControlMenu(icon, *control);
            else
                togglePanel(panel);
        };
        icon->onPreferredWidthChanged = [this] { layoutRow(); };
        return icon;
    };
    m_volume = statusIcon("volume", Panel::Volume, MenuBar::Control::Sound);
    m_bluetooth = statusIcon("bluetooth", Panel::Bluetooth, MenuBar::Control::Bluetooth);
    m_network = statusIcon("network", Panel::Network, MenuBar::Control::WiFi);
    m_battery = statusIcon("battery", Panel::Battery, MenuBar::Control::Battery);
    m_battery->setIconWidth(BarContext::kIconSize + 6);
    m_control = statusIcon("control", Panel::ControlCenter, std::nullopt);
    m_control->setIconName("control");
    m_clock = m_root->addChild<ClockItem>(this);
    m_clock->onClicked = [this](const ui::PointerEvent &) { togglePanel(Panel::NotificationCenter); };
    m_clock->onPreferredWidthChanged = [this] { layoutRow(); };

    m_window->setContentView(std::move(root));

    m_clockFd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC | TFD_NONBLOCK);
    if (m_clockFd >= 0) {
        m_clockWatch = core::mainLoop()->watch(m_clockFd, EPOLLIN, [this](uint32_t) {
            uint64_t expirations = 0;
            // Fails with ECANCELED when the system time was set.
            [[maybe_unused]] const ssize_t size = read(m_clockFd, &expirations, sizeof(expirations));
            updateClock();
        });
    }
    m_subscriptions.push_back(m_menuBar->timeFormatChanged.connect([this] { updateClock(); }));

    Battery &battery = m_menuBar->battery();
    m_subscriptions.push_back(battery.changed.connect([this] { updateBattery(); }));
    m_subscriptions.push_back(battery.showPercentageChanged.connect([this] { updateBattery(); }));
    m_subscriptions.push_back(m_menuBar->powerProfiles().activeProfileChanged.connect([this] { updateBattery(); }));
    m_subscriptions.push_back(m_menuBar->controlsChanged.connect([this] {
        updateBattery();
        updateIndicators();
    }));

    m_subscriptions.push_back(m_menuBar->backgroundChanged.connect([this] {
        updateLook();
        updatePlateBlur();
    }));
    m_subscriptions.push_back(m_menuBar->desktopGradientChanged.connect([this] { updateLook(); }));
    m_subscriptions.push_back(m_backdrop->changed.connect([this] { updateLook(); }));
    if (bus)
        setDeviceUsage(DeviceUsage::create(&m_shell->tasks()));
    m_subscriptions.push_back(m_shell->outputsChanged.connect([this] { updateGeometry(); }));
    m_subscriptions.push_back(m_window->mappedChanged.connect([this] { updateLook(); }));

    updateGeometry();
    updateBattery();
    updateIndicators();
    updateLook();
    updateClock();
    m_window->show();
    if (wm::StatusItems *items = m_shell->windowManager() ? m_shell->windowManager()->statusItems() : nullptr) {
        items->setBar(m_window->surface(), m_window->shellSurface());
        m_subscriptions.push_back(items->committed.connect([this] { m_window->requestFrame(); }));
        updateStatusItemLimits();
        updateLook();
    }
}

MenuBarWindow::~MenuBarWindow()
{
    setLevelPopup(nullptr);
    if (m_controlMenu) {
        m_controlMenu->onClosed = nullptr;
        m_controlMenu->close();
    }
    m_subscriptions.clear();
    m_panelSubscriptions.clear();
    m_indicatorsChanged.reset();
    m_deviceUsageChanged.reset();
    m_backdrop->follow(nullptr);
    if (wm::StatusItems *items = m_shell->windowManager() ? m_shell->windowManager()->statusItems() : nullptr)
        items->setBar(nullptr, nullptr);
    m_secondaryBars.clear();
    m_window.reset();
    if (m_clockWatch)
        core::mainLoop()->unwatch(m_clockWatch);
    if (m_clockFd >= 0)
        close(m_clockFd);
}

void MenuBarWindow::updateGeometry()
{
    const Shell::Output *output = m_shell->output({});
    if (!output)
        return;
    m_window->setOutput(output->name);
    m_window->setGeometry(base::Rect(output->bounds.x(), output->bounds.y(), output->bounds.width(), kHeight));
    m_window->setExclusiveZone(wm::ScreenEdge::Top, kHeight);
    updateStatusItemLimits();
    updatePlateBlur();
    updateSecondaryBars(output);
}

void MenuBarWindow::updateSecondaryBarAppearance(SecondaryBar &bar)
{
    if (!bar.window)
        return;
    bar.window->window()->setBackgroundColor(m_fill);
    if (bar.appMenus)
        bar.appMenus->barChanged();
    for (StatusIcon *icon : {bar.volume, bar.bluetooth, bar.network, bar.battery, bar.control}) {
        if (icon)
            icon->updateLook();
    }
    if (bar.clock)
        bar.clock->updateLook();
    if (m_menuBar->isBackgroundShown()) {
        const base::Size size = bar.window->geometry().size();
        bar.window->setBackgroundBlur(base::Rect(0, 0, size.width(), size.height()), 0);
    } else {
        bar.window->setBackgroundBlur(base::Rect(), 0);
    }
}

void MenuBarWindow::layoutSecondaryBar(SecondaryBar &bar)
{
    if (!bar.root)
        return;
    const auto preferred = [](ui::View *view, double width) {
        if (!view)
            return;
        ui::LayoutHints hints;
        hints.preferredWidth = width;
        hints.fillHeight = true;
        if (view->layoutHints().preferredWidth != width || !view->layoutHints().fillHeight)
            view->setLayoutHints(hints);
    };
    for (StatusIcon *icon : {bar.volume, bar.bluetooth, bar.network, bar.battery, bar.control}) {
        if (icon)
            preferred(icon, icon->preferredWidth());
    }
    if (bar.clock)
        preferred(bar.clock, bar.clock->preferredWidth());
    bar.root->requestLayout();
}

void MenuBarWindow::updateSecondaryBars(const Shell::Output *primary)
{
    std::vector<const Shell::Output *> extras;
    for (const Shell::Output &output : m_shell->outputs()) {
        if (primary && output.name == primary->name)
            continue;
        extras.push_back(&output);
    }

    // Remove bars for outputs that are no longer present.
    std::erase_if(m_secondaryBars, [&](const SecondaryBar &bar) {
        const bool remove = !bar.window || std::none_of(extras.begin(), extras.end(), [&](const Shell::Output *out) {
            return bar.window->outputName() == out->name;
        });
        if (remove && bar.window.get() == m_panelBar)
            m_panelBar = nullptr;
        return remove;
    });

    for (const Shell::Output *output : extras) {
        auto it = std::find_if(m_secondaryBars.begin(), m_secondaryBars.end(),
                               [&](const SecondaryBar &bar) {
                                   return bar.window && bar.window->outputName() == output->name;
                               });
        if (it == m_secondaryBars.end()) {
            SecondaryBar bar;
            bar.window = std::make_unique<ShellWindow>(m_shell, wm::WindowRole::Panel);
            bar.window->setFocusPolicy(wm::FocusPolicy::NoFocus);
            bar.window->window()->setBackgroundColor(m_fill);
            auto root = std::make_unique<ui::RowLayout>();
            root->setName("menubar-secondary");
            root->setSpacing(0);

            auto *menuSlot = root->addChild<MenuSlot>();
            menuSlot->setName("app-menus");
            ui::LayoutHints fill;
            fill.fillWidth = true;
            fill.fillHeight = true;
            menuSlot->setLayoutHints(fill);
            menuSlot->setClipsChildren(true);

            ShellWindow *barWindow = bar.window.get();
            if (m_secondaryAppMenusFactory) {
                if (auto appMenus = m_secondaryAppMenusFactory(appMenusHostFor(barWindow))) {
                    bar.appMenus = appMenus.get();
                    menuSlot->addChild(std::move(appMenus));
                }
            }

            const auto addIcon = [this, &root, barWindow](const char *name, Panel panel,
                                                          std::optional<MenuBar::Control> control) {
                StatusIcon *icon = root->addChild<StatusIcon>(this);
                icon->setName(name);
                icon->onClicked = [this, barWindow, icon, panel, control](const ui::PointerEvent &event) {
                    if (event.button == ui::MouseButton::Right && control)
                        toggleControlMenu(icon, *control, barWindow);
                    else
                        togglePanelOn(panel, barWindow, icon);
                };
                icon->onPreferredWidthChanged = [this, barWindow] {
                    for (SecondaryBar &entry : m_secondaryBars) {
                        if (entry.window.get() == barWindow) {
                            layoutSecondaryBar(entry);
                            break;
                        }
                    }
                };
                return icon;
            };
            bar.volume = addIcon("volume", Panel::Volume, MenuBar::Control::Sound);
            bar.bluetooth = addIcon("bluetooth", Panel::Bluetooth, MenuBar::Control::Bluetooth);
            bar.network = addIcon("network", Panel::Network, MenuBar::Control::WiFi);
            bar.battery = addIcon("battery", Panel::Battery, MenuBar::Control::Battery);
            bar.battery->setIconWidth(BarContext::kIconSize + 6);
            bar.control = addIcon("control", Panel::ControlCenter, std::nullopt);
            bar.control->setIconName("control");
            ClockItem *clock = root->addChild<ClockItem>(this);
            if (!m_clockText.empty())
                clock->setText(m_clockText);
            clock->onClicked = [this, barWindow, clock](const ui::PointerEvent &) {
                togglePanelOn(Panel::NotificationCenter, barWindow, clock);
            };
            clock->onPreferredWidthChanged = [this, barWindow] {
                for (SecondaryBar &entry : m_secondaryBars) {
                    if (entry.window.get() == barWindow) {
                        layoutSecondaryBar(entry);
                        break;
                    }
                }
            };
            bar.root = root.get();
            bar.menuSlot = menuSlot;
            bar.clock = clock;
            bar.window->setContentView(std::move(root));
            m_secondaryBars.push_back(std::move(bar));
            it = std::prev(m_secondaryBars.end());
            applyBatteryTo(it->battery);
            applyIndicatorsTo(it->volume, it->bluetooth, it->network);
            layoutSecondaryBar(*it);
        }
        it->window->setOutput(output->name);
        it->window->setGeometry(base::Rect(output->bounds.x(), output->bounds.y(),
                                           output->bounds.width(), kHeight));
        it->window->setExclusiveZone(wm::ScreenEdge::Top, kHeight);
        if (!m_clockText.empty() && it->clock)
            it->clock->setText(m_clockText);
        updateSecondaryBarAppearance(*it);
        layoutSecondaryBar(*it);
        it->window->show();
    }
}

void MenuBarWindow::updateStatusItemLimits()
{
    wm::StatusItems *items = m_shell->windowManager() ? m_shell->windowManager()->statusItems() : nullptr;
    if (!items || !m_window)
        return;
    const base::Rect geometry = m_window->geometry();
    items->setBarOrigin(geometry.topLeft());
    items->setLimits(kHeight, std::max(kHeight, geometry.width() / 3));
}

void MenuBarWindow::setWallpaper(Wallpaper *wallpaper)
{
    if (m_wallpaper) {
        m_wallpaper->setGradientSuppressed(false);
        m_wallpaper->setForcedDarkGradient(false);
    }
    m_wallpaper = wallpaper;
    if (m_wallpaper) {
        m_wallpaper->setGradientSuppressed(m_menuBar->isBackgroundShown());
        m_wallpaper->setForcedDarkGradient(m_menuBar->isDesktopGradient());
    }
    m_backdrop->follow(wallpaper);
}

bool MenuBarWindow::lightContents() const
{
    return m_lightContents;
}

bool MenuBarWindow::panelOpen() const
{
    for (MenuBarPanels *panels : m_panels) {
        for (Panel panel : {Panel::ControlCenter, Panel::Network, Panel::Bluetooth, Panel::Volume, Panel::Battery,
                            Panel::NotificationCenter}) {
            if (panels->hasPanel(panel) && panels->isOpen(panel))
                return true;
        }
    }
    return false;
}

void MenuBarWindow::updateLook()
{
    const bool dark = ui::Theme::current().darkMode;
    const bool opaque = render::opaqueBackdrop().has_value();
    bool light = m_backdrop->isValid() ? m_backdrop->useLightForeground() : dark;
    m_fill = {0, 0, 0, 0};
    if (opaque) {
        m_fill = dark ? ui::Color::rgb(0x202020) : ui::Color::rgb(0xDADADA);
        light = dark;
    } else if (m_menuBar->isBackgroundShown()) {
        // The contents are judged against the fill, the wallpaper's mean
        // color, not against the texture the bare bar would show.
        const ui::Color mean = m_backdrop->isValid() ? m_backdrop->meanColor()
                : dark                                ? ui::Color::rgb(0x1E1E1E)
                                                      : ui::Color::rgb(0xF6F6F6);
        m_fill = mean.withAlpha(kBackgroundAlpha);
        light = BarBackdrop::prefersWhite(BarBackdrop::relativeLuminance(mean.r, mean.g, mean.b));
    } else if (m_menuBar->isDesktopGradient()) {
        light = true;
    }
    if (m_wallpaper) {
        m_wallpaper->setGradientSuppressed(m_menuBar->isBackgroundShown());
        m_wallpaper->setForcedDarkGradient(m_menuBar->isDesktopGradient());
    }
    m_window->window()->setBackgroundColor(m_fill);
    m_lightContents = light;
    if (m_appMenus)
        m_appMenus->barChanged();
    m_tray->barChanged();
    m_statusItems->barChanged();
    if (wm::StatusItems *items = m_shell->windowManager() ? m_shell->windowManager()->statusItems() : nullptr) {
        items->setAppearance(light, textColor().argb());
    }
    for (StatusIcon *icon : {m_volume, m_bluetooth, m_network, m_battery, m_control})
        icon->updateLook();
    m_clock->updateLook();
    m_recording->updateLook();
    m_agentControl->updateLook();
    for (SecondaryBar &bar : m_secondaryBars)
        updateSecondaryBarAppearance(bar);
}

void MenuBarWindow::platePainted()
{
    updatePlateBlur();
}

static const BarItem *findPlate(const ui::View *view)
{
    if (!view->isVisible())
        return nullptr;
    if (const auto *item = dynamic_cast<const BarItem *>(view); item && item->isPlateShown())
        return item;
    for (const auto &child : view->children()) {
        if (const BarItem *item = findPlate(child.get()))
            return item;
    }
    return nullptr;
}

void MenuBarWindow::updatePlateBlur()
{
    if (!m_window || !m_root)
        return;
    if (m_menuBar->isBackgroundShown()) {
        const base::Size size = m_window->geometry().size();
        const ui::RectF bar {0, 0, double(size.width()), double(size.height())};
        if (bar == m_blurPlate)
            return;
        m_blurPlate = bar;
        m_window->setBackgroundBlur(base::Rect(0, 0, size.width(), size.height()), 0);
        return;
    }
    // A surface has one blur, so one plate shows at a time.
    const BarItem *item = findPlate(m_root);
    ui::RectF plate = item ? item->plateRect() : ui::RectF();
    if (plate.width > 0 && plate.height > 0) {
        const ui::PointF origin = item->mapToWindow({plate.x, plate.y});
        plate = {origin.x, origin.y, plate.width, plate.height};
    } else {
        plate = {};
    }
    if (plate == m_blurPlate)
        return;
    m_blurPlate = plate;
    if (plate.width <= 0) {
        m_window->setBackgroundBlur(base::Rect(), 0);
        return;
    }
    const double radius = ui::Theme::current().smallRadius;
    const int left = int(std::floor(plate.x));
    const int top = int(std::floor(plate.y));
    const base::Rect rect(left, top, int(std::ceil(plate.x + plate.width)) - left,
                          int(std::ceil(plate.y + plate.height)) - top);
    ui::Path shape;
    shape.addRoundedRect(plate, radius, radius);
    m_window->setBackgroundBlur(rect, int(std::lround(radius)), {}, shape);
}

void MenuBarWindow::applyBatteryTo(StatusIcon *batteryIcon)
{
    if (!batteryIcon)
        return;
    const Battery &battery = m_menuBar->battery();
    const bool powerSaver = m_menuBar->powerProfiles().activeProfile() == "power-saver";
    batteryIcon->showBattery(battery, battery.showPercentage(), powerSaver);
    if (!m_menuBar->isControlShown(MenuBar::Control::Battery))
        batteryIcon->setVisible(false);
}

void MenuBarWindow::updateBattery()
{
    applyBatteryTo(m_battery);
    layoutRow();
    for (SecondaryBar &bar : m_secondaryBars) {
        applyBatteryTo(bar.battery);
        layoutSecondaryBar(bar);
    }
}

void MenuBarWindow::setIndicators(MenuBarIndicators *indicators)
{
    m_indicatorsChanged.reset();
    m_indicators = indicators;
    if (m_indicators)
        m_indicatorsChanged = m_indicators->changed.connect([this] { updateIndicators(); });
    updateIndicators();
}

void MenuBarWindow::applyIndicatorsTo(StatusIcon *volume, StatusIcon *bluetooth, StatusIcon *network)
{
    const MenuBarIndicators::Audio audio = m_indicators ? m_indicators->audio() : MenuBarIndicators::Audio();
    if (volume) {
        volume->setVisible(audio.hasSink && m_menuBar->isControlShown(MenuBar::Control::Sound));
        const double level = audio.hasSink ? audio.volume * 100.0 : -1;
        const char *volumeIcon = level <= 0 ? "audio-volume-muted-symbolic"
                : level <= 25              ? "audio-volume-low-symbolic"
                : level <= 75              ? "audio-volume-medium-symbolic"
                                           : "audio-volume-high-symbolic";
        volume->setIconName(audio.hasSink && !audio.muted ? volumeIcon : "audio-volume-muted-symbolic");
    }
    if (network) {
        network->showNetwork(m_indicators ? m_indicators->network() : MenuBarIndicators::Network());
        if (!m_menuBar->isControlShown(MenuBar::Control::WiFi))
            network->setVisible(false);
    }
    if (bluetooth) {
        bluetooth->showBluetooth(m_indicators ? m_indicators->bluetooth() : MenuBarIndicators::Bluetooth());
        if (!m_menuBar->isControlShown(MenuBar::Control::Bluetooth))
            bluetooth->setVisible(false);
    }
}

void MenuBarWindow::updateIndicators()
{
    applyIndicatorsTo(m_volume, m_bluetooth, m_network);
    layoutRow();
    for (SecondaryBar &bar : m_secondaryBars) {
        applyIndicatorsTo(bar.volume, bar.bluetooth, bar.network);
        layoutSecondaryBar(bar);
    }
}

void MenuBarWindow::setDeviceUsage(std::unique_ptr<DeviceUsage> usage)
{
    m_deviceUsageChanged.reset();
    m_deviceUsage = std::move(usage);
    const auto update = [this] {
        const DeviceUsage *usage = m_deviceUsage.get();
        m_control->setIndicatorColor(usage && usage->camera()            ? std::optional<ui::Color>(ui::accent::green)
                                     : usage && usage->microphone()    ? std::optional<ui::Color>(ui::accent::orange)
                                     : usage && usage->systemAudio()   ? std::optional<ui::Color>(ui::accent::purple)
                                                                       : std::nullopt);
        layoutRow();
    };
    if (m_deviceUsage)
        m_deviceUsageChanged = m_deviceUsage->usesChanged.connect(update);
    update();
}

void MenuBarWindow::setRecording(bool recording)
{
    m_recording->setVisible(recording);
    layoutRow();
}

void MenuBarWindow::setAgentControl(bool active)
{
    m_agentControl->setVisible(active);
    layoutRow();
}

void MenuBarWindow::layoutRow()
{
    if (!m_clock)
        return;
    const auto preferred = [](ui::View *view, double width) {
        ui::LayoutHints hints;
        hints.preferredWidth = width;
        hints.fillHeight = true;
        if (view->layoutHints().preferredWidth != width || !view->layoutHints().fillHeight)
            view->setLayoutHints(hints);
    };
    preferred(m_recording, m_recording->preferredWidth());
    preferred(m_agentControl, m_agentControl->preferredWidth());
    m_statusItems->setVisible(m_statusItems->count() > 0);
    preferred(m_statusItems, m_statusItems->preferredWidth());
    m_tray->setVisible(m_tray->count() > 0);
    preferred(m_tray, m_tray->preferredWidth());
    for (StatusIcon *icon : {m_volume, m_bluetooth, m_network, m_battery, m_control})
        preferred(icon, icon->preferredWidth());
    preferred(m_clock, m_clock->preferredWidth());
    m_root->requestLayout();
}

void MenuBarWindow::updateClock()
{
    const auto now = std::chrono::system_clock::now();
    const int64_t seconds = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    const base::Locale locale(m_menuBar->timeLocale());
    m_clockText =
            locale.toString(base::DateTime::fromSecondsSinceEpoch(seconds), m_menuBar->timeFormat());
    m_clock->setText(m_clockText);
    for (SecondaryBar &bar : m_secondaryBars) {
        if (bar.clock)
            bar.clock->setText(m_clockText);
    }
    armClock();
}

void MenuBarWindow::armClock()
{
    if (m_clockFd < 0)
        return;
    timespec now {};
    clock_gettime(CLOCK_REALTIME, &now);
    const time_t period = clock_format::showsSeconds(m_menuBar->timeFormat()) ? 1 : 60;
    itimerspec spec {};
    spec.it_value.tv_sec = (now.tv_sec / period + 1) * period;
    timerfd_settime(m_clockFd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &spec, nullptr);
}

void MenuBarWindow::addPanels(MenuBarPanels *panels)
{
    if (!panels || std::find(m_panels.begin(), m_panels.end(), panels) != m_panels.end())
        return;
    m_panels.push_back(panels);
    m_panelSubscriptions.push_back(panels->panelsChanged.connect([this] { updateChecked(); }));
    updateChecked();
}

void MenuBarWindow::removePanels(MenuBarPanels *panels)
{
    const auto it = std::find(m_panels.begin(), m_panels.end(), panels);
    if (it == m_panels.end())
        return;
    m_panelSubscriptions.erase(m_panelSubscriptions.begin() + (it - m_panels.begin()));
    m_panels.erase(it);
    updateChecked();
}

MenuBarPanels *MenuBarWindow::panelsFor(Panel panel) const
{
    for (MenuBarPanels *panels : m_panels) {
        if (panels->hasPanel(panel))
            return panels;
    }
    return nullptr;
}

BarItem *MenuBarWindow::itemFor(Panel panel) const
{
    switch (panel) {
    case Panel::ControlCenter:
        return m_control;
    case Panel::Network:
        return m_network;
    case Panel::Bluetooth:
        return m_bluetooth;
    case Panel::Volume:
        return m_volume;
    case Panel::Battery:
        return m_battery;
    case Panel::NotificationCenter:
        return m_clock;
    }
    return nullptr;
}

void MenuBarWindow::updateChecked()
{
    const bool onPrimary = !m_panelBar || m_panelBar == m_window.get();
    for (Panel panel : {Panel::ControlCenter, Panel::Network, Panel::Bluetooth, Panel::Volume, Panel::Battery,
                        Panel::NotificationCenter}) {
        MenuBarPanels *panels = panelsFor(panel);
        const bool isOpen = panels && panels->isOpen(panel);
        const bool level = (panel == Panel::Volume && m_levelItem == Item::Sound)
                || (panel == Panel::ControlCenter && m_levelItem == Item::ControlCenter);
        itemFor(panel)->setChecked(level || (isOpen && onPrimary));
        for (SecondaryBar &bar : m_secondaryBars) {
            BarItem *item = panel == Panel::ControlCenter      ? static_cast<BarItem *>(bar.control)
                    : panel == Panel::Network                  ? static_cast<BarItem *>(bar.network)
                    : panel == Panel::Bluetooth                ? static_cast<BarItem *>(bar.bluetooth)
                    : panel == Panel::Volume                   ? static_cast<BarItem *>(bar.volume)
                    : panel == Panel::Battery                  ? static_cast<BarItem *>(bar.battery)
                    : panel == Panel::NotificationCenter       ? static_cast<BarItem *>(bar.clock)
                                                               : nullptr;
            if (item)
                item->setChecked(isOpen && bar.window.get() == m_panelBar);
        }
    }
}

void MenuBarWindow::setLevelPopup(MenuBarLevelPopup *popup)
{
    if (popup == m_levelPopup)
        return;
    if (m_levelPopup)
        m_levelPopup->setBarItems(nullptr);
    m_levelPopup = popup;
    if (m_levelPopup)
        m_levelPopup->setBarItems(this);
}

std::optional<base::Rect> MenuBarWindow::levelAnchor(Item item) const
{
    const StatusIcon *icon = item == Item::Sound ? m_volume : m_control;
    if (!icon || !icon->isVisible() || icon->geometry().width <= 0)
        return std::nullopt;
    const ui::PointF origin = icon->mapToWindow({0, 0});
    return base::Rect(int(std::lround(origin.x)), int(std::lround(origin.y)),
                      int(std::lround(icon->geometry().width)), int(std::lround(icon->geometry().height)));
}

bool MenuBarWindow::showsLevelControls(Level level) const
{
    const auto open = [this](Panel panel) {
        const MenuBarPanels *panels = panelsFor(panel);
        return panels && panels->isOpen(panel);
    };
    return open(Panel::ControlCenter) || (level == Level::Volume && open(Panel::Volume));
}

void MenuBarWindow::showLevel(std::optional<Item> item)
{
    if (item == m_levelItem)
        return;
    m_levelItem = item;
    updateChecked();
}

void MenuBarWindow::togglePanelOn(Panel panel, ShellWindow *bar, BarItem *item)
{
    MenuBarPanels *panels = panelsFor(panel);
    if (!panels || !bar || !item)
        return;
    const bool wasOpen = panels->isOpen(panel) && (m_panelBar == bar || (!m_panelBar && bar == m_window.get()));
    closePopups();
    if (wasOpen)
        return;
    m_panelBar = bar;
    const ui::PointF origin = item->mapToWindow({0, 0});
    const base::Rect anchor(int(std::lround(origin.x)), int(std::lround(origin.y)),
                            int(std::lround(item->geometry().width)), int(std::lround(item->geometry().height)));
    panels->openPanel(panel, bar, anchor);
}

void MenuBarWindow::togglePanel(Panel panel)
{
    togglePanelOn(panel, m_window.get(), itemFor(panel));
}

void MenuBarWindow::closePanels()
{
    m_panelBar = nullptr;
    for (MenuBarPanels *panels : m_panels)
        panels->closePanels();
}

void MenuBarWindow::toggleControlMenu(StatusIcon *icon, MenuBar::Control control, ShellWindow *bar)
{
    const bool wasOpen = m_controlMenu && m_controlMenu->isOpen() && m_controlMenuIcon == icon;
    closePopups();
    if (wasOpen)
        return;

    // The previous menu goes on the next loop turn: it may be closing.
    if (m_controlMenu) {
        m_controlMenu->onClosed = nullptr;
        core::mainLoop()->post([menu = std::shared_ptr<ui::Menu>(std::move(m_controlMenu))] {});
    }
    m_controlMenu = std::make_unique<ui::Menu>();
    ui::Menu &menu = *m_controlMenu;
    if (control == MenuBar::Control::Battery) {
        Battery &battery = m_menuBar->battery();
        const size_t percentage = menu.addItem(tr("Show Percentage"),
                                               [&battery] { battery.setShowPercentage(!battery.showPercentage()); });
        menu.setItemChecked(percentage, battery.showPercentage());
        menu.addSeparator();
    }
    menu.addItem(tr("Remove"), [menuBar = m_menuBar.get(), control] { menuBar->setControlShown(control, false); });
    menu.onClosed = [this] {
        if (StatusIcon *icon = std::exchange(m_controlMenuIcon, nullptr))
            icon->setContextMenuPressed(false);
    };

    m_controlMenuIcon = icon;
    icon->setContextMenuPressed(true);
    menu.setAvailableGeometry(availableGeometryFor(bar ? bar : m_window.get()));
    menu.popupAt(icon->window(), icon->mapToWindow({icon->leftInset(), icon->geometry().height + kMenuGap}));
}

void MenuBarWindow::closeControlMenu()
{
    if (m_controlMenu && m_controlMenu->isOpen())
        m_controlMenu->close();
}

void MenuBarWindow::closePopups()
{
    if (m_levelPopup)
        m_levelPopup->dismiss();
    closePanels();
    closeControlMenu();
    if (m_appMenus)
        m_appMenus->closeMenu();
    for (SecondaryBar &bar : m_secondaryBars) {
        if (bar.appMenus)
            bar.appMenus->closeMenu();
    }
    m_tray->closeMenu();
}

MenuBarAppMenusHost MenuBarWindow::appMenusHostFor(ShellWindow *bar)
{
    MenuBarAppMenusHost host;
    host.bar = this;
    host.menuBar = m_menuBar.get();
    host.closePanels = [this] {
        closePanels();
        closeControlMenu();
    };
    host.closeTrayMenu = [this] { m_tray->closeMenu(); };
    host.availableGeometry = [this, bar] { return availableGeometryFor(bar); };
    return host;
}

MenuBarAppMenusHost MenuBarWindow::appMenusHost()
{
    return appMenusHostFor(m_window.get());
}

void MenuBarWindow::setSecondaryAppMenusFactory(
        std::function<std::unique_ptr<MenuBarAppMenus>(MenuBarAppMenusHost)> factory)
{
    m_secondaryAppMenusFactory = std::move(factory);
    for (SecondaryBar &bar : m_secondaryBars) {
        if (!bar.menuSlot)
            continue;
        if (bar.appMenus) {
            bar.appMenus->closeMenu();
            bar.appMenus->setVisible(false);
            std::shared_ptr<ui::View> retired(bar.menuSlot->takeChild(bar.appMenus));
            core::mainLoop()->post([retired] {});
            bar.appMenus = nullptr;
        }
        if (m_secondaryAppMenusFactory) {
            if (auto appMenus = m_secondaryAppMenusFactory(appMenusHostFor(bar.window.get()))) {
                bar.appMenus = appMenus.get();
                bar.menuSlot->addChild(std::move(appMenus));
                bar.appMenus->barChanged();
                bar.menuSlot->requestLayout();
            }
        }
    }
}

void MenuBarWindow::setAppMenus(std::unique_ptr<MenuBarAppMenus> appMenus)
{
    if (m_appMenus) {
        m_appMenus->closeMenu();
        m_appMenus->setVisible(false);
        std::shared_ptr<ui::View> retired(m_menuSlot->takeChild(m_appMenus));
        core::mainLoop()->post([retired] {});
        m_appMenus = nullptr;
    }
    if (!appMenus)
        return;
    m_appMenus = appMenus.get();
    m_menuSlot->addChild(std::move(appMenus));
    m_appMenus->barChanged();
    m_menuSlot->requestLayout();
}

ui::RectF MenuBarWindow::availableGeometryFor(const ShellWindow *bar) const
{
    const Shell::Output *output = bar ? m_shell->output(bar->outputName()) : nullptr;
    if (!output)
        return {};
    // The bar spans the whole output width, so only a top or bottom dock limits its menus.
    const base::Rect area = m_shell->workArea(*output);
    const base::Rect bounds = output->bounds;
    const base::Point origin = bar->geometry().topLeft();
    return {double(bounds.x() - origin.x()), double(area.y() - origin.y()), double(bounds.width()),
            double(area.height())};
}

ui::RectF MenuBarWindow::availableGeometry() const
{
    return availableGeometryFor(m_window.get());
}

} // namespace cutefish::shell
