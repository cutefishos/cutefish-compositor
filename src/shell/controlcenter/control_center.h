// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_CONTROLCENTER_CONTROL_CENTER_H_
#define CUTEFISH_SHELL_CONTROLCENTER_CONTROL_CENTER_H_

#include <array>
#include <memory>
#include <optional>
#include <vector>

#include "base/geometry.h"
#include "base/signal.h"
#include "core/look.h"
#include "render/glass.h"
#include "shell/controlcenter/control_center_services.h"
#include "shell/shell.h"
#include "shell/menubar/menu_bar_panels.h"
#include "ui/geometry.h"

namespace cutefish::ui {
class Window;
} // namespace cutefish::ui

namespace cutefish::shell {

class ControlCenterPager;
class ControlCenterView;
class GlassPresenceAnimator;
class NotificationSettings;
class PowerActions;
class PowerDialog;
enum class ShellComponent;
class ShellWindow;
class MenuBar;
class StatusPanelView;

class ControlCenter : public Component, public MenuBarPanels, public MenuBarIndicators
{
public:
    // `powerActions` may be null (no power dialog).
    ControlCenter(Shell *shell, std::unique_ptr<ControlCenterServices> services, PowerActions *powerActions);
    ~ControlCenter() override;

    static std::unique_ptr<ControlCenter> create(Shell *shell, MenuBar &menuBar,
                                                 NotificationSettings *notifications);

    bool hasPanel(Panel panel) const override;
    void openPanel(Panel panel, ShellWindow *bar, const base::Rect &anchor) override;
    void openPanelFromDock(Panel panel, ShellWindow *bar, const base::Rect &anchor) override;
    void closePanels() override;
    bool isOpen(Panel panel) const override;

    Audio audio() const override;
    Network network() const override;
    Bluetooth bluetooth() const override;

    // Call deviceUsersChanged() when the source's applications change.
    void setDeviceUsersSource(std::function<std::vector<DeviceUser>()> source);
    void deviceUsersChanged();

    base::Signal<const std::string &, const std::string &> vpnFailed;

    // Null while closed.
    ControlCenterView *controlCenterView() const;
    ControlCenterPager *controlCenterPager() const;
    StatusPanelView *statusPanel(Panel panel) const;
    ui::Window *popup(Panel panel) const;
    ShellWindow *popupWindow(Panel panel) const;

    // Global logical coordinates.
    base::Rect panelGeometry(Panel panel, ShellWindow *bar, const base::Rect &anchor) const;

private:
    class PopupRoot;

    struct Open {
        std::unique_ptr<ui::Window> window;
        PopupRoot *root = nullptr;
        ControlCenterView *controlCenter = nullptr;
        ControlCenterPager *pager = nullptr;
        StatusPanelView *panel = nullptr;
        ShellWindow *bar = nullptr;
        base::Rect anchor;
        base::Rect geometry;
        bool fromDock = false;
        bool dark = false;
        // The Control Center's glass coming and going, where the look gives
        // it a presence.
        std::unique_ptr<GlassPresenceAnimator> presence;
        // The separate modules' glass as the window has it.
        std::vector<render::BackdropItem> glassItems;
        render::GlassParams glass;
        // Where those stay while a page grows out of its module.
        base::RectF glassRoom;
        // Sliders' glass over the window's content, as the window has it.
        std::vector<render::BackdropItem> sliderGlassItems;
    };

    static size_t index(Panel panel);
    void openPanelAt(Panel panel, ShellWindow *bar, const base::Rect &anchor, bool fromDock);
    // Where a panel above the dock sits, its bottom just clear of it.
    base::Rect dockPanelGeometry(ShellWindow *bar, const base::Rect &anchor, double width, double height) const;
    // The panel's place now, from the bar or from the dock.
    base::Rect openGeometry(const Open &open, Panel panel) const;
    void placeWindow(Open &open, Panel panel);
    void close(Panel panel);
    void refresh();
    void retranslate();
    void updateWindow(Panel panel);
    ShellWindow *shellWindow(const Open &open) const;
    static int glassHeight(const Open &open);
    void applyGlass(Open &open, ShellComponent component);
    // Each module's glass and the frost around them, where the look has the
    // modules separate.
    void applyModulesGlass(Open &open);
    // The lenses over a panel's held slider knobs, where the look lifts them.
    void applySliderGlass(Open &open);
    // The Control Center's modules or page on the screen, and the room its
    // window has around them for the frost to fade out in.
    base::Rect controlCenterFrame(ShellWindow *bar, const base::Rect &anchor) const;
    // Where a Control Center of `size` hangs from the bar's item.
    base::Rect frameOf(ShellWindow *bar, const base::Rect &anchor, const ui::SizeF &size) const;
    ui::Margins frostMargins(ShellWindow *bar, const base::Rect &frame) const;
    // The Control Center's glass and content as its presence has them.
    void applyPresence(Open &open);
    std::unique_ptr<GlassPresenceAnimator> makePresence();
    bool turnBack(ShellWindow *bar, const base::Rect &anchor);
    bool goOut(Open &open);
    void finishClosing();
    void resizeControlCenter();
    // A status panel's row radius, one gap inside the panel that holds it:
    // its own, or the Control Center's for a detail page.
    double rowRadius(bool detail) const;
    void showDetail(std::unique_ptr<StatusPanelView> page);
    void escape(Panel panel);
    double detailMaximumHeight() const;
    void fitToWorkArea(Panel panel);
    void updatePower();

    Shell *m_shell;
    std::unique_ptr<ControlCenterServices> m_services;
    PowerActions *m_powerActions;
    std::unique_ptr<PowerDialog> m_powerDialog;
    std::array<Open, 5> m_open;
    // The Control Center on its way out, kept until its glass has gone.
    Open m_closing;
    // The look's radii the open panels were made with.
    std::optional<double> m_panelRadius;
    std::optional<double> m_centerRadius;
    ModulesStyle m_modules = ModulesStyle::Grouped;
    PanelAppearance m_appearance = PanelAppearance::Follow;
    std::string m_icons;
    Audio m_audio;
    Network m_network;
    Bluetooth m_bluetooth;
    std::vector<base::Subscription> m_subscriptions;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_CONTROLCENTER_CONTROL_CENTER_H_
