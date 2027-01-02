// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/controlcenter/control_center.h"

#include <algorithm>
#include <cmath>

#include "base/event_loop.h"
#include "compositor/surface.h"
#include "core/main_loop.h"
#include "shell/controlcenter/control_center_view.h"
#include "shell/controlcenter/level_slider.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/controlcenter/power_dialog.h"
#include "shell/controlcenter/session_services.h"
#include "shell/controlcenter/status_panel.h"
#include "shell/glass_presence.h"
#include "shell/shell_host.h"
#include "shell/shell_style.h"
#include "shell/shell_window.h"
#include "shell/menubar/power_actions.h"
#include "shell/menubar/menu_bar.h"
#include "ui/application.h"
#include "ui/embedded_window.h"
#include "ui/keys.h"
#include "ui/theme.h"
#include "ui/window.h"

namespace cutefish::shell {

static constexpr int kBarHeight = 32;

class ControlCenter::PopupRoot final : public ui::View, public SliderGlassHost
{
public:
    explicit PopupRoot(std::unique_ptr<ui::View> content)
    {
        m_content = content.get();
        addChild(std::move(content));
    }

    ui::View *content() const { return m_content; }

    // Around the content, in the window.
    void setMargins(const ui::Margins &margins)
    {
        if (margins == m_margins)
            return;
        m_margins = margins;
        requestLayout();
    }
    const ui::Margins &margins() const { return m_margins; }
    ui::RectF contentRect() const
    {
        const ui::RectF rect = localRect();
        return {rect.x + m_margins.left, rect.y + m_margins.top, rect.width - m_margins.horizontal(),
                rect.height - m_margins.vertical()};
    }

    std::function<void()> onLayout;
    std::function<void()> onEscape;
    // A press in the margins, where the window holds no content.
    std::function<void()> onPressOutside;
    std::function<void()> onSliderGlassChanged;

    void sliderGlassChanged() override
    {
        if (onSliderGlassChanged)
            onSliderGlassChanged();
    }

    bool acceptsPointer() const override { return bool(onPressOutside); }

protected:
    void layout() override
    {
        m_content->setGeometry(contentRect());
        if (onLayout)
            onLayout();
    }

    void childrenLaidOut() override
    {
        if (onSliderGlassChanged)
            onSliderGlassChanged();
    }

    void pointerPress(const ui::PointerEvent &event) override
    {
        if (onPressOutside && !contentRect().contains(event.position))
            onPressOutside();
    }

