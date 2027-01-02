// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/dock/dock_window.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

#include "base/dbus.h"
#include "base/i18n.h"
#include "core/main_loop.h"
#include "input/drag.h"
#include "input/seat.h"
#include "render/renderer.h"
#include "shell/common/application_badges.h"
#include "shell/common/task_manager.h"
#include "shell/common/task_windows.h"
#include "shell/dock/dock.h"
#include "shell/dock/dock_icon.h"
#include "shell/dock/dock_presentation.h"
#include "shell/dock/dock_status.h"
#include "shell/dock/dock_tooltip.h"
#include "shell/menubar/menu_bar.h"
#include "shell/menubar/menu_bar_panels.h"
#include "shell/menubar/menu_bar_window.h"
#include "shell/menubar/status_icon.h"
#include "shell/menubar/status_items_view.h"
#include "shell/menubar/system_tray_view.h"
#include "wm/status_items.h"
#include "shell/shell_data.h"
#include "shell/shell_style.h"
#include "shell/shell_window.h"
#include "toolkit/compositor_colors.h"
#include "ui/application.h"
#include "ui/embedded_window.h"
#include "ui/event.h"
#include "ui/frame_client.h"
#include "ui/menu.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "wm/window.h"
#include "wm/window_manager.h"

using cutefish::i18n::tr;

namespace cutefish::shell {

namespace {

constexpr double kPace[] = {0.000, 0.048, 0.116, 0.174, 0.249, 0.314, 0.361,
                            0.398, 0.435, 0.469, 0.500, 0.587, 0.630, 0.666,
                            0.701, 0.739, 0.781, 0.827, 0.879, 0.931, 1.000};

constexpr double kOpaqueLightShade = 1.06;
constexpr double kOpaqueBlurSigma = 30;
constexpr double kOpaqueTintAlpha = 0.7;

double glassAmount(double tint)
{
    const int last = int(std::size(kPace)) - 1;
    const double x = std::clamp(tint, 0.0, 1.0) * last;
    const int i = std::min(int(std::floor(x)), last - 1);
    return kPace[i] + (x - i) * (kPace[i + 1] - kPace[i]);
}

double glassBlend(double amount, double clearValue, double defaultValue, double tintedValue)
{
    const double d0 = 2.0 * (defaultValue - clearValue);
    const double d1 = 2.0 * (tintedValue - defaultValue);
    const double middle = d0 * d1 > 0 ? 2.0 * d0 * d1 / (d0 + d1) : 0.0;
    const bool upper = amount > 0.5;
    const double t = upper ? 2.0 * amount - 1.0 : 2.0 * amount;
    const double y0 = upper ? defaultValue : clearValue;
    const double y1 = upper ? tintedValue : defaultValue;
    const double m0 = 0.5 * (upper ? middle : d0);
    const double m1 = 0.5 * (upper ? d1 : middle);
    const double t2 = t * t;
    const double t3 = t2 * t;
    return (2.0 * t3 - 3.0 * t2 + 1.0) * y0 + (t3 - 2.0 * t2 + t) * m0
            + (3.0 * t2 - 2.0 * t3) * y1 + (t3 - t2) * m1;
}

// The fewest logical pixels that are also whole device pixels at `scale`,
// up to 8; 1 at a scale with none.
int deviceStep(double scale)
{
    for (int step = 1; step <= 8; ++step) {
        if (std::abs(step * scale - std::round(step * scale)) < 1e-6)
            return step;
    }
    return 1;
}

base::Region roundedRegion(const base::Rect &rect, double radius)
{
    base::Region region;
    const int height = rect.height();
    radius = std::min(radius, std::min(rect.width(), rect.height()) / 2.0);
    for (int y = 0; y < height; ++y) {
        const double centre = y + 0.5;
        double inset = 0;
        const double dy = centre < radius ? radius - centre
                : centre > height - radius ? centre - (height - radius)
                                           : 0;
        if (dy > 0)
            inset = radius - std::sqrt(std::max(0.0, radius * radius - dy * dy));
        const int left = int(std::lround(inset));
        if (rect.width() - 2 * left > 0)
            region |= base::Rect(rect.x() + left, rect.y() + y, rect.width() - 2 * left, 1);
    }
    return region;
}

} // namespace

class DockWindow::MagnificationFrames final : public ui::FrameClient
{
public:
    explicit MagnificationFrames(DockWindow *dock)
        : FrameClient(dock->m_window->window())
        , m_dock(dock)
    {
    }

    void start()
    {
        if (!isTicking())
            startTicking();
    }

protected:
    void tick(uint64_t frameTimeNs) override
    {
        if (!m_dock->stepMagnification(double(frameTimeNs) / 1e6))
            stopTicking();
    }

private:
    DockWindow *m_dock;
};

class DockWindow::Panel final : public ui::View
{
public:
    explicit Panel(DockWindow *dock)
        : m_dock(dock)
    {
        setTracksHover(true);
    }

protected:
    void hoverChanged() override
    {
        if (!isHovered()) {
            m_dock->hideTooltip();
            m_dock->pointerLeft();
        }
    }

    void hoverMove(const ui::PointerEvent &event) override { m_dock->pointerMoved(event); }

