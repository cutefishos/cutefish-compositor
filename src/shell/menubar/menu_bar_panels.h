// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_MENUBAR_MENU_BAR_PANELS_H_
#define CUTEFISH_SHELL_MENUBAR_MENU_BAR_PANELS_H_

#include <optional>
#include <string>

#include "base/geometry.h"
#include "base/signal.h"

namespace cutefish::shell {

class ShellWindow;

class MenuBarPanels
{
public:
    enum class Panel {
        ControlCenter,
        Network,
        Bluetooth,
        Volume,
        Battery,
        NotificationCenter,
    };

    virtual ~MenuBarPanels() = default;

    virtual bool hasPanel(Panel panel) const = 0;
    // Called after the bar closed every popup; `anchor` is in the bar window's
    // coordinates.
    virtual void openPanel(Panel panel, ShellWindow *bar, const base::Rect &anchor) = 0;
    // A panel asked for by a status item outside the bar, such as the dock's.
    // `anchor` is the item's rect in screen coordinates; the panel opens above
    // the dock, beside the item.
    virtual void openPanelFromDock(Panel panel, ShellWindow *bar, const base::Rect &anchor) = 0;
    virtual void closePanels() = 0;
    virtual bool isOpen(Panel panel) const = 0;

    base::Signal<> panelsChanged;
};

// The bar's items a level popup hangs from: under the item, centred on it,
// the item lit meanwhile.
class MenuBarLevelItems
{
public:
    enum class Item {
        Sound,
        ControlCenter,
    };
    // The levels a panel on the bar has controls for.
    enum class Level {
        Volume,
        Display,
    };

    virtual ~MenuBarLevelItems() = default;

    virtual ShellWindow *levelBar() const = 0;
    // In the bar window's coordinates; none while the item is not shown.
    virtual std::optional<base::Rect> levelAnchor(Item item) const = 0;
    // Lights `item`; none for no item.
    virtual void showLevel(std::optional<Item> item) = 0;
    // An open panel already shows the level's controls, so the keys move
    // those instead.
    virtual bool showsLevelControls(Level level) const = 0;
};

class MenuBarLevelPopup
{
public:
    virtual ~MenuBarLevelPopup() = default;

    // Null when the bar goes.
    virtual void setBarItems(MenuBarLevelItems *items) = 0;
    // The bar opened something else.
    virtual void dismiss() = 0;
};

class MenuBarIndicators
{
public:
    struct Audio {
        bool hasSink = false;
        bool muted = false;
        // Over PipeWire's normal volume.
        double volume = 0;

        bool operator==(const Audio &) const = default;
    };

    struct Network {
        bool wirelessHwEnabled = false;
        bool wirelessEnabled = false;
        bool hotspotActive = false;
        // Empty when there is none.
        std::string wirelessName;
        std::string wirelessIcon;
        // Traffic leaves over a cable, even with Wi-Fi also connected.
        bool wired = false;

        bool operator==(const Network &) const = default;
    };

    struct Bluetooth {
        bool available = false;
        bool enabled = false;

        bool operator==(const Bluetooth &) const = default;
    };

    virtual ~MenuBarIndicators() = default;

    virtual Audio audio() const = 0;
    virtual Network network() const = 0;
    virtual Bluetooth bluetooth() const = 0;

    base::Signal<> changed;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_MENUBAR_MENU_BAR_PANELS_H_