    bool keyPress(const ui::KeyEvent &event) override
    {
        if (event.key != ui::key::Escape || !onEscape)
            return false;
        onEscape();
        return true;
    }

private:
    ui::View *m_content;
    ui::Margins m_margins;
};

ControlCenter::ControlCenter(Shell *shell, std::unique_ptr<ControlCenterServices> services,
                             PowerActions *powerActions)
    : m_shell(shell)
    , m_services(std::move(services))
    , m_powerActions(powerActions)
{
    m_subscriptions.push_back(m_services->changed.connect([this] { refresh(); }));
    m_subscriptions.push_back(m_services->vpnFailed.connect(
            [this](const std::string &name, const std::string &message) { vpnFailed.emit(name, message); }));
    if (m_powerActions) {
        m_subscriptions.push_back(m_powerActions->pendingChanged.connect([this] { updatePower(); }));
        m_subscriptions.push_back(m_powerActions->requested.connect([this] { updatePower(); }));
    }
    m_panelRadius = shellStyle().menubarPanel.radius;
    m_centerRadius = shellStyle().controlCenter.radius;
    m_modules = shellStyle().controlCenter.modules;
    m_appearance = shellStyle().controlCenter.appearance;
    m_icons = shellStyle().controlCenter.iconsDirectory;
    m_subscriptions.push_back(m_shell->styleChanged.connect([this] {
        // New corners reach into the panels' contents, modules drawn another
        // way are laid out another way, and another palette or other artwork
        // goes through them all; they open again with them.
        if (shellStyle().menubarPanel.radius != m_panelRadius || shellStyle().controlCenter.radius != m_centerRadius
            || shellStyle().controlCenter.modules != m_modules
            || shellStyle().controlCenter.appearance != m_appearance
            || shellStyle().controlCenter.iconsDirectory != m_icons) {
            m_panelRadius = shellStyle().menubarPanel.radius;
            m_centerRadius = shellStyle().controlCenter.radius;
            m_modules = shellStyle().controlCenter.modules;
            m_appearance = shellStyle().controlCenter.appearance;
            m_icons = shellStyle().controlCenter.iconsDirectory;
            closePanels();
            finishClosing();
            return;
        }
        // A frost that reaches another way needs other room.
        resizeControlCenter();
        for (Panel panel : {Panel::ControlCenter, Panel::Network, Panel::Bluetooth, Panel::Volume, Panel::Battery})
            updateWindow(panel);
        applyPresence(m_open[0]);
        applyPresence(m_closing);
    }));
    m_subscriptions.push_back(m_shell->outputsChanged.connect([this] {
        for (Panel panel : {Panel::Network, Panel::Bluetooth, Panel::Volume, Panel::Battery})
            fitToWorkArea(panel);
        if (m_open[0].pager && m_open[0].pager->detailPage())
            m_open[0].pager->detailPage()->setMaximumHeight(detailMaximumHeight());
    }));
    m_subscriptions.push_back(ui::Application::instance()->languageChanged.connect([this] { retranslate(); }));
    m_audio = audio();
    m_network = network();
    m_bluetooth = bluetooth();
}

ControlCenter::~ControlCenter()
{
    *m_alive = false;
    m_subscriptions.clear();
    m_closing = Open();
    for (Open &open : m_open) {
        open.presence.reset();
        open.window.reset();
    }
    m_powerDialog.reset();
}

std::unique_ptr<ControlCenter> ControlCenter::create(Shell *shell, MenuBar &menuBar,
                                                     NotificationSettings *notifications)
{
    return std::make_unique<ControlCenter>(shell, createSessionServices(shell, menuBar, notifications),
                                           &menuBar.powerActions());
}

size_t ControlCenter::index(Panel panel)
{
    switch (panel) {
    case Panel::ControlCenter:
        return 0;
    case Panel::Network:
        return 1;
    case Panel::Volume:
        return 2;
    case Panel::Battery:
        return 3;
    case Panel::Bluetooth:
        return 4;
    case Panel::NotificationCenter:
        break;
    }
    return 0;
}

bool ControlCenter::hasPanel(Panel panel) const
{
    return panel != Panel::NotificationCenter;
}

bool ControlCenter::isOpen(Panel panel) const
{
    if (!hasPanel(panel))
        return false;
    const Open &open = m_open[index(panel)];
    return open.window && !open.window->isHidden();
}

ControlCenterView *ControlCenter::controlCenterView() const
{
    return m_open[0].controlCenter;
}

ControlCenterPager *ControlCenter::controlCenterPager() const
{
    return m_open[0].pager;
}

StatusPanelView *ControlCenter::statusPanel(Panel panel) const
{
    return hasPanel(panel) ? m_open[index(panel)].panel : nullptr;
}

ui::Window *ControlCenter::popup(Panel panel) const
{
    return hasPanel(panel) ? m_open[index(panel)].window.get() : nullptr;
}

ShellWindow *ControlCenter::popupWindow(Panel panel) const
{
    return hasPanel(panel) ? shellWindow(m_open[index(panel)]) : nullptr;
}

ShellWindow *ControlCenter::shellWindow(const Open &open) const
{
    return open.window ? m_shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(open.window.get()))
                       : nullptr;
}

// `geometry` is in screen coordinates.
static ui::PopupPlacement placementAt(ShellWindow *bar, const base::Rect &geometry)
{
    const base::Point origin = bar->geometry().topLeft();
    ui::PopupPlacement placement;
    placement.anchorRect = {double(geometry.x() - origin.x()), double(geometry.y() - origin.y()), 1, 1};
    placement.anchor = ui::PopupAnchor::TopLeft;
    placement.gravity = ui::PopupAnchor::BottomRight;
    placement.flipX = false;
    placement.flipY = false;
    placement.slide = false;
    return placement;
}

base::Rect ControlCenter::dockPanelGeometry(ShellWindow *bar, const base::Rect &anchor, double width,
                                            double height) const
{
    const Shell::Output *output = m_shell->output(bar ? bar->outputName() : std::string());
    const base::Rect screen = output ? output->bounds : base::Rect(0, 0, 1440, 960);
    const base::Rect area = output ? m_shell->workArea(*output) : screen;
    const int margin = int(panel::kPopupMargin);
    const int w = std::max(1, int(std::lround(width)));
    const int h = std::clamp(int(std::lround(height)), 1, std::max(1, area.height() - margin * 2));
    const int centre = anchor.x() + anchor.width() / 2;
    const int x = std::clamp(centre - w / 2, screen.x() + margin, screen.x() + screen.width() - w - margin);
    const int y = std::max(area.y() + margin, area.y() + area.height() - h - margin);
    return base::Rect(x, y, w, h);
}

