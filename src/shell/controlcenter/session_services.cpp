// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/controlcenter/session_services.h"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <vector>

#include "base/dbus.h"
#include "base/logging.h"
#include "base/thread_pool.h"
#include "base/timer.h"
#include "cutefish/audio/audio_model.h"
#include "cutefish/audio/backend.h"
#include "cutefish/bluez/devices_model.h"
#include "cutefish/bluez/manager.h"
#include "cutefish/networkmanager/client.h"
#include "cutefish/networkmanager/handler.h"
#include "cutefish/networkmanager/hotspot.h"
#include "cutefish/networkmanager/network_model.h"
#include "cutefish/networkmanager/variants.h"
#include "cutefish/powerprofiles/power_profiles.h"
#include "cutefish/upower/battery_status.h"
#include "base/i18n.h"
#include "display/display_manager.h"
#include "display/display_mode_switch.h"
#include "shell/common/pending_calls.h"
#include "shell/notification/notification_settings.h"
#include "shell/shell.h"
#include "shell/menubar/menu_bar.h"
#include "shell/menubar/wireless_status.h"

namespace cutefish::shell {

namespace dbus = base::dbus;
namespace nm = networkmanager;

static const base::LogCategory cfControlCenter("cutefish.shell.controlcenter");

static const char kPrivacyService[] = "org.cutefish.Privacy";
static const char kPrivacyPath[] = "/org/cutefish/Privacy";
static const char kPrivacyInterface[] = "org.cutefish.Privacy";
// Read directly so that showing the switches starts no root process.
static const char kPrivacyState[] = "/var/lib/cutefish-privacy/";

struct PendingJoin {
    std::string accessPoint;
    std::string device;
    dbus::VariantMap properties;
};

class SessionServices final : public ControlCenterServices
{
public:
    SessionServices(Shell *shell, MenuBar &menuBar, NotificationSettings *notifications)
        : m_shell(shell)
        , m_menuBar(menuBar)
        , m_notifications(notifications)
        , m_client(nm::Client::instance())
        , m_wireless(std::make_unique<WirelessStatus>())
        , m_handler(&m_wireless->handler())
        , m_networks(std::make_unique<nm::NetworkModel>())
        , m_bluetooth(bluez::Manager::shared())
        , m_pairedDevices(std::make_unique<bluez::DevicesModel>(m_bluetooth))
        , m_audio(std::make_unique<audio::AudioModel>(audio::AudioObject::Sink, audio::Backend::shared()))
        , m_appearance(shell->bus(), "org.cutefish.Services", "/org/cutefish/Services/Appearance",
                       "org.cutefish.Services.Appearance")
        , m_displayConfig(shell->bus(), "org.cutefish.DisplayConfig", "/org/cutefish/DisplayConfig1",
                          "org.cutefish.DisplayConfig1")
        , m_privacy(dbus::Connection::system(), kPrivacyService, kPrivacyPath, kPrivacyInterface)
    {
        const auto notify = [this] { scheduleChanged(); };
        m_changedTimer.setSingleShot(true);
        m_changedTimer.setInterval(std::chrono::milliseconds(0));
        m_changedTimer.onTimeout = [this] { changed(); };

        if (m_client) {
            m_subscriptions.push_back(m_client->changed.connect([this] {
                joinScanned();
                scheduleChanged();
            }));
            m_subscriptions.push_back(m_client->readyChanged.connect(notify));
        }
        m_subscriptions.push_back(m_networks->changed.connect(notify));
        m_subscriptions.push_back(m_wireless->changed.connect([this] {
            settleWireless();
            scheduleChanged();
        }));
        m_subscriptions.push_back(m_handler->vpnFailed.connect(
                [this](const std::string &name, const std::string &message) { vpnFailed.emit(name, message); }));
        if (m_bluetooth) {
            m_subscriptions.push_back(m_bluetooth->changed.connect(notify));
            m_subscriptions.push_back(m_bluetooth->enabledChanged.connect(notify));
            m_subscriptions.push_back(m_bluetooth->adaptersChanged.connect(notify));
        }
        m_pairedDevices->setFilter(bluez::DevicesModel::PairedDevices);
        m_subscriptions.push_back(m_pairedDevices->rowsChanged.connect(notify));
        m_subscriptions.push_back(m_pairedDevices->dataChanged.connect(notify));
        m_subscriptions.push_back(m_audio->rowsChanged.connect(notify));
        m_subscriptions.push_back(m_audio->dataChanged.connect(notify));
        m_subscriptions.push_back(m_audio->defaultNodeChanged.connect(notify));
        if (m_notifications)
            m_subscriptions.push_back(m_notifications->doNotDisturbChanged.connect(notify));
        m_subscriptions.push_back(m_menuBar.mpris().currentChanged.connect(notify));
        m_subscriptions.push_back(m_menuBar.mpris().currentPlayerChanged.connect(notify));
        m_subscriptions.push_back(m_menuBar.brightness().valueChanged.connect(notify));
        m_subscriptions.push_back(m_menuBar.brightness().enabledChanged.connect(notify));
        m_subscriptions.push_back(m_menuBar.battery().changed.connect(notify));
        m_subscriptions.push_back(m_menuBar.powerProfiles().profilesChanged.connect(notify));
        m_subscriptions.push_back(m_menuBar.powerProfiles().activeProfileChanged.connect(notify));
        if (display::DisplayManager *displays = m_shell->displayManager())
            m_subscriptions.push_back(displays->displaysChanged.connect([this](uint64_t, uint64_t) { scheduleChanged(); }));

        m_matches.push_back(m_privacy.onSignal("cameraEnabledChanged", [this](const dbus::Message &message) {
            bool enabled = true;
            if (message.read(enabled) && enabled != m_cameraEnabled) {
                m_cameraEnabled = enabled;
                scheduleChanged();
            }
        }));
        m_matches.push_back(m_privacy.onSignal("microphoneEnabledChanged", [this](const dbus::Message &message) {
            bool enabled = true;
            if (message.read(enabled) && enabled != m_microphoneEnabled) {
                m_microphoneEnabled = enabled;
                scheduleChanged();
            }
        }));
        m_privacyState = base::runInThread(
                [] {
                    std::error_code error;
                    const std::string directory = kPrivacyState;
                    return std::pair<bool, bool>(!std::filesystem::exists(directory + "camera-off", error),
                                                 !std::filesystem::exists(directory + "microphone-off", error));
                },
                [this](std::pair<bool, bool> state) {
                    m_cameraEnabled = state.first;
                    m_microphoneEnabled = state.second;
                    scheduleChanged();
                });
    }

