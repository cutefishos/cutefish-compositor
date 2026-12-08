// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_OSD_OSD_H_
#define CUTEFISH_SHELL_OSD_OSD_H_

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "base/signal.h"
#include "base/timer.h"
#include "shell/glass_presence.h"
#include "shell/shell.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/menubar/menu_bar_panels.h"

namespace cutefish::base::dbus {
class Object;
}

namespace cutefish::ui {
class Label;
}

namespace cutefish::shell {

class LevelSlider;
class ShellWindow;
class SvgIcon;

// Setters answer asynchronously; changed() follows what the services report.
class OsdLevels
{
public:
    virtual ~OsdLevels() = default;

    // Volumes on PipeWire's cubic scale, 1 being normal.
    virtual bool hasSink() const = 0;
    // The output's name, as the Sound panel lists it.
    virtual std::string sinkName() const { return {}; }
    virtual double volume() const = 0;
    virtual bool muted() const = 0;
    virtual void setVolume(double volume) = 0;
    virtual void setMuted(bool muted) = 0;

    virtual bool hasMicrophone() const = 0;
    virtual double microphoneVolume() const = 0;
    virtual bool microphoneMuted() const = 0;
    virtual void setMicrophoneMuted(bool muted) = 0;

    // Percent.
    virtual bool brightnessEnabled() const = 0;
    virtual int brightness() const = 0;
    virtual void setBrightness(int value) = 0;

    // Zero without a keyboard backlight.
    virtual int keyboardMaximum() const = 0;
    virtual int keyboardBrightness() const = 0;
    virtual void setKeyboardBrightness(int value) = 0;

    base::Signal<> changed;
    // The keyboard backlight's own hotkey changed it.
    base::Signal<> keyboardChangedByFirmware;
};

std::unique_ptr<OsdLevels> createSessionOsdLevels(base::dbus::Connection *sessionBus);

// Serves org.cutefish.Osd at /Osd, which the compositor's media keys call.
// A small panel under the bar's item, centred on it, the item lit meanwhile:
// the level's name over a slider, with dots where each key press lands.
class Osd : public Component, public MenuBarLevelPopup
{
public:
    enum class Kind {
        Volume,
        Microphone,
        Brightness,
        KeyboardBrightness,
    };

    // A slider module of the Control Center's, as wide as it, laid out as
    // its (TileSlider).
    static constexpr int kWidth = int(4 * panel::kModuleCell + 3 * panel::kModuleGap);
    static constexpr int kHeight = int(panel::kModuleCell);
    // Under the bar's item, as the menu bar's panels.
    static constexpr int kTopMargin = int(panel::kPopupMargin);
    // How much smaller it comes in and goes out.
    static constexpr double kRise = 0.04;
    static constexpr std::chrono::milliseconds kHideDelay {1500};
    // How long a requested value stands for the reported one.
    static constexpr std::chrono::milliseconds kSettle {500};
    // Key presses from silence to normal volume, and from dark to full.
    static constexpr int kVolumeSteps = 25;
    static constexpr int kBrightnessSteps = 16;

    Osd(Shell *shell, std::unique_ptr<OsdLevels> levels);
    ~Osd() override;

    bool registerService();

    void volumeUp();
    void volumeDown();
    void toggleMute();
    void toggleMicrophoneMute();
    void brightnessUp();
    void brightnessDown();
    void keyboardBrightnessUp();
    void keyboardBrightnessDown();

    void setBarItems(MenuBarLevelItems *items) override;
    // Whether full-screen content covers the bar on that output; the panel then centres itself.
    void setBarCovered(std::function<bool(const base::Rect &output)> covered) { m_barCovered = std::move(covered); }
    void dismiss() override;

    Kind kind() const { return m_kind; }
    ShellWindow *window() const { return m_window.get(); }
    LevelSlider *slider() const { return m_slider; }
    ui::Label *title() const { return m_title; }
    // Where a key press lands, as dots under the slider; zero for none.
    int steps() const;
    // Where the dot `index` sits along the slider, from 0 to 1.
    double stepPosition(int index) const;
    // The panel's level on the bar's panels, none for those no panel has.
    static std::optional<MenuBarLevelItems::Level> levelOf(Kind kind);
    std::string iconFile() const;
    bool isShown() const;
    base::Rect geometry() const;
    // From the window's start to its end: the Control Center's own coming
    // and going, as one of its modules alone.
    const GlassPresence &presence() const { return m_presence->state(); }
    bool isClosing() const { return m_presence->isHiding(); }

private:
    class Content;
    class Root;

    void present(Kind kind);
    void hide();
    void place();
    void update();
    void applyPresence(const GlassPresence &presence);
    // From paint(), so the frame's commit carries it.
    void syncGlass();
    // Hidden at once, as the bar goes.
    void cut();
    // Lights the bar's item for the level shown.
    void light();
    int keyboardStep() const;
    void settle();
    void holdOpen();
    void moved(double fraction);
    double position() const;
    std::optional<MenuBarLevelItems::Item> item() const;
    bool barCovered() const;
    std::string barIcon() const;
    // Named alike in the shell's data and the menu bar's.
    std::string volumeIcon() const;

    double volume() const;
    bool muted() const;
    bool microphoneMuted() const;
    double brightness() const;
    int keyboardBrightness() const;
    void stepBrightness(int steps);
    void stepKeyboardBrightness(int steps);

    Shell *m_shell;
    std::unique_ptr<OsdLevels> m_levels;
    std::unique_ptr<ShellWindow> m_window;
    Root *m_root = nullptr;
    Content *m_content = nullptr;
    std::unique_ptr<GlassPresenceAnimator> m_presence;
    ui::Label *m_title = nullptr;
    SvgIcon *m_low = nullptr;
    SvgIcon *m_high = nullptr;
    LevelSlider *m_slider = nullptr;
    MenuBarLevelItems *m_items = nullptr;
    std::function<bool(const base::Rect &)> m_barCovered;
    Kind m_kind = Kind::Volume;
    // Negative for none.
    double m_pendingVolume = -1;
    int m_pendingMuted = -1;
    int m_pendingMicrophoneMuted = -1;
    double m_pendingBrightness = -1;
    int m_pendingKeyboardBrightness = -1;
    base::Timer m_hideTimer;
    base::Timer m_settleTimer;
    std::unique_ptr<base::dbus::Object> m_service;
    std::vector<base::Subscription> m_subscriptions;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_OSD_OSD_H_