base::Rect ControlCenter::panelGeometry(Panel panel, ShellWindow *bar, const base::Rect &anchor) const
{
    const base::Point barOrigin = bar ? bar->geometry().topLeft() : base::Point();
    const base::Point position(barOrigin.x() + anchor.x() + 3, barOrigin.y() + anchor.y() + anchor.height());
    const Shell::Output *output = m_shell->output(bar ? bar->outputName() : std::string());
    const base::Rect screen = output ? output->bounds : base::Rect(0, 0, 1440, 960);
    const int margin = int(panel::kPopupMargin);

    if (panel == Panel::ControlCenter) {
        const base::Rect frame = controlCenterFrame(bar, anchor);
        const ui::Margins margins = frostMargins(bar, frame);
        return frame.adjusted(-int(margins.left), -int(margins.top), int(margins.right), int(margins.bottom));
    }

    const base::Rect area = output ? m_shell->workArea(*output) : screen;
    const int width = int(status_panel::kWidth);
    const int height = std::max(0, area.height() - margin * 2);
    const int x = std::max(area.x() + margin, std::min(position.x(), area.x() + area.width() - width - margin));
    const int y = std::max(area.y() + margin, std::min(position.y() + margin, area.y() + area.height() - height - margin));
    return base::Rect(x, y, width, height);
}

base::Rect ControlCenter::controlCenterFrame(ShellWindow *bar, const base::Rect &anchor) const
{
    const ControlCenterPager *pager = m_open[0].pager;
    if (!pager) {
        return frameOf(bar, anchor,
                       {panel::separateModules() ? ControlCenterView::kSeparateWidth : ControlCenterView::kWidth, 0});
    }
    const double scale = bar ? bar->scale() : 1;
    return frameOf(bar, anchor, {pager->windowWidth(), pager->windowHeight(scale)});
}

base::Rect ControlCenter::frameOf(ShellWindow *bar, const base::Rect &anchor, const ui::SizeF &size) const
{
    const base::Point barOrigin = bar ? bar->geometry().topLeft() : base::Point();
    const Shell::Output *output = m_shell->output(bar ? bar->outputName() : std::string());
    const base::Rect screen = output ? output->bounds : base::Rect(0, 0, 1440, 960);
    // Separate modules keep further from the screen's edge and the bar.
    const ControlCenterView *view = m_open[0].controlCenter;
    const bool separate = view ? view->isSeparate() : panel::separateModules();
    const int margin = int(separate ? panel::kModulesMargin : panel::kPopupMargin);
    const int width = int(size.width);
    const int height = int(size.height);
    const int right = screen.x() + screen.width() - width - margin;
    const int x = std::max(screen.x() + margin, std::min(barOrigin.x() + anchor.x() + 3, right));
    // The bar sits at the top of its own screen, which need not be at y 0.
    return base::Rect(x, screen.y() + kBarHeight + margin, width, height);
}

// The largest whole length up to `length` that is whole device pixels too.
static double wholeAt(double scale, double length)
{
    double whole = std::floor(std::max(0.0, length));
    for (int i = 0; i < 120 && whole > 0 && std::abs(whole * scale - std::round(whole * scale)) > 0.001; ++i)
        --whole;
    return whole;
}

// The frost fades out in the margins, short of the screen's edges; at the top
// it reaches behind the bar.
ui::Margins ControlCenter::frostMargins(ShellWindow *bar, const base::Rect &frame) const
{
    const ControlCenterView *view = m_open[0].controlCenter;
    if (!(view ? view->isSeparate() : panel::separateModules()))
        return {};
    const double spread = panel::moduleBackdrop().auraSpread;
    const Shell::Output *output = m_shell->output(bar ? bar->outputName() : std::string());
    const base::Rect screen = output ? output->bounds : base::Rect(0, 0, 1440, 960);
    const double scale = bar ? bar->scale() : 1;
    const auto room = [&](int toEdge) { return wholeAt(scale, std::min(spread, double(toEdge))); };
    return {room(frame.x() - screen.x()), room(frame.y() - screen.y()),
            room(screen.x() + screen.width() - frame.x() - frame.width()),
            room(screen.y() + screen.height() - frame.y() - frame.height())};
}