    ~SessionServices() override
    {
        m_subscriptions.clear();
        m_matches.clear();
    }

    NetworkDevices networkDevices() const override
    {
        using Ethernet = NetworkDevices::Ethernet;
        NetworkDevices devices;
        if (!m_client || !m_client->ready())
            return devices;

        std::string wired;
        for (const auto &path : m_client->devices()) {
            const auto type = m_client->deviceType(path);
            if (type == nm::DeviceWifi)
                devices.wifi = true;
            if (type != nm::DeviceEthernet)
                continue;
            const auto carrier = m_client->property(path, "org.freedesktop.NetworkManager.Device.Wired", "Carrier");
            if (!nm::variants::toBool(carrier))
                continue;

            const auto state = m_client->deviceState(path);
            Ethernet status = Ethernet::Disconnected;
            if (state == nm::DeviceActivated)
                status = Ethernet::Connected;
            else if (state >= nm::DevicePrepare && state < nm::DeviceActivated)
                status = Ethernet::Connecting;
            else if (state == nm::DeviceDeactivating)
                status = Ethernet::Disconnecting;
            if (status > devices.ethernet) {
                devices.ethernet = status;
                wired = path;
            }
        }
        if (!wired.empty()) {
            const auto address = [&](const char *property, const std::string &interface) {
                using namespace nm::variants;
                const auto config = objectPath(m_client->property(wired, nm::deviceInterface, property));
                const auto addresses = toMapList(m_client->property(config, interface, "AddressData"));
                return addresses.empty() ? std::string() : toString(value(addresses.front(), "address"));
            };
            devices.ipv4 = address("Ip4Config", nm::ip4ConfigInterface);
            devices.ipv6 = address("Ip6Config", nm::ip6ConfigInterface);
        }
        return devices;
    }

    bool wirelessHardwareEnabled() const override { return m_wireless->network().wirelessHwEnabled; }

    bool wirelessEnabled() const override
    {
        return m_requestedWireless.value_or(m_wireless->network().wirelessEnabled);
    }

    bool hotspotActive() const override { return m_wireless->network().hotspotActive; }

    std::string hotspotName() const override
    {
        nm::HotspotConfiguration *configuration = nm::HotspotConfiguration::instance();
        return configuration ? configuration->name() : std::string();
    }