    void layout() override
    {
        if (m_dock->m_glassDark != ui::Theme::current().darkMode
            || m_dock->m_glassOpaque != render::opaqueBackdrop().has_value())
            m_dock->updateGlass();
    }

    void paint(ui::Painter &painter) override
    {
        const ui::Color line = ui::color(toolkit::CompositorColor::DockDivider);
        const base::Rect panel = m_dock->panelRect();
        const auto draw = [&](const base::RectF &rect, double opacity) {
            if (rect.isEmpty() || opacity <= 0)
                return;
            ui::Color color = line;
            color.a = uint8_t(std::lround(255 * opacity));
            painter.drawRoundedRect({panel.x() + rect.x(), panel.y() + rect.y(), rect.width(),
                                     rect.height()},
                                    {0, 0, ui::Corners::Circular}, color);
        };
        draw(m_dock->divider(), 0.8);
        draw(m_dock->trailingDivider(), m_dock->m_trailingOpacity);
    }

    bool canDrop(const ui::DropOffer &) const override { return true; }

    void dragEnter(const ui::DragEvent &event) override
    {
        m_dock->dropEnter(event.offer, event.position);
    }

    uint32_t dragUpdate(const ui::DragEvent &event) override
    {
        return m_dock->dropMove(event.position);
    }

    void dragLeave() override { m_dock->dropLeave(); }