void ControlCenter::openPanel(Panel panel, ShellWindow *bar, const base::Rect &anchor)
{
    openPanelAt(panel, bar, anchor, false);
}

void ControlCenter::openPanelFromDock(Panel panel, ShellWindow *bar, const base::Rect &anchor)
{
    openPanelAt(panel, bar, anchor, true);
}

void ControlCenter::openPanelAt(Panel panel, ShellWindow *bar, const base::Rect &anchor, bool fromDock)
{
    if (!hasPanel(panel) || !bar || !bar->window())
        return;
    Open &open = m_open[index(panel)];
    if (open.window)
        close(panel);
    if (panel == Panel::ControlCenter) {
        if (turnBack(bar, anchor))
            return;
        finishClosing();
    }

    std::unique_ptr<ui::View> content;
    switch (panel) {
    case Panel::ControlCenter: {
        auto view = std::make_unique<ControlCenterView>(*m_services);
        open.controlCenter = view.get();
        view->onWirelessDetail = [this] { showDetail(std::make_unique<NetworkPanel>(*m_services)); };
        view->onEthernetDetail = [this] { showDetail(std::make_unique<EthernetPanel>(*m_services)); };
        view->onBluetoothDetail = [this] { showDetail(std::make_unique<BluetoothPanel>(*m_services)); };
        view->onSoundDetail = [this] { showDetail(std::make_unique<VolumePanel>(*m_services)); };
        auto pager = std::make_unique<ControlCenterPager>(std::move(view));
        open.pager = pager.get();
        pager->onSizeChanged = [this] { resizeControlCenter(); };
        // The modules' glass follows them, in whichever window holds them.
        pager->onGlassChanged = [this, laidOut = pager.get()] {
            for (Open *shown : {&m_open[0], &m_closing}) {
                if (shown->pager == laidOut) {
                    applyModulesGlass(*shown);
                    applySliderGlass(*shown);
                }
            }
        };
        content = std::move(pager);
        break;
    }
    case Panel::Network:
        open.panel = new NetworkPanel(*m_services);
        break;
    case Panel::Bluetooth:
        open.panel = new BluetoothPanel(*m_services);
        break;
    case Panel::Volume:
        open.panel = new VolumePanel(*m_services);
        break;
    case Panel::Battery:
        open.panel = new BatteryPanel(*m_services);
        break;
    case Panel::NotificationCenter:
        return;
    }
    if (open.panel) {
        open.panel->setRowRadius(rowRadius(false));
        content.reset(open.panel);
        open.panel->onCloseRequested = [this, panel] { close(panel); };
        open.panel->onShownBottomChanged = [this, panel] { updateWindow(panel); };
    }

    open.bar = bar;
    open.anchor = anchor;
    open.fromDock = fromDock;
    if (fromDock) {
        const Shell::Output *output = m_shell->output(bar->outputName());
        const base::Rect area = output ? m_shell->workArea(*output) : base::Rect(0, 0, 1440, 960);
        const int margin = int(panel::kPopupMargin);
        double width = status_panel::kWidth;
        double height = 1;
        if (open.pager) {
            width = open.pager->windowWidth();
            height = open.pager->windowHeight(bar->scale());
        } else if (open.panel) {
            open.panel->setMaximumHeight(std::max(1, area.height() - margin * 2));
            height = std::max(1.0, open.panel->contentHeight());
        }
        open.geometry = dockPanelGeometry(bar, anchor, width, height);
        open.window = ui::Window::createPopup(bar->window(), placementAt(bar, open.geometry), true);
    } else {
        open.geometry = panelGeometry(panel, bar, anchor);
        if (open.panel)
            open.panel->setMaximumHeight(open.geometry.height());
        open.window = ui::Window::createPopup(bar->window(), placementAt(bar, open.geometry), true);
    }
    auto root = std::make_unique<PopupRoot>(std::move(content));
    open.root = root.get();
    open.root->onEscape = [this, panel] { escape(panel); };
    open.root->onSliderGlassChanged = [this, root = open.root] {
        for (Open &shown : m_open) {
            if (shown.root == root)
                applySliderGlass(shown);
        }
        if (m_closing.root == root)
            applySliderGlass(m_closing);
    };
    if (open.controlCenter && open.controlCenter->isSeparate()) {
        open.root->onPressOutside = [this, panel] {
            const std::shared_ptr<bool> alive = m_alive;
            core::mainLoop()->post([this, alive, panel] {
                if (*alive)
                    close(panel);
            });
        };
    }
    open.root->onLayout = [this, panel] {
        Open &shown = m_open[index(panel)];
        if (shown.dark != (shown.pager ? panel::controlCenterDark() : panel::dark()))
            updateWindow(panel);
    };
    open.window->setContentView(std::move(root));
    if (fromDock && open.panel) {
        // The content knows its height now; keep the window's bottom at the dock.
        open.geometry = openGeometry(open, panel);
        open.panel->setMaximumHeight(open.geometry.height());
        open.window->setPopupPlacement(placementAt(bar, open.geometry));
    }
    open.window->addShortcut(ui::NoModifier, ui::key::Escape, [this, panel] {
        const std::shared_ptr<bool> alive = m_alive;
        core::mainLoop()->post([this, alive, panel] {
            if (*alive)
                escape(panel);
        });
    });
    open.window->onCloseRequested = [this, panel] {
        const std::shared_ptr<bool> alive = m_alive;
        core::mainLoop()->post([this, alive, panel] {
            if (*alive)
                close(panel);
        });
    };
    if (panel == Panel::ControlCenter) {
        open.window->setScale(bar->scale());
        if (fromDock) {
            open.geometry = openGeometry(open, panel);
            open.window->setPopupPlacement(placementAt(bar, open.geometry));
            open.root->setMargins(ui::Margins());
        } else {
            open.geometry = panelGeometry(panel, bar, anchor);
            open.root->setMargins(frostMargins(bar, controlCenterFrame(bar, anchor)));
        }
    }
    open.window->resize({double(open.geometry.width()),
                         open.panel ? std::max(1.0, open.panel->contentHeight()) : double(open.geometry.height())});
    open.window->show();
    if (open.panel) {
        // Measured at the output's scale now: no open animation.
        open.panel->setShown(false);
        open.panel->setShown(true);
        open.panel->opened();
    }
    if (open.root->margins().top > 0) {
        // The frost reaches up behind the bar, which draws over it.
        if (ShellWindow *frosted = popupWindow(panel))
            frosted->setUnderParent(true);
    }
    const std::optional<PresenceStyle> &presence = shellStyle().controlCenter.presence;
    ShellWindow *window = panel == Panel::ControlCenter && presence ? popupWindow(panel) : nullptr;
    if (window) {
        // A press outside sends it out as its glass goes.
        window->onDismissed = [this, panel] {
            const std::shared_ptr<bool> alive = m_alive;
            core::mainLoop()->post([this, alive, panel] {
                if (*alive)
                    close(panel);
            });
        };
        open.presence = makePresence();
        open.presence->setNone();
    }
    updateWindow(panel);
    if (window)
        open.presence->show(open.window.get(), presence->open);
    panelsChanged();
}