    std::string wirelessName() const override { return m_wireless->network().wirelessName; }
    std::string wirelessIcon() const override { return m_wireless->network().wirelessIcon; }
    bool wired() const override { return m_wireless->network().wired; }

    std::vector<WirelessNetwork> wirelessNetworks() const override
    {
        std::vector<WirelessNetwork> networks;
        for (const nm::NetworkItem &item : nm::listItems(m_networks->items(), nm::ConnectionType::Wireless)) {
            WirelessNetwork network;
            network.key = item.key;
            network.name = item.name;
            network.icon = item.icon;
            network.connectionPath = item.connectionPath;
            network.devicePath = item.devicePath;
            network.specificPath = item.specificPath;
            switch (item.connectionState) {
            case nm::ConnectionStatus::Activating:
                network.state = WirelessNetwork::State::Activating;
                break;
            case nm::ConnectionStatus::Activated:
                network.state = WirelessNetwork::State::Activated;
                break;
            case nm::ConnectionStatus::Deactivating:
                network.state = WirelessNetwork::State::Deactivating;
                break;
            default:
                network.state = WirelessNetwork::State::Deactivated;
                break;
            }
            switch (item.securityType) {
            case nm::SecurityType::None:
                network.security = WirelessNetwork::Security::None;
                break;
            case nm::SecurityType::Unknown:
                network.security = WirelessNetwork::Security::Unknown;
                break;
            case nm::SecurityType::StaticWep:
            case nm::SecurityType::WpaPsk:
            case nm::SecurityType::Wpa2Psk:
            case nm::SecurityType::Sae:
                network.security = WirelessNetwork::Security::Password;
                break;
            case nm::SecurityType::DynamicWep:
            case nm::SecurityType::Leap:
            case nm::SecurityType::WpaEap:
            case nm::SecurityType::Wpa2Eap:
            case nm::SecurityType::Wpa3SuiteB192:
                network.security = WirelessNetwork::Security::Enterprise;
                break;
            default:
                network.security = WirelessNetwork::Security::Other;
                break;
            }
            networks.push_back(std::move(network));
        }
        return networks;
    }

    // The switches show the requested state until NetworkManager reports it.
    void enableWireless(bool enable) override
    {
        m_requestedWireless = enable;
        ++m_wirelessRequests;
        scheduleChanged();
        m_handler->enableWireless(enable, [this](const dbus::Reply &reply) {
            --m_wirelessRequests;
            if (reply.isError())
                m_requestedWireless.reset();
            settleWireless();
            scheduleChanged();
        });
    }

    void requestScan() override { m_handler->requestScan(); }
    void stopHotspot() override { m_handler->stopHotspot(); }

    bool activateNetwork(const WirelessNetwork &network) override
    {
        if (network.state == WirelessNetwork::State::Activated) {
            m_handler->deactivateConnection(network.connectionPath, network.devicePath);
            return false;
        }
        if (!network.connectionPath.empty()) {
            m_handler->activateConnection(network.connectionPath, network.devicePath, network.specificPath);
            return false;
        }
        if (network.security == WirelessNetwork::Security::Enterprise) {
            whenScanned(network.specificPath);
            return true;
        }
        m_handler->addAndActivateConnection(network.devicePath, network.specificPath);
        return network.security == WirelessNetwork::Security::Password;
    }

    bool bluetoothAvailable() const override { return m_bluetooth && !m_bluetooth->adapters().empty(); }
    bool bluetoothEnabled() const override { return m_bluetooth && m_bluetooth->enabled(); }

    void setBluetoothEnabled(bool enabled) override
    {
        if (m_bluetooth)
            m_bluetooth->setEnabled(enabled);
    }

    std::vector<BluetoothDevice> bluetoothDevices() const override
    {
        std::vector<BluetoothDevice> devices;
        for (const auto &object : m_pairedDevices->devices()) {
            BluetoothDevice device;
            device.path = object->path();
            device.name = object->name();
            device.icon = object->icon();
            device.connected = object->connected();
            device.busy = object->busy();
            device.batteryPercentage = object->batteryPercentage();
            devices.push_back(std::move(device));
        }
        return devices;
    }

    void setBluetoothDeviceConnected(const std::string &path, bool connected) override
    {
        const std::shared_ptr<bluez::BluetoothObject> device = m_bluetooth ? m_bluetooth->object(path) : nullptr;
        if (!device || device->busy())
            return;
        if (connected)
            device->connectToDevice();
        else
            device->disconnectFromDevice();
    }

    void setDarkMode(bool dark) override { m_appearance.send("setDarkMode", dark); }

