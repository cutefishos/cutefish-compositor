// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_OSD_OSD_H_
#define CUTEFISH_SHELL_OSD_OSD_H_

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/signal.h"
#include "base/timer.h"
#include "render/glass.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/menubar/menu_bar_panels.h"
#include "shell/shell.h"

namespace cutefish::base::dbus {
class Object;
}

namespace cutefish::input {
class KeyboardSettings;
}

namespace cutefish::ui {
class View;
class Label;
}

namespace cutefish::shell {

class GlassPresenceAnimator;
class LevelSlider;
class SvgIcon;
class LevelTrack;
class ShellWindow;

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
// It shows the level at the top of the screen, or, where the look hangs it
// from the bar, as a slider module of the Control Center's under the bar's
// item the level belongs to, the item lit meanwhile: the level's name over a
// slider that sets it, with a dot where each key press lands.
class Osd : public Component, public MenuBarLevelPopup
{
public:
    enum class Kind {
        Volume,
        Microphone,
        Brightness,
        KeyboardBrightness,
        KeyboardLayout,
    };

    static constexpr int kWidth = 280;
    static constexpr int kTrackHeight = 22;
    static constexpr int kPadding = 16;
    static constexpr int kHeight = kTrackHeight + 2 * kPadding;
    static constexpr int kTopMargin = 6;
    static constexpr double kRadius = 18;
    // Hung from the bar it is as wide as the Control Center's grid of
    // modules.
    static constexpr int kModuleWidth = int(4 * panel::kModuleCell + 3 * panel::kModuleGap);
    // Key presses from silence to normal volume, and from dark to full.
    static constexpr int kVolumeSteps = 25;
    static constexpr int kBrightnessSteps = 16;
    static constexpr std::chrono::milliseconds kKnobFade {150};
    static constexpr std::chrono::milliseconds kHideDelay {1500};
    // How long a requested value stands for the reported one.
    static constexpr std::chrono::milliseconds kSettle {500};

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

    // Seed silently from the applied layout; only subsequent changes show an OSD.
    void followKeyboardLayout(input::KeyboardSettings &settings);

    void setBarItems(MenuBarLevelItems *items) override;
    // Whether full-screen content covers the bar on that output; hung from
    // the bar it then centres itself where the bar would be.
    void setBarCovered(std::function<bool(const base::Rect &output)> covered) { m_barCovered = std::move(covered); }
    void dismiss() override;

    Kind kind() const { return m_kind; }
    ShellWindow *window() const { return m_window.get(); }
    LevelTrack *track() const { return m_track; }
    // Whether it hangs from the bar as a module.
    bool hangsFromBar() const { return m_hung; }
    ui::Label *layoutLabel() const { return m_layoutLabel; }
    // The module's name and slider.
    ui::Label *title() const { return m_title; }
    LevelSlider *slider() const { return m_slider; }
    // The icons at the ends of the line it has beside separate modules.
    SvgIcon *lowIcon() const { return m_low; }
    SvgIcon *highIcon() const { return m_high; }
    // Where a key press lands, as dots under the slider; zero for none.
    int steps() const;
    // Where the dot `index` sits along the slider, from 0 to 1.
    double stepPosition(int index) const;
    // The level on the bar's panels, none for those no panel has.
    static std::optional<MenuBarLevelItems::Level> levelOf(Kind kind);
    bool isShown() const;
    bool isClosing() const;
    base::Rect geometry() const;

private:
    class Module;
    class Root;

    void present(Kind kind);
    void hide();
    void place();
    void update();
    void applyGlass();
    void applyPresence();
    void settle();
    double position() const;
    std::string iconFile() const;
    // The shape the look gives it: the window's size, its input and what it
    // holds.
    void configure();
    base::Size size() const;
    base::Rect hungGeometry() const;
    // Hidden at once.
    void cut();
    // Lights the bar's item for the level shown.
    void light();
    std::optional<MenuBarLevelItems::Item> item() const;
    bool barCovered() const;
    // Stays while the pointer is over the module or holds its slider.
    void holdOpen();
    void moved(double fraction);
    void applyKnobGlass();
    std::string moduleTitle() const;
    std::string moduleIcon() const;
    void updateLineIcons();
    void applyModuleGlass();
    int keyboardStep() const;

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
    Root *m_content = nullptr;
    LevelTrack *m_track = nullptr;
    // The glass coming and going, where the look gives it a presence.
    std::unique_ptr<GlassPresenceAnimator> m_presence;
    Module *m_module = nullptr;
    ui::Label *m_layoutLabel = nullptr;
    base::Subscription m_layoutChanged;
    ui::Label *m_title = nullptr;
    LevelSlider *m_slider = nullptr;
    SvgIcon *m_low = nullptr;
    SvgIcon *m_high = nullptr;
    bool m_hung = false;
    // Hung beside separate modules it is laid out as one of theirs: as the
    // look has it.
    bool m_separate = false;
    MenuBarLevelItems *m_items = nullptr;
    std::function<bool(const base::Rect &)> m_barCovered;
    // The held knob's lens over the module, as the window has it.
    std::vector<render::BackdropItem> m_knobItems;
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