void ControlCenter::updateWindow(Panel panel)
{
    Open &open = m_open[index(panel)];
    ShellWindow *window = popupWindow(panel);
    if (!window)
        return;
    open.dark = open.pager ? panel::controlCenterDark() : panel::dark();
    if (open.panel)
        open.window->resize({double(open.geometry.width()), double(glassHeight(open))});
    applyGlass(open, panel == Panel::ControlCenter ? ShellComponent::ControlCenter : ShellComponent::MenubarPanel);
}

int ControlCenter::glassHeight(const Open &open)
{
    return open.panel ? std::max(1, int(std::lround(open.panel->shownBottom()))) : open.geometry.height();
}

void ControlCenter::applyGlass(Open &open, ShellComponent component)
{
    ShellWindow *window = shellWindow(open);
    if (!window)
        return;
    if (open.pager && (open.controlCenter->isSeparate() || open.pager->holdsMorphRoom())) {
        applyModulesGlass(open);
        return;
    }
    const double radius = componentRadius(component, panel::kPanelRadius);
    open.glassItems.clear();
    render::GlassParams glass = componentGlass(component, panel::panelGlass(open.dark), open.dark);
    const std::optional<PresenceStyle> &presence = shellStyle().controlCenter.presence;
    const GlassPresence state = open.presence && presence ? open.presence->state() : GlassPresence {};
    if (open.presence && presence)
        glass = presentSurface(glass, radius, *presence, state);
    window->surface()->setShadowOpacity(float(state.shadowOpacity()));
    window->setBackgroundBlur(base::Rect(0, 0, open.geometry.width(), glassHeight(open)), int(std::lround(radius)),
                              glass);
}