    bool doNotDisturb() const override { return m_notifications && m_notifications->doNotDisturb(); }

    void setDoNotDisturb(bool enabled) override
    {
        if (m_notifications)
            m_notifications->setDoNotDisturb(enabled);
    }

    bool cameraEnabled() const override { return m_cameraEnabled; }
    void setCameraEnabled(bool enabled) override { callPrivacy("setCameraEnabled", enabled); }
    bool microphoneEnabled() const override { return m_microphoneEnabled; }
    void setMicrophoneEnabled(bool enabled) override { callPrivacy("setMicrophoneEnabled", enabled); }

    std::vector<DeviceUser> deviceUsers() const override
    {
        return deviceUsersSource ? deviceUsersSource() : std::vector<DeviceUser>();
    }

    MediaState media() const override
    {
        MediaState state;
        const MprisPlayer *player = m_menuBar.mpris().current();
        if (!player || player->playbackStatus() == MprisPlayer::PlaybackStatus::Stopped)
            return state;
        state.hasPlayer = true;
        state.playing = player->playbackStatus() == MprisPlayer::PlaybackStatus::Playing;
        state.title = player->title();
        state.identity = player->identity();
        state.artist = player->artist();
        state.artUrl = player->artUrl();
        state.canControl = player->canControl();
        state.canGoPrevious = player->canGoPrevious();
        state.canGoNext = player->canGoNext();
        state.canPlay = player->canPlay();
        state.canPause = player->canPause();
        return state;
    }

    void mediaPrevious() override
    {
        if (MprisPlayer *player = m_menuBar.mpris().current())
            player->previous();
    }

    void mediaPlay() override
    {
        if (MprisPlayer *player = m_menuBar.mpris().current())
            player->play();
    }

    void mediaPause() override
    {
        if (MprisPlayer *player = m_menuBar.mpris().current())
            player->pause();
    }

    void mediaNext() override
    {
        if (MprisPlayer *player = m_menuBar.mpris().current())
            player->next();
    }

    bool brightnessEnabled() const override { return m_menuBar.brightness().isEnabled(); }
    int brightness() const override { return m_menuBar.brightness().value(); }
    void setBrightness(int value) override { m_menuBar.brightness().setValue(value); }

    bool hasExternalDisplay() const override
    {
        const display::DisplayManager *manager = m_shell->displayManager();
        return manager && manager->hardware()
                && display::hasInternalAndExternalDisplays(*manager->hardware());
    }

    std::string displayMode() const override
    {
        const display::DisplayManager *manager = m_shell->displayManager();
        if (!manager || !manager->hardware() || !manager->applied())
            return {};
        const auto mode = display::currentExternalDisplayMode(*manager->hardware(), *manager->applied());
        return mode ? display::externalDisplayModeName(*mode) : std::string();
    }

    std::vector<DisplaySummary> displays() const override
    {
        std::vector<DisplaySummary> result;
        const display::DisplayManager *manager = m_shell->displayManager();
        if (!manager || !manager->hardware() || !manager->applied())
            return result;
        const auto &hardware = *manager->hardware();
        const auto &applied = *manager->applied();
        for (const auto &physical : hardware.displays) {
            DisplaySummary summary;
            summary.id = physical.sessionId.value();
            summary.connector = physical.connectorName;
            summary.internal = physical.connectionType == display::DisplayConnectionType::Internal;
            if (summary.internal) {
                summary.name = i18n::tr("Built-in Display");
            } else if (!physical.model.empty()) {
                summary.name = physical.model;
            } else {
                summary.name = physical.connectorName;
            }
            if (!physical.devicePath.empty() && physical.devicePath != "virtual")
                summary.gpu = std::filesystem::path(physical.devicePath).filename().string();
            for (const auto &logical : applied.logicalDisplays) {
                if (logical.hasDestination(physical.sessionId)) {
                    summary.enabled = true;
                    summary.primary = logical.primary;
                    break;
                }
            }
            result.push_back(std::move(summary));
        }
        return result;
    }

    void setDisplayMode(const std::string &mode) override
    {
        if (m_displayConfig.isValid())
            m_displayConfig.send("SetDisplayMode", mode);
    }

    std::shared_ptr<audio::AudioObject> sink() const { return m_audio->defaultNode(); }
    bool hasSink() const override { return sink() != nullptr; }

    double volume() const override
    {
        const auto node = sink();
        return node ? node->volume() : 0;
    }

    bool muted() const override
    {
        const auto node = sink();
        return node && node->muted();
    }

