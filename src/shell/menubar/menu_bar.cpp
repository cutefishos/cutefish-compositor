// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/menubar/menu_bar.h"

#include <filesystem>
#include <iterator>

#include "base/locale.h"
#include "base/logging.h"
#include "base/settings.h"
#include "cutefish/powerprofiles/power_profiles.h"
#include "cutefish/upower/battery_status.h"
#include "shell/common/file_thread.h"
#include "shell/menubar/clock_format.h"

namespace cutefish::shell {

namespace dbus = base::dbus;

static const base::LogCategory cfMenuBar("cutefish.shell.menubar");

static const char *const kControlKeys[] = {"MenuBar/ShowWiFi", "MenuBar/ShowBattery", "MenuBar/ShowSound",
                                           "MenuBar/ShowBluetooth"};
static constexpr bool kControlDefaults[] = {true, true, true, false};
static constexpr auto kVisibilityKey = "MenuBar/Visibility";
static const char *const kBackgroundKey = "MenuBar/ShowBackground";

namespace {

struct LoadedSettings
{
    std::array<bool, std::size(kControlDefaults)> shown {};
    bool background = false;
    MenuBar::Visibility visibility = MenuBar::Visibility::AlwaysShow;
};

} // namespace

MenuBar::MenuBar(dbus::Connection *sessionBus, dbus::Connection *systemBus, TaskManager *tasks,
                 std::string settingsPath)
    : m_bus(sessionBus)
    , m_settingsPath(std::move(settingsPath))
    , m_watcher(sessionBus)
    , m_tray(m_watcher, sessionBus, tasks)
    , m_registrar(sessionBus)
    , m_gtkSettings(sessionBus)
    , m_mpris(sessionBus)
    , m_battery(std::make_unique<Battery>(std::make_shared<upower::BatteryStatus>(sessionBus, systemBus),
                                          m_settingsPath))
    , m_brightness(sessionBus)
    , m_powerProfiles(std::make_unique<powerprofiles::PowerProfiles>(systemBus))
    , m_powerActions(sessionBus)
{
    m_battery->followService(sessionBus, [sessionBus, systemBus] {
        return std::make_shared<upower::BatteryStatus>(sessionBus, systemBus);
    });
    m_timeFormat = clock_format::pattern(m_timeLocale, m_twentyFourTime);

    if (m_bus) {
        dbus::MatchRule rule;
        rule.sender = "org.cutefish.Services";
        rule.path = "/org/cutefish/Services/Language";
        rule.interface = "org.cutefish.Services.Language";
        rule.member = "languageChanged";
        m_languageChanged = m_bus->subscribe(rule, [this](const dbus::Message &) { reloadLanguage(); });
    }
    reloadLanguage();

    m_controlsLoad = runOnFileThread(
            [path = m_settingsPath] {
                const base::Settings settings(path);
                LoadedSettings loaded;
                for (int i = 0; i < kControlCount; ++i)
                    loaded.shown[i] = settings.boolValue(kControlKeys[i], kControlDefaults[i]);
                const auto visibility = settings.intValue(kVisibilityKey, 0);
                if (visibility >= 0 && visibility <= int(Visibility::SmartHide))
                    loaded.visibility = Visibility(visibility);
                loaded.background = settings.boolValue(kBackgroundKey, false);
                return loaded;
            },
            [this](LoadedSettings loaded) {
                bool changed = false;
                for (int i = 0; i < kControlCount; ++i) {
                    if (m_controlSet[i] || loaded.shown[i] == m_controlShown[i])
                        continue;
                    m_controlShown[i] = loaded.shown[i];
                    changed = true;
                }
                if (changed)
                    controlsChanged();
                if (!m_visibilitySet && m_visibility != loaded.visibility) {
                    m_visibility = loaded.visibility;
                    visibilityChanged();
                }
                if (!m_backgroundSet && loaded.background != m_backgroundShown) {
                    m_backgroundShown = loaded.background;
                    backgroundChanged();
                }
            });
}

MenuBar::~MenuBar()
{
    if (m_object && m_bus)
        m_bus->releaseName("org.cutefish.MenuBar");
}

bool MenuBar::registerServices()
{
    if (!m_object) {
        if (!m_bus)
            return false;
        auto object = std::make_unique<dbus::Object>(m_bus, "/MenuBar", "org.cutefish.MenuBar");
        object->addMethod("setBatteryPercentage", [this](bool enabled) { m_battery->setShowPercentage(enabled); },
                          dbus::ArgumentNames{{"batteryPercentage"}, {}});
        object->addMethod(
                "setControlShown",
                [this](const std::string &name, bool shown) {
                    if (const std::optional<Control> control = controlFromName(name))
                        setControlShown(*control, shown);
                },
                dbus::ArgumentNames{{"control", "shown"}, {}});
        object->addProperty("visibility", [this] { return int32_t(m_visibility); });
        object->addMethod("setVisibility", [this](int32_t mode) {
            if (mode >= 0 && mode <= int(Visibility::SmartHide))
                setVisibility(Visibility(mode));
        }, dbus::ArgumentNames{{"visibility"}, {}});
        object->addMethod("setBackgroundShown", [this](bool shown) { setBackgroundShown(shown); },
                          dbus::ArgumentNames{{"shown"}, {}});
        object->addMethod("mediaPlayPause", [this] {
            if (auto *player = m_mpris.current())
                player->playPause();
        });
        object->addMethod("mediaPause", [this] {
            if (auto *player = m_mpris.current())
                player->pause();
        });
        object->addMethod("mediaPrevious", [this] {
            if (auto *player = m_mpris.current())
                player->previous();
        });
        object->addMethod("mediaNext", [this] {
            if (auto *player = m_mpris.current())
                player->next();
        });
        object->addMethod("mediaStop", [this] {
            if (auto *player = m_mpris.current())
                player->stop();
        });
        object->addMethod("requestLogout", [this] { m_powerActions.request(PowerActions::Logout); });
        object->addMethod("requestReboot", [this] { m_powerActions.request(PowerActions::Reboot); });
        object->addMethod("requestShutdown", [this] { m_powerActions.request(PowerActions::Shutdown); });
        if (!object->publish() || !m_bus->requestName("org.cutefish.MenuBar", dbus::Connection::DoNotQueue)) {
            CF_WARNING(cfMenuBar) << "Cannot own org.cutefish.MenuBar";
            return false;
        }
        m_object = std::move(object);
    }
    const bool watcher = m_watcher.registerService();
    const bool registrar = m_registrar.registerService();
    const bool gtkSettings = m_gtkSettings.registerService();
    return watcher && registrar && gtkSettings;
}

bool MenuBar::isControlShown(Control control) const
{
    return m_controlShown[int(control)];
}

void MenuBar::setControlShown(Control control, bool shown)
{
    const int index = int(control);
    m_controlSet[index] = true;
    if (shown == m_controlShown[index])
        return;
    m_controlShown[index] = shown;
    writeSettings(m_settingsPath, [key = kControlKeys[index], shown](base::Settings &settings) {
        settings.setValue(key, shown);
    });
    controlsChanged();
}

void MenuBar::setVisibility(Visibility visibility)
{
    // A user choice can arrive before the first asynchronous read completes.
    if (m_visibilitySet && m_visibility == visibility)
        return;
    m_visibilitySet = true;
    m_visibility = visibility;
    writeSettings(m_settingsPath, [visibility](base::Settings &settings) {
        settings.setValue(kVisibilityKey, int(visibility));
    });
    visibilityChanged();
}

void MenuBar::setBackgroundShown(bool shown)
{
    m_backgroundSet = true;
    if (shown == m_backgroundShown)
        return;
    m_backgroundShown = shown;
    writeSettings(m_settingsPath, [shown](base::Settings &settings) { settings.setValue(kBackgroundKey, shown); });
    backgroundChanged();
}

std::optional<MenuBar::Control> MenuBar::controlFromName(const std::string &name)
{
    if (name == "wifi")
        return Control::WiFi;
    if (name == "battery")
        return Control::Battery;
    if (name == "sound")
        return Control::Sound;
    if (name == "bluetooth")
        return Control::Bluetooth;
    return std::nullopt;
}

namespace {

struct ClockLocale
{
    std::string name;
    bool twentyFourHour = false;
};

} // namespace

void MenuBar::reloadLanguage()
{
    const std::string services = (std::filesystem::path(m_settingsPath).parent_path() / "services.conf").string();
    m_language = runOnFileThread(
            [services] {
                std::string language = base::Settings(services).stringValue("Language/language");
                if (language.empty())
                    language = base::Locale::systemLanguage();
                base::RegionalPreferences preferences = base::RegionalPreferences::read(services);
                if (preferences.region.empty())
                    preferences.region = base::Locale::systemRegion();
                const base::Locale locale = base::Locale::regional(language, preferences);
                return ClockLocale {locale.formatsId(), locale.usesTwentyFourHourTime()};
            },
            [this](ClockLocale clock) {
                if (clock.name == m_timeLocale && clock.twentyFourHour == m_twentyFourTime)
                    return;
                m_timeLocale = clock.name;
                m_twentyFourTime = clock.twentyFourHour;
                updateTimeFormat();
            });
}

void MenuBar::updateTimeFormat()
{
    m_timeFormat = clock_format::pattern(m_timeLocale, m_twentyFourTime);
    timeFormatChanged();
}

} // namespace cutefish::shell