void ControlCenter::applyModulesGlass(Open &open)
{
    ShellWindow *window = shellWindow(open);
    if (!window || !open.pager || !open.controlCenter)
        return;
    const bool separate = open.controlCenter->isSeparate();
    if (!separate && !open.pager->holdsMorphRoom()) {
        // The one panel at rest wears the window's own glass.
        if (!open.glassItems.empty())
            applyGlass(open, ShellComponent::ControlCenter);
        return;
    }
    const bool present = open.presence && shellStyle().controlCenter.presence;
    const GlassPresence presence = present ? open.presence->state() : GlassPresence {};
    window->surface()->setShadowOpacity(float(presence.shadowOpacity()));
    std::vector<render::BackdropItem> items = open.pager->glass(presence);
    const render::GlassParams glass =
            presentBackdrop(separate ? panel::moduleBackdrop() : panel::controlCenterGlass(), presence);
    const base::RectF room = open.pager->glassRoom();
    if (items == open.glassItems && glass == open.glass && room == open.glassRoom)
        return;
    open.glassItems = std::move(items);
    open.glass = glass;
    open.glassRoom = room;
    window->setBackgroundBlurItems(open.glassItems, open.glass, room);
}

void ControlCenter::applySliderGlass(Open &open)
{
    ShellWindow *window = shellWindow(open);
    if (!window || !open.root)
        return;
    std::vector<render::BackdropItem> items = LevelSlider::glass(open.root);
    if (items == open.sliderGlassItems)
        return;
    open.sliderGlassItems = std::move(items);
    window->setContentGlass(open.sliderGlassItems, panel::sliderGlassBackdrop());
}

void ControlCenter::applyPresence(Open &open)
{
    if (!open.presence || !open.root)
        return;
    const std::optional<PresenceStyle> &style = shellStyle().controlCenter.presence;
    const GlassPresence presence = style ? open.presence->state() : GlassPresence {};
    // On a layer of its own while it comes and goes, so a step repaints
    // nothing of it.
    ui::View *content = open.root->content();
    content->setLayered(!presence.isWhole());
    content->setOpacity(presence.contentOpacity());
    content->setTransform(style ? presence.contentTransform(*style) : ui::Transform {});
    applyGlass(open, ShellComponent::ControlCenter);
    applySliderGlass(open);
}

std::unique_ptr<GlassPresenceAnimator> ControlCenter::makePresence()
{
    // It moves with its Control Center from open to going and back.
    return std::make_unique<GlassPresenceAnimator>([this] {
        applyPresence(m_open[0]);
        applyPresence(m_closing);
    });
}

// A Control Center asked for again while it goes comes back from where it is.
bool ControlCenter::turnBack(ShellWindow *bar, const base::Rect &anchor)
{
    const std::optional<PresenceStyle> &presence = shellStyle().controlCenter.presence;
    ShellWindow *window = shellWindow(m_closing);
    if (!presence || !window || !window->isShown() || m_closing.bar != bar || m_closing.anchor != anchor)
        return false;
    Open &open = m_open[0];
    open = std::move(m_closing);
    m_closing = Open();
    window->setAcceptsInput(true);
    if (auto *network = dynamic_cast<NetworkPanel *>(open.pager->detailPage()))
        network->setShownForScans(network->isShown());
    open.presence->show(open.window.get(), presence->open);
    panelsChanged();
    return true;
}

// Out as its glass goes, the window kept until it has gone; it takes no input
// meanwhile. Its handlers find it through m_open, which it has left.
bool ControlCenter::goOut(Open &open)
{
    const std::optional<PresenceStyle> &presence = shellStyle().controlCenter.presence;
    ShellWindow *window = shellWindow(open);
    if (!presence || !open.pager || !window || !window->isShown())
        return false;
    finishClosing();
    window->setAcceptsInput(false);
    LevelSlider::cancelPresses(open.root);
    if (auto *network = dynamic_cast<NetworkPanel *>(open.pager->detailPage()))
        network->setShownForScans(false);
    m_closing = std::move(open);
    open = Open();
    if (!m_closing.presence)
        m_closing.presence = makePresence();
    m_closing.presence->hide(m_closing.window.get(), presence->close, [this] { finishClosing(); });
    panelsChanged();
    return true;
}

