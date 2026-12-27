// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "core/power_quality.h"

#include "base/dbus.h"
#include "base/settings.h"
#include "core/logging.h"
#include "core/main_loop.h"
#include "core/preferences.h"
#include "cutefish/powerprofiles/power_profiles.h"
#include "cutefish/upower/battery_status.h"

namespace cutefish::core {

namespace {

const base::LogCategory cfPowerQuality("cutefish.core.power");

const char *name(PowerQuality level)
{
    switch (level) {
    case PowerQuality::Saver:
        return "saver";
    case PowerQuality::Balanced:
        return "balanced";
    case PowerQuality::Full:
        break;
    }
    return "full";
}

} // namespace

PowerQualityController::PowerQualityController()
{
    const base::Settings settings(preferencesFile("compositor"));
    const std::string quality = settings.stringValue("Power/Quality", "auto");
    if (quality == "full" || quality == "balanced" || quality == "saver")
        m_override = quality;
    else if (quality != "auto") {
        m_qualitySettingKnown = false;
        CF_WARNING(cfPowerQuality) << "Unknown [Power] Quality" << quality << "in compositor.conf";
    }

    // An explicit configuration has no dependency on desktop services.
    if (!m_override.empty()) {
        m_level = resolve();
        return;
    }
    base::dbus::Connection *bus = base::dbus::Connection::system(core::mainLoop());
    if (!bus)
        return;
    // Watch both loss and replacement; never keep a disappeared daemon's last
    // profile, nor launch it merely to read its optional hints.
    m_profileOwner = bus->watchName("org.freedesktop.UPower.PowerProfiles",
                                    [this, bus](const std::string &owner) {
        m_profileOwnerKnown = true;
        m_profileChanged.reset();
        m_powerProfiles.reset();
        if (!owner.empty()) {
            m_powerProfiles = std::make_unique<powerprofiles::PowerProfiles>(bus);
            m_profileChanged = m_powerProfiles->activeProfileChanged.connect([this] { refresh(); });
        }
        refresh();
    });
    m_batteryOwner = bus->watchName("org.freedesktop.UPower", [this, bus](const std::string &owner) {
        m_subscriptions.clear();
        m_battery.reset();
        if (!owner.empty()) {
            // A system-only client gets its state directly from UPower.
            m_battery = std::make_unique<upower::BatteryStatus>(nullptr, bus);
            m_subscriptions.push_back(m_battery->availableChanged.connect([this] { refresh(); }));
            m_subscriptions.push_back(m_battery->onBatteryChanged.connect([this] { refresh(); }));
        }
        refresh();
    });
    m_level = resolve();
}

PowerQualityController::~PowerQualityController() = default;

bool PowerQualityController::startupSaverResolved() const
{
    if (!m_qualitySettingKnown)
        return false;
    if (!m_override.empty())
        return m_override == "saver";
    if (!m_profileOwnerKnown || m_level != PowerQuality::Saver)
        return false;
    if (m_powerProfiles)
        return m_powerProfiles->activeProfile() == "power-saver";
    return m_battery && m_battery->isAvailable() && m_battery->onBattery();
}

double PowerQualityController::frameRateCapHz() const
{
    switch (m_level) {
    case PowerQuality::Saver:
        return 30;
    case PowerQuality::Balanced:
        return 60;
    case PowerQuality::Full:
        break;
    }
    return 0;
}

double PowerQualityController::interactiveFrameRateCapHz() const
{
    return m_level == PowerQuality::Saver ? 60 : frameRateCapHz();
}

PowerQuality PowerQualityController::resolve() const
{
    if (m_override == "full")
        return PowerQuality::Full;
    if (m_override == "balanced")
        return PowerQuality::Balanced;
    if (m_override == "saver")
        return PowerQuality::Saver;

    const std::string profile = m_powerProfiles ? m_powerProfiles->activeProfile() : std::string();
    if (profile == "power-saver")
        return PowerQuality::Saver;
    if (profile == "balanced")
        return PowerQuality::Balanced;
    if (profile == "performance")
        return PowerQuality::Full;
    // Without a profile daemon, running on the battery is reason enough; on
    // the mains nothing changes.
    if (m_battery && m_battery->isAvailable() && m_battery->onBattery())
        return PowerQuality::Saver;
    return PowerQuality::Full;
}

void PowerQualityController::refresh()
{
    const PowerQuality level = resolve();
    if (level == m_level)
        return;
    m_level = level;
    CF_INFO(cfPowerQuality) << "Power quality is now" << name(level);
    levelChanged(level);
}

} // namespace cutefish::core
