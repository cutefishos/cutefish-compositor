// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/menubar/wireless_status.h"

#include "base/dbus.h"
#include "cutefish/networkmanager/client.h"
#include "cutefish/networkmanager/handler.h"
#include "cutefish/networkmanager/wifi_utils.h"

namespace cutefish::shell {

namespace dbus = base::dbus;
namespace nm = networkmanager;

WirelessStatus::WirelessStatus()
    : m_client(nm::Client::instance())
    , m_handler(std::make_unique<nm::Handler>())
{
    m_subscriptions.push_back(m_client->changed.connect([this] {
        updateActiveConnection();
        changed();
    }));
    m_subscriptions.push_back(m_client->readyChanged.connect([this] {
        updateActiveConnection();
        changed();
    }));
    m_subscriptions.push_back(m_handler->hotspotActiveChanged.connect([this] { changed(); }));
    updateActiveConnection();
}

WirelessStatus::~WirelessStatus()
{
    m_subscriptions.clear();
}

bool WirelessStatus::ready() const
{
    return m_client->ready();
}

MenuBarIndicators::Network WirelessStatus::network() const
{
    MenuBarIndicators::Network network;
    network.wirelessHwEnabled = ready() && m_client->manager("WirelessHardwareEnabled").value<bool>(false);
    network.wirelessEnabled = ready() && m_client->manager("WirelessEnabled").value<bool>(false);
    network.hotspotActive = m_handler->hotspotActive();
    network.wirelessName = m_wirelessName;
    network.wirelessIcon = m_wirelessIcon;
    network.wired = m_wired;
    return network;
}

// A hotspot is not a network this machine is on.
void WirelessStatus::updateActiveConnection()
{
    std::string name;
    std::string icon;
    bool wired = false;
    if (ready()) {
        const auto primary = m_client->manager("PrimaryConnection").get<dbus::ObjectPath>();
        std::string chosen;
        std::string device;
        bool wiredActive = false;
        for (const std::string &active : m_client->activeConnections()) {
            if (m_client->property(active, nm::activeInterface, "Type").value<std::string>() == "802-3-ethernet"
                && m_client->property(active, nm::activeInterface, "State").value<uint32_t>()
                        == nm::ActiveActivated)
                wiredActive = true;
            const auto devices = m_client->property(active, nm::activeInterface, "Devices")
                                         .value<std::vector<dbus::ObjectPath>>();
            if (m_client->property(active, nm::activeInterface, "Type").value<std::string>() != "802-11-wireless"
                || m_client->property(active, nm::activeInterface, "State").value<uint32_t>()
                        != nm::ActiveActivated
                || devices.empty()
                || m_client->property(devices.front().path, nm::wirelessInterface, "Mode").value<uint32_t>()
                        == nm::ModeAp)
                continue;
            if (chosen.empty() || (primary && active == primary->path)) {
                chosen = active;
                device = devices.front().path;
            }
        }
        // A VPN on top hides the route underneath; a cable usually outranks Wi-Fi then.
        wired = wiredActive && !(primary && !chosen.empty() && primary->path == chosen);
        if (!chosen.empty()) {
            const auto accessPoint =
                    m_client->property(device, nm::wirelessInterface, "ActiveAccessPoint").get<dbus::ObjectPath>();
            const std::string path = accessPoint ? accessPoint->path : std::string();
            const auto bytes = m_client->property(path, nm::accessPointInterface, "Ssid")
                                       .value<std::vector<uint8_t>>();
            const std::string ssid(bytes.begin(), bytes.end());
            // A hidden network's access point has no name of its own; its profile does.
            name = nm::wifi::ssidHidden(ssid)
                    ? m_client->property(chosen, nm::activeInterface, "Id").value<std::string>()
                    : nm::wifi::ssidLabel(ssid);
            icon = nm::wifi::strengthIcon(
                    int(m_client->property(path, nm::accessPointInterface, "Strength").value<uint8_t>()));
        }
    }
    m_wirelessName = name;
    m_wirelessIcon = icon;
    m_wired = wired;
}

} // namespace cutefish::shell
