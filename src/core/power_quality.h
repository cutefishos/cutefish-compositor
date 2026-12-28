// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_CORE_POWER_QUALITY_H_
#define CUTEFISH_CORE_POWER_QUALITY_H_

#include <memory>
#include <string>
#include <vector>

#include "base/dbus.h"
#include "base/signal.h"

namespace cutefish::powerprofiles {
class PowerProfiles;
}

namespace cutefish::upower {
class BatteryStatus;
}

namespace cutefish::core {

// What the compositor trades for battery life.
enum class PowerQuality {
    // Everything the theme asks for, at the display's rate.
    Full,
    // The theme as it is, at the display's rate.
    Balanced,
    // No backdrop capture; decorative frames at up to 30 Hz, interactive at 60 Hz.
    Saver,
};

// Follows power-profiles-daemon and UPower, and reports the level they call
// for. compositor.conf's [Power] Quality overrides both: full, balanced,
// saver, or auto (the default).
class PowerQualityController
{
public:
    PowerQualityController();
    ~PowerQualityController();
    PowerQualityController(const PowerQualityController &) = delete;
    PowerQualityController &operator=(const PowerQualityController &) = delete;

    PowerQuality level() const { return m_level; }
    // Unlike the decorative fallback, the native startup policy must not use
    // a battery hint while the profile service's ownership is still unknown.
    bool startupSaverResolved() const;

    // The rate decorative frames are drawn at; zero follows the display. A
    // client's own frames, input and forced frames are never held back by it.
    double frameRateCapHz() const;
    double interactiveFrameRateCapHz() const;

    // What the sources say now.
    void refresh();

    base::Signal<PowerQuality> levelChanged;

private:
    PowerQuality resolve() const;

    PowerQuality m_level = PowerQuality::Full;
    bool m_profileOwnerKnown = false;
    bool m_qualitySettingKnown = true;
    // Empty for auto.
    std::string m_override;
    std::unique_ptr<powerprofiles::PowerProfiles> m_powerProfiles;
    std::unique_ptr<upower::BatteryStatus> m_battery;
    base::Subscription m_profileChanged;
    std::vector<base::Subscription> m_subscriptions;
    base::dbus::NameWatch m_profileOwner, m_batteryOwner;
};

} // namespace cutefish::core

#endif // CUTEFISH_CORE_POWER_QUALITY_H_