void ControlCenter::finishClosing()
{
    if (!m_closing.window)
        return;
    m_closing.presence.reset();
    std::shared_ptr<ui::Window> doomed(std::move(m_closing.window));
    doomed->hide();
    m_closing = Open();
    // Not from inside its own event handling.
    core::mainLoop()->post([doomed] {});
}

base::Rect ControlCenter::openGeometry(const Open &open, Panel panel) const
{
    if (!open.fromDock)
        return panelGeometry(panel, open.bar, open.anchor);
    double width = open.geometry.width();
    double height = open.geometry.height();
    if (open.pager) {
        width = open.pager->windowWidth();
        height = open.pager->windowHeight(open.bar ? open.bar->scale() : 1);
    } else if (open.panel) {
        height = std::max(1.0, open.panel->contentHeight());
    }
    return dockPanelGeometry(open.bar, open.anchor, width, height);
}

void ControlCenter::placeWindow(Open &open, Panel panel)
{
    if (!open.window || !open.bar)
        return;
    open.window->setPopupPlacement(placementAt(open.bar, open.geometry));
}

void ControlCenter::fitToWorkArea(Panel panel)
{
    Open &open = m_open[index(panel)];
    if (!open.window || !open.panel)
        return;
    const base::Rect geometry = openGeometry(open, panel);
    if (geometry == open.geometry)
        return;
    const bool moved = geometry.topLeft() != open.geometry.topLeft();
    open.geometry = geometry;
    open.panel->setMaximumHeight(geometry.height());
    if (moved)
        placeWindow(open, panel);
    updateWindow(panel);
}

void ControlCenter::resizeControlCenter()
{
    Open &open = m_open[0];
    if (!open.window || !open.pager)
        return;
    const base::Rect geometry = openGeometry(open, Panel::ControlCenter);
    if (open.fromDock) {
        open.root->setMargins(ui::Margins());
    } else {
        const base::Rect frame = controlCenterFrame(open.bar, open.anchor);
        open.root->setMargins(frostMargins(open.bar, frame));
    }
    if (geometry == open.geometry)
        return;
    const bool moved = geometry.topLeft() != open.geometry.topLeft();
    open.geometry = geometry;
    open.window->resize({double(geometry.width()), double(geometry.height())});
    if (moved)
        placeWindow(open, Panel::ControlCenter);
    updateWindow(Panel::ControlCenter);
}

double ControlCenter::detailMaximumHeight() const
{
    const Open &open = m_open[0];
    const Shell::Output *output = m_shell->output(open.bar ? open.bar->outputName() : std::string());
    if (!output)
        return 0;
    const base::Rect area = m_shell->workArea(*output);
    const int top = open.geometry.y() + (open.root ? int(open.root->margins().top) : 0);
    return std::max(0, area.y() + area.height() - int(panel::kPopupMargin) - top);
}

double ControlCenter::rowRadius(bool detail) const
{
    return std::max(0.0, componentRadius(detail ? ShellComponent::ControlCenter : ShellComponent::MenubarPanel,
                                         panel::kPanelRadius)
                                 - status_panel::kBackgroundMargin);
}

void ControlCenter::showDetail(std::unique_ptr<StatusPanelView> page)
{
    Open &open = m_open[0];
    if (!open.pager)
        return;
    page->setRowRadius(rowRadius(true));
    page->onCloseRequested = [this] { close(Panel::ControlCenter); };
    page->setMaximumHeight(detailMaximumHeight());
    StatusPanelView *shown = page.get();
    open.pager->showDetail(std::move(page));
    shown->opened();
}

void ControlCenter::escape(Panel panel)
{
    ControlCenterPager *pager = panel == Panel::ControlCenter ? m_open[0].pager : nullptr;
    if (!pager || !pager->isShowingDetail()) {
        close(panel);
        return;
    }
    if (auto *network = dynamic_cast<NetworkPanel *>(pager->detailPage()))
        network->setShownForScans(false);
    pager->showMain();
}

