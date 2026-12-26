// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include "shell/controlcenter/control_center_services.h"

namespace cutefish::test {

class FakeServices final : public shell::ControlCenterServices
{
public:
    shell::NetworkDevices networkDevices() const override
    {
        return {wifiAdapter, ethernet, ipv4, ipv6};
    }

    bool wirelessHardwareEnabled() const override { return hardware; }
    bool wirelessEnabled() const override { return wireless; }
    bool hotspotActive() const override { return hotspot; }
    std::string hotspotName() const override { return "Laptop"; }
    std::string wirelessName() const override { return wireless ? "Office 5G" : ""; }
    std::string wirelessIcon() const override { return "network-wireless-connected-100"; }
    bool wired() const override { return false; }
    std::vector<shell::WirelessNetwork> wirelessNetworks() const override { return wireless ? networks : decltype(networks)(); }
    void enableWireless(bool enable) override { wireless = enable; changed(); }
    void requestScan() override { ++scans; }
    void stopHotspot() override { hotspot = false; changed(); }
    bool activateNetwork(const shell::WirelessNetwork &network) override
    {
        activated.push_back(network.name);
        return network.security == shell::WirelessNetwork::Security::Password && network.connectionPath.empty();
    }
    bool bluetoothAvailable() const override { return bluetoothAdapter; }
    bool bluetoothEnabled() const override { return bluetooth; }
    void setBluetoothEnabled(bool enabled) override
    {
        // BlueZ reports other changes before the adapter's power.
        if (!slowBluetooth)
            bluetooth = enabled;
        changed();
    }
    std::vector<shell::BluetoothDevice> bluetoothDevices() const override { return devices; }
    void setBluetoothDeviceConnected(const std::string &path, bool connected) override
    {
        connections.emplace_back(path, connected);
    }
    void setDarkMode(bool dark) override { darkRequested = dark ? 1 : 0; }
    bool doNotDisturb() const override { return dnd; }
    void setDoNotDisturb(bool enabled) override { dnd = enabled; changed(); }
    bool cameraEnabled() const override { return camera; }
    void setCameraEnabled(bool enabled) override { camera = enabled; changed(); }
    bool microphoneEnabled() const override { return microphone; }
    void setMicrophoneEnabled(bool enabled) override { microphone = enabled; changed(); }
    std::vector<shell::DeviceUser> deviceUsers() const override { return users; }
    shell::MediaState media() const override { return mediaState; }
    void mediaPrevious() override { media_.push_back("previous"); }
    void mediaPlay() override { media_.push_back("play"); }
    void mediaPause() override { media_.push_back("pause"); }
    void mediaNext() override { media_.push_back("next"); }
    bool brightnessEnabled() const override { return adjustable; }
    int brightness() const override { return brightnessValue; }
    void setBrightness(int value) override { brightnessValue = value; ++brightnessWrites; }
    bool hasSink() const override { return sink; }
    double volume() const override { return volumeValue; }
    bool muted() const override { return mutedValue; }
    void setVolume(double volume) override { volumeValue = volume; }
    void setMuted(bool muted) override { mutedValue = muted; }
    std::vector<shell::AudioOutput> outputs() const override { return outputList; }
    void setDefaultOutput(uint32_t id) override { defaultRequested = int(id); }
    int chargePercent() const override { return 80; }
    bool onBattery() const override { return false; }
    std::string batteryStatus() const override { return "Charging paused at 80%"; }
    std::vector<std::string> powerProfiles() const override { return profiles; }
    std::string powerProfile() const override { return profile; }
    void setPowerProfile(const std::string &value) override { profile = value; changed(); }
    bool hasExternalDisplay() const override { return externalDisplay; }
    std::string displayMode() const override { return activeDisplayMode; }
    std::vector<shell::DisplaySummary> displays() const override { return displayList; }
    void setDisplayMode(const std::string &mode) override
    {
        requestedDisplayMode = mode;
        activeDisplayMode = mode;
        changed();
    }
    void openSettings(const std::vector<std::string> &arguments) override { settings.push_back(arguments); }

    bool hardware = true;
    bool wifiAdapter = true;
    bool bluetoothAdapter = true;
    shell::NetworkDevices::Ethernet ethernet = shell::NetworkDevices::Ethernet::NoCarrier;
    std::string ipv4;
    std::string ipv6;
    bool wireless = true;
    bool hotspot = false;
    bool bluetooth = true;
    bool slowBluetooth = false;
    bool dnd = false;
    bool camera = false;
    bool microphone = false;
    int darkRequested = -1;
    int scans = 0;
    int brightnessValue = 63;
    int brightnessWrites = 0;
    bool adjustable = true;
    bool sink = true;
    double volumeValue = 0.36;
    bool mutedValue = false;
    int defaultRequested = -1;
    std::string profile = "balanced";
    std::vector<std::string> profiles {"power-saver", "balanced"};
    std::vector<shell::WirelessNetwork> networks;
    std::vector<std::string> activated;
    std::vector<shell::BluetoothDevice> devices;
    std::vector<std::pair<std::string, bool>> connections;
    std::vector<shell::DeviceUser> users;
    shell::MediaState mediaState;
    std::vector<std::string> media_;
    std::vector<shell::AudioOutput> outputList {{1, "Speakers", true}, {2, "HDMI", false}};
    bool externalDisplay = false;
    std::string activeDisplayMode = "extend";
    std::string requestedDisplayMode;
    std::vector<shell::DisplaySummary> displayList;
    std::vector<std::vector<std::string>> settings;
};

} // namespace cutefish::test