    uint32_t drop(const ui::DragEvent &event) override { return m_dock->dropAt(event.position); }

private:
    DockWindow *m_dock;
};

void DockWindow::callLaunchpad(base::dbus::Connection *bus, const char *method)
{
    if (!bus)
        return;
    bus->send(bus->newMethodCall("org.cutefish.Launchpad", "/Launchpad", "org.cutefish.Launchpad",
                                 method));
}

DockWindow::DockWindow(Shell *shell, std::unique_ptr<Dock> dock)
    : m_shell(shell)
    , m_dock(std::move(dock))
    , m_initialIconsWait(core::mainLoop())
    , m_raiseTimer(core::mainLoop())
    , m_reorderTimer(core::mainLoop())
    , m_tooltipHide(core::mainLoop())
    , m_dockMenuWait(core::mainLoop())
    , m_strutSettle(core::mainLoop())
{
    m_window = std::make_unique<ShellWindow>(shell, wm::WindowRole::Dock);
    m_window->setFocusPolicy(wm::FocusPolicy::NoFocus);
    auto panel = std::make_unique<Panel>(this);
    m_panel = panel.get();
    m_window->setContentView(std::move(panel));
    m_window->onFrameProduced = [this] {
        handOffLanded();
        if (std::exchange(m_releaseReturn, false))
            m_shell->seat()->drag()->releaseReturn();
    };

    ui::Window *window = m_window->window();
    m_applications = std::make_unique<DockPresentation>(window);
    m_minimized = std::make_unique<DockPresentation>(window);
    m_applications->setOpensForNewIcons(true);
    m_applications->onChanged = [this] { layoutItems(); };
    m_minimized->onChanged = [this] { layoutItems(); };
    m_magnificationFrames = std::make_unique<MagnificationFrames>(this);

    m_tooltip = std::make_unique<DockTooltip>(this, shell);
    m_trash = m_panel->addChild<DockIcon>(this, DockIcon::Kind::Trash);
    m_trash->setToolTip(tr("Trash"));
    m_status = m_panel->addChild<DockStatus>();
    m_status->setName("status");
    m_status->setVisible(false);
    m_status->onWidthChanged = [this] { resize(false); };

    // A file on a hung mount never loads, and must not keep the dock away.
    m_initialIconsWait.setSingleShot(true);
    m_initialIconsWait.setInterval(std::chrono::milliseconds(500));
    m_initialIconsWait.onTimeout = [this] {
        m_initialIconsReady = true;
        resize(false);
    };
    m_tooltipHide.setSingleShot(true);
    m_tooltipHide.setInterval(std::chrono::milliseconds(150));
    m_tooltipHide.onTimeout = [this] { hideTooltip(); };
    m_dockMenuWait.setSingleShot(true);
    m_dockMenuWait.setInterval(std::chrono::milliseconds(150));
    m_strutSettle.setSingleShot(true);
    m_strutSettle.setInterval(std::chrono::milliseconds(200));
    m_strutSettle.onTimeout = [this] { updateStrut(); };
    m_raiseTimer.setSingleShot(true);
    m_raiseTimer.setInterval(std::chrono::milliseconds(300));
    m_raiseTimer.onTimeout = [this] {
        if (m_drop.hovered && m_drop.hovered->kind() == DockIcon::Kind::Application)
            m_dock->applications().raiseWindow(m_drop.hovered->key());
    };
    m_reorderTimer.setSingleShot(true);
    m_reorderTimer.setInterval(std::chrono::milliseconds(90));
    m_reorderTimer.onTimeout = [this] {
        // Wait out the previous swap's animation, or the sliding thumbnails
        // each claim the drag and it bounces.
        if (m_minimized->isRunning()) {
            m_reorderTimer.start();
            return;
        }
        reorderMinimized();
    };

    input::DragController *drag = m_shell->seat()->drag();
    m_subscriptions.push_back(drag->started.connect([this] { onDragStarted(); }));
    m_subscriptions.push_back(drag->locationChanged.connect([this](const base::PointF &location) {
        onDragMoved(location);
    }));
    m_subscriptions.push_back(drag->released.connect([this] {
        if (m_drag && m_drag->started)
            m_drag->removeOnDrop = m_drag->removes;
    }));
    m_subscriptions.push_back(drag->ended.connect([this] { onDragEnded(); }));
    m_subscriptions.push_back(drag->returned.connect([this] {
        if (!m_drag || !m_drag->returning)
            return;
        finishIconDrag();
        m_releaseReturn = true;
        m_panel->requestPaint();
    }));

    DockModel &applications = m_dock->applications();
    base::dbus::Connection *bus = m_shell->bus();
    applications.hideLaunchpad = [bus] { callLaunchpad(bus, "hide"); };
    applications.toggleLaunchpad = [bus] { callLaunchpad(bus, "toggle"); };
    applications.launched = [this](const std::string &id) {
        if (DockIcon *icon = applicationIcon(id))
            icon->bounce();
    };
    m_dock->minimizedWindows().hideLaunchpad = [bus] { callLaunchpad(bus, "hide"); };
    // The slot closes gently behind a restore, which follows it.
    m_dock->minimizedWindows().onRestore = [this](uint64_t id) {
        m_minimized->setNextChange(kRestoreCollapseMs);
        beginRestoreSteering(id);
    };
    m_dock->primaryGeometry = [this] { return m_announcedGeometry; };

    const auto changed = [this] {
        rebuild();
        resize(true);
    };
    for (ListModelSignals *model : std::initializer_list<ListModelSignals *> {
                 &applications, &m_dock->minimizedWindows()}) {
        m_subscriptions.push_back(model->rowsInserted.connect([changed](int, int) { changed(); }));
        m_subscriptions.push_back(model->rowsRemoved.connect([changed](int, int) { changed(); }));
        m_subscriptions.push_back(model->rowMoved.connect([changed](int, int) { changed(); }));
        m_subscriptions.push_back(model->dataChanged.connect([this](int, int) {
            rebuild();
            m_panel->requestPaint();
        }));
        m_subscriptions.push_back(model->modelReset.connect(changed));
    }
    m_subscriptions.push_back(applications.sectionsChanged.connect(changed));
    m_subscriptions.push_back(m_shell->badges().changed.connect([this] {
        for (const auto &[id, icon] : m_applicationIcons)
            icon->setCount(m_shell->badges().count(id));
    }));
    m_initialItemsReady = applications.isLoaded();
    m_subscriptions.push_back(applications.loaded.connect([this] {
        m_initialItemsReady = true;
        rebuild();
        resize(false);
    }));
    DockSettings &settings = m_dock->settings();
    m_subscriptions.push_back(settings.ready.connect([this] { resize(false); }));
    m_subscriptions.push_back(settings.iconSizeChanged.connect([this] {
        resize(false);
        m_strutSettle.start();
    }));
    m_subscriptions.push_back(settings.directionChanged.connect([this] {
        hideTooltip();
        resize(false);
    }));
    m_subscriptions.push_back(settings.visibilityChanged.connect([this] { resize(false); }));
    m_subscriptions.push_back(settings.styleChanged.connect([this] {
        hideTooltip();
        resize(false);
        updateGlass();
    }));
    m_subscriptions.push_back(settings.glassTintChanged.connect([this] { updateGlass(); }));
    m_subscriptions.push_back(m_shell->styleChanged.connect([this] {
        hideTooltip();
        m_status->updateLook();
        resize(false);
        updateGlass();
    }));
    m_subscriptions.push_back(settings.minimizedAreaChanged.connect([this] {
        m_sentTargets.clear();
        updateMinimizeTargets();
    }));
    m_subscriptions.push_back(settings.magnifiedIconSizeChanged.connect([this] {
        resize(false);
        resumeMagnification(false);
    }));
    m_subscriptions.push_back(m_dock->trash().emptyChanged.connect([this] { rebuild(); }));
    m_subscriptions.push_back(ui::Application::instance()->languageChanged.connect([this] { retranslate(); }));
    m_subscriptions.push_back(m_shell->outputsChanged.connect([this] { resize(false); }));
    m_subscriptions.push_back(m_shell->windowManager()->exclusiveZonesChanged.connect([this] {
        if (windowRect(windowThickness()) != m_windowRect)
            resize(false);
    }));

    m_shell->windowManager()->setApplicationQuit([this](wm::Window *window) {
        return m_dock->running().quit(m_shell->tasks().applicationOf(window->id()));
    });

    TaskWindows &windows = m_shell->taskWindows();
    m_subscriptions.push_back(windows.windowAdded.connect([this](uint64_t) {
        updateMinimizeTargets();
    }));
    m_subscriptions.push_back(windows.windowChanged.connect([this](uint64_t, uint32_t changes) {
        if (changes & (kGeometryChange | kStateChange | kSkipTaskbarChange))
            updateMinimizeTargets();
    }));
    m_subscriptions.push_back(windows.windowRemoved.connect([this](uint64_t id) {
        m_sentTargets.erase(id);
    }));
    m_subscriptions.push_back(windows.restoreFinished.connect([this](uint64_t id) {
        m_restoring.erase(id);
    }));
    m_subscriptions.push_back(windows.minimizeLanded.connect([this](uint64_t id) {
        // The model reveals the thumbnail; the window manager stops drawing
        // the window once a frame with it is composed.
        if (std::find(m_landed.begin(), m_landed.end(), id) == m_landed.end())
            m_landed.push_back(id);
        m_window->window()->contentView()->requestPaint();
    }));

    rebuild();
    resize(false);
}

DockWindow::~DockWindow()
{
    *m_alive = false;
    m_barShown.reset();
    m_statusItemsCommitted.reset();
    if (m_hostingStatusItems) {
        if (m_status)
            m_status->setStatusItemsActive(false);
        if (wm::StatusItems *items = m_shell->windowManager() ? m_shell->windowManager()->statusItems() : nullptr) {
            if (m_window && items->barSurface() == m_window->surface())
                items->setBar(nullptr, nullptr);
        }
        m_hostingStatusItems = false;
    }
    m_dock->minimizedWindows().onRestore = nullptr;
    m_restoring.clear();
    m_shell->windowManager()->setApplicationQuit({});
    m_workAreaRetry.reset();
    m_subscriptions.clear();
    m_retired.clear();
    m_dock->primaryGeometry = nullptr;
    if (m_controlMenu) {
        m_controlMenu->onClosed = nullptr;
        m_controlMenu->close();
    }
    m_controlMenu.reset();
    m_controlMenuIcon = nullptr;
    m_statusMenu.reset();
    m_menu.reset();
    m_tooltip.reset();
    m_magnificationFrames.reset();
    m_applications.reset();
    m_minimized.reset();
    m_window.reset();
    m_dock.reset();
}

void DockWindow::setStatusSources(MenuBarWindow *bar, MenuBarIndicators *indicators)
{
    if (m_menuBarWindow && m_hostingStatusItems) {
        m_status->setStatusItemsActive(false);
        m_menuBarWindow->hostStatusItems();
        m_hostingStatusItems = false;
    }
    m_statusItemsCommitted.reset();
    m_menuBarWindow = bar;
    m_menuBar = bar ? &bar->menuBar() : nullptr;
    m_barShown.reset();
    if (m_menuBar) {
        m_barShown = m_menuBar->barShownChanged.connect([this] {
            closeStatusMenus();
            m_status->updateLook();
            resize(false);
            updateStatusItemsHost();
        });
    }
    m_status->onPanelRequested = [this](MenuBarPanels::Panel panel, ui::View *item) {
        if (!m_menuBarWindow || !item)
            return;
        closeStatusMenus();
        const ui::PointF origin = item->mapToWindow({0, 0});
        const base::Rect anchor(int(std::lround(m_windowRect.x() + origin.x)),
                                int(std::lround(m_windowRect.y() + origin.y)),
                                int(std::lround(item->geometry().width)),
                                int(std::lround(item->geometry().height)));
        m_menuBarWindow->togglePanelFromDock(panel, anchor);
    };
    m_status->onUserMenuRequested = [this](StatusIcon *icon) { showUserMenu(icon); };
    m_status->onControlMenuRequested = [this](StatusIcon *icon, MenuBar::Control control) {
        showControlMenu(icon, control);
    };
    m_status->setMenuBar(m_menuBar);
    m_status->setIndicators(indicators);
    m_status->setStatusItems(bar && m_shell->windowManager() ? m_shell->windowManager()->statusItems() : nullptr);
    if (bar) {
        SystemTrayView::Host trayHost;
        trayHost.closePanels = [this] {
            if (m_menuBarWindow)
                m_menuBarWindow->closePanels();
        };
        trayHost.closeAppMenus = [this] {
            if (m_menuBarWindow)
                m_menuBarWindow->closePopups();
        };
        trayHost.closePopups = [this] {
            closeStatusMenus();
            if (m_menuBarWindow)
                m_menuBarWindow->closePopups();
        };
        trayHost.availableGeometry = [this] { return statusMenuArea(); };
        trayHost.origin = [this] {
            const base::Rect geometry = m_window ? m_window->geometry() : m_windowRect;
            return ui::PointF {double(geometry.x()), double(geometry.y())};
        };
        trayHost.shortcutText = [this](const std::string &key, uint32_t modifiers) {
            return m_shell->shortcutText(key, modifiers, false);
        };
        m_status->setTray(&m_menuBar->systemTray(), std::move(trayHost));
        if (wm::StatusItems *items = m_shell->windowManager() ? m_shell->windowManager()->statusItems() : nullptr) {
            m_statusItemsCommitted = items->committed.connect([this] {
                if (m_hostingStatusItems && m_window)
                    m_window->requestFrame();
            });
        }
    } else {
        m_status->setTray(nullptr, SystemTrayView::Host {});
    }
    updateStatusItemsHost();
    resize(false);
}

void DockWindow::updateStatusItemsHost()
{
    wm::StatusItems *items = m_shell->windowManager() ? m_shell->windowManager()->statusItems() : nullptr;
    if (!items || !m_menuBarWindow)
        return;
    const bool host = statusShown();
    if (host == m_hostingStatusItems) {
        if (host) {
            const base::Rect geometry = m_windowRect.isEmpty() ? m_window->geometry() : m_windowRect;
            items->setBarOrigin(geometry.topLeft());
            items->setLimits(MenuBarWindow::kHeight, std::max(MenuBarWindow::kHeight, geometry.width() / 3));
            items->setAppearance(m_status->lightContents(), m_status->textColor().argb());
        }
        return;
    }
    if (host) {
        m_menuBarWindow->releaseStatusItems();
        items->setBar(m_window->surface(), m_window->shellSurface());
        const base::Rect geometry = m_windowRect.isEmpty() ? m_window->geometry() : m_windowRect;
        items->setBarOrigin(geometry.topLeft());
        items->setLimits(MenuBarWindow::kHeight, std::max(MenuBarWindow::kHeight, geometry.width() / 3));
        items->setAppearance(m_status->lightContents(), m_status->textColor().argb());
        m_status->setStatusItemsActive(true);
        m_hostingStatusItems = true;
    } else {
        m_status->setStatusItemsActive(false);
        m_menuBarWindow->hostStatusItems();
        m_hostingStatusItems = false;
    }
}

bool DockWindow::statusShown() const
{
    return m_status && m_menuBar && !m_menuBar->isBarShown()
            && m_dock->settings().direction() == DockSettings::Bottom;
}

ui::RectF DockWindow::statusMenuArea() const
{
    const Shell::Output *output = m_shell->output({});
    if (!output)
        return {};
    const base::Rect area = m_shell->workArea(*output);
    const base::Point origin = m_windowRect.topLeft();
    return {double(area.x() - origin.x()), double(area.y() - origin.y()), double(area.width()),
            double(area.height())};
}

void DockWindow::closeStatusMenus()
{
    if (m_controlMenu && m_controlMenu->isOpen())
        m_controlMenu->close();
    if (m_controlMenuIcon) {
        m_controlMenuIcon->setContextMenuPressed(false);
        m_controlMenuIcon = nullptr;
    }
    if (m_statusMenu && m_statusMenu->isOpen())
        m_statusMenu->close();
    if (m_status)
        m_status->closeMenus();
}

void DockWindow::showControlMenu(StatusIcon *icon, MenuBar::Control control)
{
    if (!icon || !m_menuBar)
        return;
    const bool wasOpen = m_controlMenu && m_controlMenu->isOpen() && m_controlMenuIcon == icon;
    if (wasOpen) {
        m_controlMenu->close();
        return;
    }
    closeStatusMenus();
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
    menu.addItem(tr("Remove"), [menuBar = m_menuBar, control] { menuBar->setControlShown(control, false); });
    menu.onClosed = [this] {
        if (StatusIcon *icon = std::exchange(m_controlMenuIcon, nullptr))
            icon->setContextMenuPressed(false);
    };
    m_controlMenuIcon = icon;
    icon->setContextMenuPressed(true);
    menu.setAvailableGeometry(statusMenuArea());
    menu.popupAt(icon->window(), icon->mapToWindow({icon->leftInset(), icon->geometry().height + 6}));
}

void DockWindow::showUserMenu(StatusIcon *icon)
{
    if (!icon || !m_menuBar)
        return;
    if (m_statusMenu && m_statusMenu->isOpen()) {
        m_statusMenu->close();
        return;
    }
    closeStatusMenus();
    if (m_statusMenu) {
        m_statusMenu->onClosed = nullptr;
        core::mainLoop()->post([menu = std::shared_ptr<ui::Menu>(std::move(m_statusMenu))] {});
    }
    m_statusMenu = std::make_unique<ui::Menu>();
    ui::Menu &menu = *m_statusMenu;
    Shell *shell = m_shell;
    menu.addItem(tr("About"), [shell] { shell->openSettings({"-m", "about"}); });
    menu.addItem(tr("Settings"), [shell] { shell->openSettings(); });
    menu.addSeparator();
    PowerActions *power = &m_menuBar->powerActions();
    menu.addItem(tr("Suspend"), [power] { power->suspend(); });
    menu.addItem(tr("Restart"), [power] { power->request(PowerActions::Reboot); });
    menu.addItem(tr("Shutdown"), [power] { power->request(PowerActions::Shutdown); });
    menu.addSeparator();
    menu.addItem(tr("Lock screen"), [power] { power->lockScreen(); });
    menu.addItem(tr("Log out"), [power] { power->request(PowerActions::Logout); });
    menu.setAvailableGeometry(statusMenuArea());
    menu.popupAt(icon->window(), icon->mapToWindow({icon->leftInset(), icon->geometry().height + 6}));
}

double DockWindow::pixelRatio() const
{
    return m_window->scale();
}

base::Rect DockWindow::primaryGeometry() const
{
    return m_restPanelRect.translated(m_windowRect.topLeft());
}

double DockWindow::cornerRadius() const
{
    const DockSettings &settings = m_dock->settings();
    const bool bottom = settings.direction() == DockSettings::Bottom;
    const double thickness = bottom ? m_restPanelRect.height() : m_restPanelRect.width();
    const bool docked = settings.style() == DockSettings::Docked;
    const double across = thickness > 0 ? thickness : m_metrics.thickness();
    // Docked keeps the floating dock's 20:28.
    if (const std::optional<double> radius = shellStyle().dock.radius)
        return across * *radius * (docked ? 20.0 / 28.0 : 1.0);
    const double baseRadius = docked ? 20.0 : 28.0;
    return across * baseRadius / 86.0;
}

base::Rect DockWindow::windowRect(int thickness) const
{
    const Shell::Output *output = m_shell->output({});
    if (!output)
        return {};
    const base::Rect screen = output->bounds;
    const base::Rect available = m_shell->workArea(*output);
    const DockSettings &settings = m_dock->settings();
    const bool bottom = settings.direction() == DockSettings::Bottom;
    // Whole device steps keep the panel's device pixels whatever the window's
    // size.
    const int step = deviceStep(output->scale);
    const int margins = settings.magnification() ? 0 : edgeGap() / step * step;
    const int length = (bottom ? screen.width() : available.height()) - 2 * margins;
    const int across = windowAcross(thickness);
    switch (settings.direction()) {
    case DockSettings::Left:
        return base::Rect(screen.x(), available.y() + (available.height() - length) / 2, across,
                          length);
    case DockSettings::Right:
        return base::Rect(screen.x() + screen.width() - across,
                          available.y() + (available.height() - length) / 2, across, length);
    case DockSettings::Bottom:
        break;
    }
    return base::Rect(screen.x() + (screen.width() - length) / 2,
                      screen.y() + screen.height() - across, length, across);
}

int DockWindow::windowThickness() const
{
    const DockSettings &settings = m_dock->settings();
    if (!settings.magnification())
        return restWindowThickness();
    const DockMetrics metrics = DockMetrics::forIconSize(windowIconSize());
    const int magnified = metrics.dotAreaSize()
            + DockSettings::scaledMagnifiedSize(metrics.iconSize, DockSettings::kLargestMagnifiedIconSize)
            + std::max(metrics.outerPadding, metrics.bounceHeight());
    return std::max(restWindowThickness(), magnified);
}

int DockWindow::restWindowThickness() const
{
    const DockMetrics metrics = DockMetrics::forIconSize(windowIconSize());
    return metrics.thickness() + metrics.bounceRoom();
}

int DockWindow::windowIconSize() const
{
    return std::max(m_metrics.iconSize, int(std::ceil(m_fromMetrics.iconSize)));
}

int DockWindow::magnifiedIconSize() const
{
    return DockSettings::scaledMagnifiedSize(m_metrics.iconSize,
                                             m_dock->settings().magnifiedIconSize());
}

int DockWindow::magnifiedReach() const
{
    return m_dock->settings().magnification() ? magnifiedIconSize() - m_metrics.iconSize : 0;
}

int DockWindow::windowAcross(int thickness) const
{
    const Shell::Output *output = m_shell->output({});
    const int step = output ? deviceStep(output->scale) : 1;
    return (thickness + edgeGap() + step - 1) / step * step;
}

int DockWindow::edgeGap() const
{
    return m_dock->settings().style() == DockSettings::Docked ? 0 : m_dock->settings().edgeMargins() / 2;
}

render::GlassParams DockWindow::glass() const
{
    const bool dark = ui::Theme::current().darkMode;
    // Rounded to 16 bits a component, then wl_fixed.
    const auto component = [](double v) {
        return glassFixed(std::round(std::clamp(v, 0.0, 1.0) * 65535.0) / 65535.0);
    };
    if (render::opaqueBackdrop()) {
        const ui::Color background = ui::Theme::current().background;
        const double shade = dark ? 1.0 : kOpaqueLightShade;
        render::GlassParams glass = fishuiGlass();
        glass.ignoresOpaqueBackdrop = true;
        glass.blurSigma = glassFixed(kOpaqueBlurSigma);
        glass.displacement = 0;
        glass.chroma = 0;
        glass.saturation = 1;
        glass.rim = glassFixed(1.0);
        glass.tintRed = component(background.r / 255.0 / shade);
        glass.tintGreen = component(background.g / 255.0 / shade);
        glass.tintBlue = component(background.b / 255.0 / shade);
        glass.tintAlpha = component(kOpaqueTintAlpha);
        return glass;
    }
    const double amount = glassAmount(m_dock->settings().glassTint());
    const auto blend = [amount](double clear, double middle, double tinted) {
        return glassBlend(amount, clear, middle, tinted);
    };
    const auto ramp = [&blend](const std::optional<TintRamp> &look, TintRamp builtIn) {
        const TintRamp ends = look.value_or(builtIn);
        return blend(ends.clear, ends.middle, ends.tinted);
    };
    const DockMaterial &material = shellStyle().dock.material;
    render::GlassParams glass = fishuiGlass();
    // The glass blur kernel is 30 device pixels wide; a larger sigma truncates.
    glass.blurSigma = glassFixed(ramp(material.blur, {0.6, 1.0, 8.0}));
    glass.displacement = glassFixed(ramp(material.refraction, {36.0, 36.0, 0.0}));
    glass.chroma = glassFixed(material.chroma.value_or(0));
    glass.saturation = glassFixed(ramp(material.saturation, {1.4, 1.3, 1.0}));
    glass.rim = glassFixed(material.rim.value_or(1.0));
    if (material.rimStyle)
        glass.rimStyle = glassRim(*material.rimStyle);
    if (material.bevel) {
        // The built-in lens keeps its depth a seventh past its bevel.
        glass.bevel = glassFixed(*material.bevel);
        glass.depth = glassFixed(*material.bevel * 16.0 / 14.0);
    }
    if (material.depth)
        glass.depth = glassFixed(*material.depth);
    if (material.profile)
        glass.profile = glassFixed(*material.profile);
    if (const std::optional<std::array<GlassColor, 3>> &ends = dark ? material.tintDark : material.tintLight) {
        // Premultiplied, so a clear end fades the colour with it.
        const GlassColor &clear = (*ends)[0], &middle = (*ends)[1], &tinted = (*ends)[2];
        const double alpha = blend(clear.alpha, middle.alpha, tinted.alpha);
        const auto channel = [&](double GlassColor::*value) {
            if (alpha <= 0)
                return 0.0;
            return blend(clear.*value * clear.alpha, middle.*value * middle.alpha, tinted.*value * tinted.alpha)
                    / alpha;
        };
        glass.tintRed = component(channel(&GlassColor::red));
        glass.tintGreen = component(channel(&GlassColor::green));
        glass.tintBlue = component(channel(&GlassColor::blue));
        glass.tintAlpha = component(alpha);
        return glass;
    }
    const double alpha = dark ? blend(0.12, 0.29, 0.50) : blend(0.16, 0.25, 0.53);
    const double value = (dark ? blend(0.046, 0.110, 0.190) : blend(0.060, 0.150, 0.530)) / alpha;
    glass.tintRed = glass.tintGreen = glass.tintBlue = component(value);
    glass.tintAlpha = component(alpha);
    return glass;
}

std::vector<DockIcon *> DockWindow::icons() const
{
    std::vector<std::pair<double, DockIcon *>> ordered;
    for (const auto &[key, icon] : m_applicationIcons)
        ordered.push_back({icon->geometry().x + icon->geometry().y, icon});
    std::sort(ordered.begin(), ordered.end());
    std::vector<DockIcon *> result;
    for (const auto &[position, icon] : ordered)
        result.push_back(icon);
    std::vector<std::pair<double, DockIcon *>> minimized;
    for (const auto &[id, icon] : m_minimizedIcons)
        minimized.push_back({icon->geometry().x + icon->geometry().y, icon});
    std::sort(minimized.begin(), minimized.end());
    for (const auto &[position, icon] : minimized)
        result.push_back(icon);
    result.push_back(m_trash);
    return result;
}

DockIcon *DockWindow::applicationIcon(const std::string &id) const
{
    const auto it = m_applicationIcons.find(id);
    return it != m_applicationIcons.end() ? it->second : nullptr;
}

DockIcon *DockWindow::minimizedIcon(uint64_t window) const
{
    const auto it = m_minimizedIcons.find(window);
    return it != m_minimizedIcons.end() ? it->second : nullptr;
}

base::Region DockWindow::inputBand(bool tracking) const
{
    base::Rect rect = m_restPanelRect;
    const int reach = tracking ? magnifiedReach() : 0;
    const DockSettings::Direction direction = m_dock->settings().direction();
    const base::Rect gap = direction == DockSettings::Bottom
            ? base::Rect::fromEdges(rect.x(), rect.y() + rect.height() / 2, rect.right(),
                                    m_windowRect.height())
            : direction == DockSettings::Left
            ? base::Rect::fromEdges(0, rect.y(), rect.x() + rect.width() / 2, rect.bottom())
            : base::Rect::fromEdges(rect.x() + rect.width() / 2, rect.y(), m_windowRect.width(),
                                    rect.bottom());
    if (direction == DockSettings::Bottom)
        rect.setTop(rect.top() - reach);
    else if (direction == DockSettings::Left)
        rect.setRight(rect.right() + reach);
    else
        rect.setLeft(rect.left() - reach);
    base::Region band = roundedRegion(rect, cornerRadius()) | gap;
    if (statusShown() && m_status) {
        const ui::RectF status = m_status->geometry();
        const int left = int(std::floor(status.x));
        const int top = int(std::floor(status.y));
        band |= base::Rect(left, top, int(std::ceil(status.x + status.width)) - left,
                           int(std::ceil(status.y + status.height)) - top);
    }
    return band;
}

void DockWindow::updateInputRegion()
{
    if (m_restPanelRect.isEmpty())
        return;
    const base::Region region = inputBand(m_magnifier.isTracking() || m_magnifier.isHeld());
    if (region == m_inputRegion)
        return;
    m_inputRegion = region;
    m_window->setInputRegion(region);
}

DockMagnification DockWindow::magnification(double slotsStart, double slotsEnd) const
{
    if (m_magnifier.amount() <= 0 || m_drawn.iconSize <= 0 || slotsEnd <= slotsStart)
        return {};
    const double size = m_drawn.iconSize;
    const double peak = std::max(size, double(magnifiedIconSize())) / size;
    const double icon = m_metrics.iconSize;
    const double gap = m_drawn.iconGap;
    const double slotPeak = (peak * icon + gap) / (icon + gap);
    const double focus = std::clamp(m_magnifier.focus(), slotsStart, slotsEnd);
    return DockMagnification(focus, m_magnifier.amount(), slotPeak, icon + gap);
}

void DockWindow::pointerMoved(const ui::PointerEvent &event)
{
    if (event.device == ui::PointerDevice::TouchScreen) {
        pointerLeft();
        return;
    }
    const bool bottom = m_dock->settings().direction() == DockSettings::Bottom;
    const double along = bottom ? event.position.x : event.position.y;
    if (!overApplications(along)) {
        pointerLeft();
        return;
    }
    if (m_magnifier.track(along))
        magnificationMoved();
}

void DockWindow::pointerLeft()
{
    if (m_magnifier.leave())
        magnificationMoved();
}

bool DockWindow::overApplications(double along) const
{
    if (m_restPanelRect.isEmpty())
        return false;
    const bool bottom = m_dock->settings().direction() == DockSettings::Bottom;
    const double start = bottom ? m_restPanelRect.x() : m_restPanelRect.y();
    const double end = bottom ? m_restPanelRect.right() : m_restPanelRect.bottom();
    return along >= start && along <= end;
}

void DockWindow::resumeMagnification(bool tracking)
{
    if (!m_magnifier.isEnabled())
        return;
    // A grab may have kept the dock from hearing the pointer leave or come
    // back.
    input::Seat *seat = m_shell->seat();
    const base::PointF location = seat->pointerLocation() - base::PointF(m_windowRect.topLeft());
    const base::Point point(int(std::floor(location.x())), int(std::floor(location.y())));
    const bool bottom = m_dock->settings().direction() == DockSettings::Bottom;
    const double along = bottom ? location.x() : location.y();
    if (!seat->cursorHiddenByTouch() && inputBand(tracking).contains(point)
        && overApplications(along))
        m_magnifier.track(along);
    else
        m_magnifier.leave();
    magnificationMoved();
}

void DockWindow::magnificationMoved()
{
    updateInputRegion();
    m_magnificationFrames->start();
}

bool DockWindow::stepMagnification(double nowMs)
{
    m_magnifier.advance(nowMs);
    layoutItems();
    if (m_magnifier.isMoving())
        return true;
    m_magnifier.stop();
    return false;
}

void DockWindow::prepareMagnification()
{
    const int size = m_dock->settings().magnification() ? magnifiedIconSize() : 0;
    for (const auto &[key, icon] : m_applicationIcons)
        icon->prepareMagnifiedSize(size);
    for (const auto &[id, icon] : m_minimizedIcons)
        icon->prepareMagnifiedSize(size);
    m_trash->prepareMagnifiedSize(size);
}

void DockWindow::updateGlass()
{
    if (m_drawnPanelRect.isEmpty())
        return;
    const double radius = std::min(cornerRadius(),
                                   double(std::min(m_drawnPanelRect.width(), m_drawnPanelRect.height())) / 2);
    const render::GlassParams params = glass();
    base::Rect blur = m_drawnPanelRect;
    if (m_dock->settings().style() == DockSettings::Docked) {
        // Extend past the screen edge so the glass keeps square corners and no
        // rim or bevel along that edge; the surface clips the excess.
        const int extend = int(std::ceil(std::max(radius, double(params.bevel))));
        switch (m_dock->settings().direction()) {
        case DockSettings::Left:
            blur.setLeft(blur.left() - extend);
            break;
        case DockSettings::Right:
            blur.setRight(blur.right() + extend);
            break;
        case DockSettings::Bottom:
            blur.setBottom(blur.bottom() + extend);
            break;
        }
    }
    m_glassDark = ui::Theme::current().darkMode;
    m_glassOpaque = render::opaqueBackdrop().has_value();
    m_window->setBackgroundBlur(blur, int(std::lround(radius)), params);
}

void DockWindow::updateStrut()
{
    const DockSettings &settings = m_dock->settings();
    const Shell::Output *output = m_shell->output({});
    if (!output)
        return;
    const int thickness = m_metrics.thickness() + edgeGap() + 1;
    wm::ScreenEdge edge = wm::ScreenEdge::Bottom;
    switch (settings.direction()) {
    case DockSettings::Left:
        edge = wm::ScreenEdge::Left;
        break;
    case DockSettings::Right:
        edge = wm::ScreenEdge::Right;
        break;
    case DockSettings::Bottom:
        break;
    }
    switch (settings.visibility()) {
    case DockSettings::AlwaysShow:
        m_window->setExclusiveZone(edge, thickness);
        break;
    case DockSettings::IntellHide:
        m_window->setExclusiveZone(edge, thickness, true);
        break;
    case DockSettings::AlwaysHide:
        m_window->setExclusiveZone(edge, 0);
        break;
    }
}

void DockWindow::retranslate()
{
    if (m_menu)
        m_menu->close();
    hideTooltip();
    m_trash->setToolTip(tr("Trash"));
    m_dock->applications().retranslate();
}


} // namespace cutefish::shell