void ControlCenter::close(Panel panel)
{
    Open &open = m_open[index(panel)];
    if (!open.window)
        return;
    if (panel == Panel::ControlCenter && goOut(open))
        return;
    if (open.panel) {
        open.panel->onShownBottomChanged = nullptr;
        open.panel->onCloseRequested = nullptr;
        if (auto *network = dynamic_cast<NetworkPanel *>(open.panel))
            network->setShownForScans(false);
    }
    if (open.controlCenter) {
        open.controlCenter->onWirelessDetail = nullptr;
        open.controlCenter->onEthernetDetail = nullptr;
        open.controlCenter->onBluetoothDetail = nullptr;
        open.controlCenter->onSoundDetail = nullptr;
    }
    if (open.pager) {
        open.pager->onSizeChanged = nullptr;
        open.pager->onGlassChanged = nullptr;
        if (StatusPanelView *detail = open.pager->detailPage()) {
            detail->onCloseRequested = nullptr;
            if (auto *network = dynamic_cast<NetworkPanel *>(detail))
                network->setShownForScans(false);
        }
    }
    open.presence.reset();
    std::shared_ptr<ui::Window> doomed(std::move(open.window));
    doomed->hide();
    open = Open();
    // Not from inside its own event handling.
    core::mainLoop()->post([doomed] {});
    panelsChanged();
}

void ControlCenter::retranslate()
{
    if (m_open[0].controlCenter)
        m_open[0].controlCenter->retranslate();
    if (m_open[0].pager && m_open[0].pager->detailPage())
        m_open[0].pager->detailPage()->retranslate();
    for (size_t i = 1; i < m_open.size(); ++i) {
        if (m_open[i].panel)
            m_open[i].panel->retranslate();
    }
    if (m_powerDialog)
        m_powerDialog->retranslate();
}

void ControlCenter::closePanels()
{
    for (Panel panel : {Panel::ControlCenter, Panel::Network, Panel::Bluetooth, Panel::Volume, Panel::Battery})
        close(panel);
}

void ControlCenter::refresh()
{
    if (m_open[0].controlCenter)
        m_open[0].controlCenter->refresh();
    if (m_open[0].pager && m_open[0].pager->detailPage())
        m_open[0].pager->detailPage()->refresh();
    for (size_t i = 1; i < m_open.size(); ++i) {
        if (m_open[i].panel)
            m_open[i].panel->refresh();
    }
    const Audio audio = this->audio();
    const Network network = this->network();
    const Bluetooth bluetooth = this->bluetooth();
    if (audio != m_audio || network != m_network || bluetooth != m_bluetooth) {
        m_audio = audio;
        m_network = network;
        m_bluetooth = bluetooth;
        changed();
    }
}

MenuBarIndicators::Audio ControlCenter::audio() const
{
    Audio audio;
    audio.hasSink = m_services->hasSink();
    audio.muted = m_services->muted();
    audio.volume = m_services->volume();
    return audio;
}

MenuBarIndicators::Network ControlCenter::network() const
{
    Network network;
    network.wirelessHwEnabled = m_services->wirelessHardwareEnabled();
    network.wirelessEnabled = m_services->wirelessEnabled();
    network.hotspotActive = m_services->hotspotActive();
    network.wirelessName = m_services->wirelessName();
    network.wirelessIcon = m_services->wirelessIcon();
    network.wired = m_services->wired();
    return network;
}

MenuBarIndicators::Bluetooth ControlCenter::bluetooth() const
{
    Bluetooth bluetooth;
    bluetooth.available = m_services->bluetoothAvailable();
    bluetooth.enabled = m_services->bluetoothEnabled();
    return bluetooth;
}

void ControlCenter::setDeviceUsersSource(std::function<std::vector<DeviceUser>()> source)
{
    m_services->deviceUsersSource = std::move(source);
    refresh();
}

void ControlCenter::deviceUsersChanged()
{
    refresh();
}

void ControlCenter::updatePower()
{
    if (!m_powerActions)
        return;
    const PowerActions::Action pending = m_powerActions->pending();
    if (pending == PowerActions::None) {
        if (m_powerDialog)
            m_powerDialog->close();
        return;
    }
    if (!m_powerDialog) {
        m_powerDialog = std::make_unique<PowerDialog>(m_shell);
        m_powerDialog->onAccepted = [this] { m_powerActions->confirm(); };
        m_powerDialog->onRejected = [this] { m_powerActions->cancel(); };
    }
    m_powerDialog->open(pending == PowerActions::Reboot     ? PowerDialog::Action::Reboot
                        : pending == PowerActions::Shutdown ? PowerDialog::Action::Shutdown
                                                            : PowerDialog::Action::Logout);
}

} // namespace cutefish::shell