    void setVolume(double volume) override
    {
        if (const auto node = sink())
            node->setVolume(volume);
    }

    void setMuted(bool muted) override
    {
        if (const auto node = sink())
            node->setMuted(muted);
    }

    std::vector<AudioOutput> outputs() const override
    {
        std::vector<AudioOutput> outputs;
        for (const auto &object : m_audio->objects())
            outputs.push_back({object->index(), object->displayName(), object->isDefault()});
        return outputs;
    }

    void setDefaultOutput(uint32_t id) override
    {
        for (const auto &object : m_audio->objects()) {
            if (object->index() == id)
                object->setDefault(true);
        }
    }

    int chargePercent() const override { return m_menuBar.battery().chargePercent(); }
    bool onBattery() const override { return m_menuBar.battery().onBattery(); }
    std::string batteryStatus() const override { return m_menuBar.battery().statusString(); }

    std::vector<std::string> powerProfiles() const override { return m_menuBar.powerProfiles().profiles(); }
    std::string powerProfile() const override { return m_menuBar.powerProfiles().activeProfile(); }

    void setPowerProfile(const std::string &profile) override
    {
        m_menuBar.powerProfiles().setActiveProfile(profile);
    }

    void openSettings(const std::vector<std::string> &arguments) override
    {
        m_shell->openSettings(arguments);
    }

private:
    void scheduleChanged()
    {
        if (!m_changedTimer.isActive())
            m_changedTimer.start();
    }

    void callPrivacy(const char *method, bool enabled)
    {
        m_calls.track([&](std::function<void()> finished) {
            return m_privacy.callAsync(
                    method,
                    [method = std::string(method), finished](const dbus::Reply &reply) {
                        if (reply.isError())
                            CF_WARNING(cfControlCenter) << "Privacy " << method << " failed: "
                                                        << reply.error().message;
                        finished();
                    },
                    enabled);
        });
    }

    void whenScanned(const std::string &accessPoint)
    {
        if (!m_client)
            return;
        const std::string scanned = m_client->scannedAccessPoint(accessPoint);
        if (!scanned.empty()) {
            openSettings({"--join-wifi", scanned});
            return;
        }
        if (!m_client->remembers(accessPoint))
            return;
        PendingJoin join {accessPoint, m_client->accessPointDevice(accessPoint),
                          m_client->properties(accessPoint, nm::accessPointInterface)};
        m_handler->requestScan(m_client->property(join.device, nm::deviceInterface, "Interface").value<std::string>());
        m_pendingJoins.push_back(std::move(join));
    }

    void settleWireless()
    {
        if (m_wirelessRequests == 0 && m_requestedWireless == m_wireless->network().wirelessEnabled)
            m_requestedWireless.reset();
    }

    void joinScanned()
    {
        for (auto it = m_pendingJoins.begin(); it != m_pendingJoins.end();) {
            const std::string scanned = m_client->listedAccessPoint(it->device, it->properties);
            if (scanned.empty() && m_client->remembers(it->accessPoint)) {
                ++it;
                continue;
            }
            if (!scanned.empty())
                openSettings({"--join-wifi", scanned});
            it = m_pendingJoins.erase(it);
        }
    }

    Shell *m_shell;
    MenuBar &m_menuBar;
    NotificationSettings *m_notifications;
    nm::Client *m_client;
    std::unique_ptr<WirelessStatus> m_wireless;
    nm::Handler *m_handler;
    std::unique_ptr<nm::NetworkModel> m_networks;
    std::shared_ptr<bluez::Manager> m_bluetooth;
    std::unique_ptr<bluez::DevicesModel> m_pairedDevices;
    std::unique_ptr<audio::AudioModel> m_audio;
    dbus::Proxy m_appearance;
    dbus::Proxy m_displayConfig;
    dbus::Proxy m_privacy;
    PendingCalls m_calls;
    base::Job m_privacyState;
    bool m_cameraEnabled = true;
    bool m_microphoneEnabled = true;
    std::vector<PendingJoin> m_pendingJoins;
    std::optional<bool> m_requestedWireless;
    int m_wirelessRequests = 0;
    base::Timer m_changedTimer;
    std::vector<base::Subscription> m_subscriptions;
    std::vector<dbus::Match> m_matches;
};

std::unique_ptr<ControlCenterServices> createSessionServices(Shell *shell, MenuBar &menuBar,
                                                             NotificationSettings *notifications)
{
    return std::make_unique<SessionServices>(shell, menuBar, notifications);
}

} // namespace cutefish::shell
