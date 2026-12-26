// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <cmath>

#include "base/i18n.h"
#include "shell/controlcenter/level_slider.h"
#include "shell/controlcenter/panel_style.h"
#include "shell/controlcenter/status_panel.h"
#include "shell/controlcenter/tiles.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/scroll_view.h"
#include "ui/switch.h"
#include "ui/theme.h"
#include "ui/window.h"

using cutefish::i18n::tr;
using cutefish::i18n::trNoop;

namespace cutefish::shell {

using namespace status_panel;

// NetworkManager scans rarely while connected, so an open list asks for more.
static constexpr std::chrono::milliseconds kScanInterval {15000};

class Separator final : public ui::View
{
protected:
    void paint(ui::Painter &painter) override { painter.fillRect(localRect(), panel::textColor(this, 0.08)); }
};

class PanelRowList final : public ui::View
{
public:
    double heightForWidth(double) const override
    {
        double height = 0;
        int count = 0;
        for (const auto &child : children()) {
            if (!child->isVisible())
                continue;
            height += child->heightForWidth(kWidth);
            ++count;
        }
        return count > 0 ? height + (count - 1) * kListSpacing : 0;
    }

protected:
    void layout() override
    {
        double y = 0;
        for (const auto &child : children()) {
            if (!child->isVisible())
                continue;
            const double height = child->heightForWidth(kWidth);
            child->setGeometry({kBackgroundMargin, y, geometry().width - 2 * kBackgroundMargin, height});
            y += height + kListSpacing;
        }
    }
};

std::string ethernetStatus(NetworkDevices::Ethernet state)
{
    using Ethernet = NetworkDevices::Ethernet;
    switch (state) {
    case Ethernet::Connected:
        return tr("Connected");
    case Ethernet::Connecting:
        return tr("Connecting");
    case Ethernet::Disconnecting:
        return tr("Disconnecting");
    default:
        return tr("Disconnected");
    }
}

EthernetPanel::EthernetPanel(ControlCenterServices &services)
    : StatusPanelView(tr("Ethernet"), tr("Ethernet Settings"), "ethernet", services)
{
    m_ipv4 = body()->addChild<ui::Label>();
    m_ipv6 = body()->addChild<ui::Label>();
    m_ipv6->setWrap(true);
    m_ipv6->setWrapAnywhere(true);
    refresh();
}

void EthernetPanel::retranslate()
{
    setTitles(tr("Ethernet"), tr("Ethernet Settings"));
    refresh();
}

void EthernetPanel::refresh()
{
    const NetworkDevices devices = services().networkDevices();
    setTitleDetail(ethernetStatus(devices.ethernet));
    m_ipv4->setText(devices.ipv4);
    m_ipv6->setText(devices.ipv6);
    m_ipv4->setVisible(!devices.ipv4.empty());
    m_ipv6->setVisible(!devices.ipv6.empty());
    setBodyVisible(m_ipv4->isVisible() || m_ipv6->isVisible());
    contentChanged();
}

double EthernetPanel::bodyHeight() const
{
    double height = 0;
    for (const auto *label : {m_ipv4, m_ipv6}) {
        if (label->isVisible())
            height += label->heightForWidth(panelWidth() - 2 * kHorizontalPadding);
    }
    return height;
}

void EthernetPanel::layoutBody(double top)
{
    const double width = panelWidth() - 2 * kHorizontalPadding;
    for (auto *label : {m_ipv4, m_ipv6}) {
        if (!label->isVisible())
            continue;
        label->setColor(panel::ink(this));
        const double height = label->heightForWidth(width);
        label->setGeometry({kHorizontalPadding, top, width, height});
        top += height;
    }
}

NetworkPanel::NetworkPanel(ControlCenterServices &services)
    : StatusPanelView(tr("Wi-Fi"), tr("Wi-Fi Settings"), "wlan", services)
{
    m_switch = addChild<ui::Switch>();
    m_switch->setPadding({0, 0, 0, 0});
    m_switch->setLayoutHints({.preferredHeight = kHeaderHeight});
    m_switch->onToggled = [this](bool checked) {
        this->services().enableWireless(checked);
        if (checked)
            this->services().requestScan();
    };
    setAccessory(m_switch);

    m_separator = body()->addChild<Separator>();
    m_scroll = body()->addChild<ui::ScrollView>();
    m_scroll->setScrollDirections(false, true);
    m_list = m_scroll->setContent<PanelRowList>();
    m_hotspot = m_list->addChild<PanelRow>();
    m_hotspot->setGlyph("network-wireless-hotspot");
    m_hotspot->setActive(true);
    m_hotspot->setBold(true);
    m_hotspot->setDetail(tr("Hotspot"));
    m_hotspot->onClicked = [this] { this->services().stopHotspot(); };

    m_scanTimer.setInterval(kScanInterval);
    m_scanTimer.onTimeout = [this] { this->services().requestScan(); };
    refresh();
}

NetworkPanel::~NetworkPanel() = default;

void NetworkPanel::opened()
{
    setShownForScans(true);
    if (services().wirelessEnabled())
        services().requestScan();
}

void NetworkPanel::retranslate()
{
    setTitles(tr("Wi-Fi"), tr("Wi-Fi Settings"));
    m_hotspot->setDetail(tr("Hotspot"));
    refresh();
}

void NetworkPanel::setShownForScans(bool shown)
{
    if (shown && services().wirelessEnabled())
        m_scanTimer.start();
    else
        m_scanTimer.stop();
}

void NetworkPanel::refresh()
{
    ControlCenterServices &services = this->services();
    m_switch->setEnabled(services.wirelessHardwareEnabled());
    m_switch->setChecked(services.wirelessEnabled());
    setShownForScans(isShown());

    m_hotspot->setVisible(services.hotspotActive());
    m_hotspot->setText(services.hotspotName());

    std::vector<WirelessNetwork> networks = services.wirelessNetworks();
    if (networks != m_networks) {
        while (m_rows.size() > networks.size()) {
            m_list->takeChild(m_rows.back());
            m_rows.pop_back();
        }
        while (m_rows.size() < networks.size()) {
            PanelRow *row = m_list->addChild<PanelRow>();
            const size_t index = m_rows.size();
            row->onClicked = [this, index] {
                if (index >= m_networks.size())
                    return;
                if (this->services().activateNetwork(m_networks[index]) && onCloseRequested)
                    onCloseRequested();
            };
            m_rows.push_back(row);
        }
        for (size_t i = 0; i < networks.size(); ++i) {
            const WirelessNetwork &network = networks[i];
            PanelRow *row = m_rows[i];
            const bool connected = network.state == WirelessNetwork::State::Activated;
            row->setGlyph(network.icon);
            row->setText(network.name);
            row->setActive(connected);
            row->setBold(connected);
            row->setBusy(network.state == WirelessNetwork::State::Activating);
            row->setLocked(network.security != WirelessNetwork::Security::None
                           && network.security != WirelessNetwork::Security::Unknown);
            row->setRowEnabled(connected || network.state == WirelessNetwork::State::Deactivated);
        }
        m_networks = std::move(networks);
        m_list->requestLayout();
    }
    setBodyVisible(services.wirelessEnabled() && (!m_networks.empty() || services.hotspotActive()));
    contentChanged();
}

double NetworkPanel::listHeight() const
{
    return m_list->heightForWidth(kWidth);
}

static constexpr double kHeaderLineGap = 14;

double NetworkPanel::listLead() const
{
    return kHeaderLineGap - kHorizontalPadding + 1 + kHeaderLineGap - kBadgeInset;
}

double NetworkPanel::bodyInkInset() const
{
    return kBadgeInset;
}

double NetworkPanel::bodyHeight() const
{
    const bool listed = !m_networks.empty() || services().hotspotActive();
    return listed ? listLead() + std::min(listHeight(), std::max(0.0, bodyMaximumHeight() - listLead())) : 0;
}

void NetworkPanel::layoutBody(double top)
{
    const bool listed = !m_networks.empty() || services().hotspotActive();
    m_scroll->setVisible(listed);
    m_separator->setVisible(listed);
    const double baseline = top - kHorizontalPadding;
    const double lineY = snapToDevice(baseline + kHeaderLineGap, windowScale(this));
    m_separator->setGeometry({kHorizontalPadding, lineY, panelWidth() - 2 * kHorizontalPadding, 1});
    const double height = std::min(listHeight(), std::max(0.0, bodyMaximumHeight() - listLead()));
    m_scroll->setGeometry({0, top + listLead(), panelWidth(), height});
}

VolumePanel::VolumePanel(ControlCenterServices &services)
    : StatusPanelView(tr("Sound"), tr("Sound Settings"), "sound", services)
{
    m_noOutput = body()->addChild<ui::Label>(tr("No output device"));
    m_slider = body()->addChild<LevelSlider>();
    m_slider->setRange(0, 1, 0.01);
    m_slider->onMoved = [this](double value) {
        if (!this->services().hasSink())
            return;
        this->services().setVolume(value);
        this->services().setMuted(value == 0);
    };
    if (isSeparate()) {
        // The modules' line, its knob always shown.
        m_slider->setLine(true);
        m_low = body()->addChild<SvgIcon>();
        m_high = body()->addChild<SvgIcon>();
    }
    // TRANSLATORS: the heading above the list of sound output devices.
    m_heading = body()->addChild<ui::Label>(tr("Output"));
    m_heading->setWeight(kDemiBold);
    m_separator = body()->addChild<Separator>();
    refresh();
}

VolumePanel::~VolumePanel() = default;

void VolumePanel::retranslate()
{
    setTitles(tr("Sound"), tr("Sound Settings"));
    m_noOutput->setText(tr("No output device"));
    // TRANSLATORS: the heading above the list of sound output devices.
    m_heading->setText(tr("Output"));
    refresh();
}

void VolumePanel::refresh()
{
    ControlCenterServices &services = this->services();
    const bool sink = services.hasSink();
    m_noOutput->setVisible(!sink);
    m_slider->setVisible(sink);
    m_slider->setValue(sink ? services.volume() : 0);
    m_slider->setIcon(panel::artwork(volumeIconName(sink, services.volume()), false));
    if (m_low) {
        m_low->setVisible(sink);
        m_high->setVisible(sink);
    }

    std::vector<AudioOutput> outputs = services.outputs();
    if (outputs != m_outputs) {
        while (m_rows.size() > outputs.size()) {
            body()->takeChild(m_rows.back());
            m_rows.pop_back();
        }
        while (m_rows.size() < outputs.size()) {
            PanelRow *row = body()->addChild<PanelRow>();
            row->setGlyph("audio-volume-high");
            const size_t index = m_rows.size();
            row->onClicked = [this, index] {
                if (index < m_outputs.size() && !m_outputs[index].isDefault)
                    this->services().setDefaultOutput(m_outputs[index].id);
            };
            m_rows.push_back(row);
        }
        for (size_t i = 0; i < outputs.size(); ++i) {
            m_rows[i]->setText(outputs[i].name);
            m_rows[i]->setActive(outputs[i].isDefault);
        }
        m_outputs = std::move(outputs);
    }
    m_heading->setVisible(!m_outputs.empty());
    contentChanged();
}

static constexpr double kOutputLineAbove = 14;
static constexpr double kOutputLineBelow = 10;

double VolumePanel::bodyInkInset() const
{
    if (!m_outputs.empty())
        return kBadgeInset;
    if (m_slider->isVisible())
        return 0;
    return m_noOutput->isVisible() ? descent(m_noOutput) : 0;
}

double VolumePanel::bodyHeight() const
{
    std::vector<double> heights;
    if (m_noOutput->isVisible())
        heights.push_back(m_noOutput->sizeHint().height);
    if (m_slider->isVisible())
        heights.push_back(LevelSlider::kHeight);
    if (!m_outputs.empty()) {
        heights.push_back(kOutputLineAbove - kSectionSpacing + 1 + kOutputLineBelow + m_heading->sizeHint().height);
        double rows = 0;
        for (const PanelRow *row : m_rows)
            rows += row->heightForWidth(kWidth);
        heights.push_back(rows + (m_rows.size() - 1) * kListSpacing);
    }
    double height = 0;
    for (double value : heights)
        height += value;
    return heights.empty() ? 0 : height + (heights.size() - 1) * kSectionSpacing;
}

static constexpr double kLowIcon = 14;
static constexpr double kHighIcon = 18;

void VolumePanel::layoutLine(double x, double y, double width)
{
    const bool white = panel::dark(this);
    const ui::Color tint = panel::textColor(this);
    m_low->setFile(panel::artwork("audio-volume-low-symbolic", white));
    m_high->setFile(panel::artwork("audio-volume-high-symbolic", white));
    m_low->setTint(tint);
    m_high->setTint(tint);
    const double centre = y + LevelSlider::kHeight / 2;
    const double spacing = ui::Theme::current().smallSpacing * 1.5;
    m_low->setGeometry({x, centre - kLowIcon / 2, kLowIcon, kLowIcon});
    m_high->setGeometry({x + width - kHighIcon, centre - kHighIcon / 2, kHighIcon, kHighIcon});
    const double left = x + kLowIcon + spacing;
    const double right = x + width - kHighIcon - spacing;
    m_slider->setGeometry({left, y, std::max(0.0, right - left), LevelSlider::kHeight});
}

void VolumePanel::layoutBody(double top)
{
    const double x = kHorizontalPadding;
    const double width = panelWidth() - 2 * kHorizontalPadding;
    double y = top;
    m_noOutput->setColor(panel::secondaryTextColor(this));
    m_heading->setColor(panel::secondaryTextColor(this));
    if (m_noOutput->isVisible()) {
        m_noOutput->setGeometry({x, y, width, m_noOutput->sizeHint().height});
        y += m_noOutput->sizeHint().height + kSectionSpacing;
    }
    if (m_slider->isVisible()) {
        if (m_low)
            layoutLine(x, y, width);
        else
            m_slider->setGeometry({x, y, width, LevelSlider::kHeight});
        y += LevelSlider::kHeight + kSectionSpacing;
    }
    m_separator->setVisible(!m_outputs.empty());
    if (m_outputs.empty())
        return;
    const double separator = snapToDevice(y - kSectionSpacing + kOutputLineAbove, windowScale(this));
    m_separator->setGeometry({x, separator, width, 1});
    y = separator + 1 + kOutputLineBelow;
    m_heading->setGeometry({x, y, width, m_heading->sizeHint().height});
    y += m_heading->sizeHint().height + kSectionSpacing;
    for (PanelRow *row : m_rows) {
        const double height = row->heightForWidth(kWidth);
        row->setGeometry({kBackgroundMargin, y, panelWidth() - 2 * kBackgroundMargin, height});
        y += height + kListSpacing;
    }
}

static std::string deviceArtwork(const std::string &icon)
{
    std::string path = icon.empty() ? std::string() : ui::themeIconPath(icon, int(kGlyphSize));
    if (path.empty())
        path = ui::themeIconPath("bluetooth", int(kGlyphSize));
    return path;
}

static constexpr std::chrono::milliseconds kRequestTimeout {5000};

BluetoothPanel::BluetoothPanel(ControlCenterServices &services)
    : StatusPanelView(tr("Bluetooth"), tr("Bluetooth Settings"), "bluetooth", services)
{
    m_switch = addChild<ui::Switch>();
    m_switch->setPadding({0, 0, 0, 0});
    m_switch->setLayoutHints({.preferredHeight = kHeaderHeight});
    m_switch->onToggled = [this](bool checked) {
        // BlueZ reports other changes before the adapter's power state follows.
        m_requested = checked;
        m_requestTimer.start();
        this->services().setBluetoothEnabled(checked);
        refresh();
    };
    setAccessory(m_switch);

    m_separator = body()->addChild<Separator>();
    m_scroll = body()->addChild<ui::ScrollView>();
    m_scroll->setScrollDirections(false, true);
    m_list = m_scroll->setContent<PanelRowList>();

    m_requestTimer.setSingleShot(true);
    m_requestTimer.setInterval(kRequestTimeout);
    m_requestTimer.onTimeout = [this] {
        m_requested.reset();
        refresh();
    };
    refresh();
}

BluetoothPanel::~BluetoothPanel() = default;

void BluetoothPanel::retranslate()
{
    setTitles(tr("Bluetooth"), tr("Bluetooth Settings"));
    refresh();
}

bool BluetoothPanel::shownEnabled() const
{
    return m_requested.value_or(services().bluetoothEnabled());
}

void BluetoothPanel::refresh()
{
    ControlCenterServices &services = this->services();
    if (m_requested && *m_requested == services.bluetoothEnabled()) {
        m_requested.reset();
        m_requestTimer.stop();
    }
    m_switch->setChecked(shownEnabled());

    std::vector<BluetoothDevice> devices = services.bluetoothDevices();
    if (devices != m_devices) {
        while (m_rows.size() > devices.size()) {
            m_list->takeChild(m_rows.back());
            m_rows.pop_back();
        }
        while (m_rows.size() < devices.size()) {
            PanelRow *row = m_list->addChild<PanelRow>();
            const size_t index = m_rows.size();
            row->onClicked = [this, index] {
                if (index < m_devices.size())
                    this->services().setBluetoothDeviceConnected(m_devices[index].path, !m_devices[index].connected);
            };
            m_rows.push_back(row);
        }
        for (size_t i = 0; i < devices.size(); ++i) {
            const BluetoothDevice &device = devices[i];
            PanelRow *row = m_rows[i];
            if (i >= m_devices.size() || device.icon != m_devices[i].icon)
                row->setArtwork(deviceArtwork(device.icon));
            row->setText(device.name);
            row->setActive(device.connected);
            row->setBold(device.connected);
            row->setBusy(device.busy);
            row->setRowEnabled(!device.busy);
            row->setTrailingText(device.batteryPercentage >= 0 ? std::to_string(device.batteryPercentage) + "%"
                                                               : std::string());
        }
        m_devices = std::move(devices);
        m_list->requestLayout();
    }
    setBodyVisible(shownEnabled() && !m_devices.empty());
    contentChanged();
}

double BluetoothPanel::listHeight() const
{
    return m_list->heightForWidth(kWidth);
}

double BluetoothPanel::listLead() const
{
    return kHeaderLineGap - kHorizontalPadding + 1 + kHeaderLineGap - kBadgeInset;
}

double BluetoothPanel::bodyInkInset() const
{
    return kBadgeInset;
}

double BluetoothPanel::bodyHeight() const
{
    if (m_devices.empty())
        return 0;
    return listLead() + std::min(listHeight(), std::max(0.0, bodyMaximumHeight() - listLead()));
}

void BluetoothPanel::layoutBody(double top)
{
    const bool listed = !m_devices.empty();
    m_separator->setVisible(listed);
    m_scroll->setVisible(listed);
    const double baseline = top - kHorizontalPadding;
    const double lineY = snapToDevice(baseline + kHeaderLineGap, windowScale(this));
    m_separator->setGeometry({kHorizontalPadding, lineY, panelWidth() - 2 * kHorizontalPadding, 1});
    const double height = std::min(listHeight(), std::max(0.0, bodyMaximumHeight() - listLead()));
    m_scroll->setGeometry({0, top + listLead(), panelWidth(), height});
}

static const char *const kProfiles[] = {"power-saver", "balanced", "performance"};
static const char *const kProfileNames[] = {trNoop("Power save"), trNoop("Balanced"), trNoop("Performance")};

BatteryPanel::BatteryPanel(ControlCenterServices &services)
    : StatusPanelView(tr("Battery"), tr("Battery Settings"), "battery", services)
{
    m_source = body()->addChild<ui::Label>();
    m_source->setWrap(true);
    m_state = body()->addChild<ui::Label>();
    m_state->setWrap(true);
    m_separator = body()->addChild<Separator>();
    m_heading = body()->addChild<ui::Label>(tr("Power Mode"));
    m_heading->setWeight(kDemiBold);
    for (size_t i = 0; i < std::size(kProfiles); ++i) {
        PanelRow *row = body()->addChild<PanelRow>();
        row->setArtwork(panel::artwork(std::string("power-profile-") + kProfiles[i]));
        row->setText(tr(kProfileNames[i]));
        row->onClicked = [this, i] { this->services().setPowerProfile(kProfiles[i]); };
        m_rows.push_back(row);
    }
    refresh();
}

BatteryPanel::~BatteryPanel() = default;

void BatteryPanel::retranslate()
{
    setTitles(tr("Battery"), tr("Battery Settings"));
    m_heading->setText(tr("Power Mode"));
    for (size_t i = 0; i < m_rows.size(); ++i)
        m_rows[i]->setText(tr(kProfileNames[i]));
    refresh();
}

void BatteryPanel::refresh()
{
    ControlCenterServices &services = this->services();
    setTitleDetail(std::to_string(services.chargePercent()) + "%");
    m_source->setText(services.onBattery() ? tr("Power Source: Battery") : tr("Power Source: Power Adapter"));
    const std::string state = services.batteryStatus();
    m_state->setText(state);
    m_state->setVisible(!state.empty());
    m_profiles = services.powerProfiles();
    const std::string current = services.powerProfile();
    for (size_t i = 0; i < m_rows.size(); ++i) {
        m_rows[i]->setVisible(std::find(m_profiles.begin(), m_profiles.end(), kProfiles[i]) != m_profiles.end());
        m_rows[i]->setActive(current == kProfiles[i]);
    }
    m_heading->setVisible(!m_profiles.empty());
    m_separator->setVisible(!m_profiles.empty());
    contentChanged();
}

double BatteryPanel::bodyInkInset() const
{
    if (!m_profiles.empty())
        return kBadgeInset;
    return descent(m_state->isVisible() ? m_state : m_source);
}

double BatteryPanel::bodyHeight() const
{
    const double width = kWidth - 2 * kHorizontalPadding;
    double height = m_source->heightForWidth(width);
    if (m_state->isVisible())
        height += 3 + m_state->heightForWidth(width);
    if (m_profiles.empty())
        return height;
    const double margin = std::max(0.0, kSeparatorSpacing - kSectionSpacing);
    height += kSectionSpacing + margin + 1 + margin;
    height += kSectionSpacing + m_heading->sizeHint().height;
    double rows = 0;
    int count = 0;
    for (const PanelRow *row : m_rows) {
        if (!row->isVisible())
            continue;
        rows += row->heightForWidth(kWidth);
        ++count;
    }
    if (count > 0)
        height += kSectionSpacing + rows + (count - 1) * kListSpacing;
    return height;
}

void BatteryPanel::layoutBody(double top)
{
    const double x = kHorizontalPadding;
    const double width = kWidth - 2 * kHorizontalPadding;
    m_source->setColor(panel::secondaryTextColor(this));
    m_state->setColor(panel::secondaryTextColor(this));
    m_heading->setColor(panel::secondaryTextColor(this));
    double y = top;
    const double sourceHeight = m_source->heightForWidth(width);
    m_source->setGeometry({x, y, width, sourceHeight});
    y += sourceHeight;
    if (m_state->isVisible()) {
        const double stateHeight = m_state->heightForWidth(width);
        m_state->setGeometry({x, y + 3, width, stateHeight});
        y += 3 + stateHeight;
    }
    if (m_profiles.empty())
        return;
    const double margin = std::max(0.0, kSeparatorSpacing - kSectionSpacing);
    const double separator = snapToDevice(y + kSectionSpacing + margin, windowScale(this));
    m_separator->setGeometry({x, separator, width, 1});
    y = separator + 1 + margin + kSectionSpacing;
    m_heading->setGeometry({x, y, width, m_heading->sizeHint().height});
    y += m_heading->sizeHint().height + kSectionSpacing;
    for (PanelRow *row : m_rows) {
        if (!row->isVisible())
            continue;
        const double height = row->heightForWidth(kWidth);
        row->setGeometry({kBackgroundMargin, y, kWidth - 2 * kBackgroundMargin, height});
        y += height + kListSpacing;
    }
}

namespace {

struct DisplayModeEntry {
    const char *id;
    const char *label;
    const char *detail;
    const char *glyph;
};

static const DisplayModeEntry kDisplayModes[] = {
        {"extend", trNoop("Extend"), trNoop("Use displays as one desktop"),
         "video-joined-displays-symbolic"},
        {"mirror", trNoop("Mirror"), trNoop("Show the same screen on both"),
         "view-mirror-symbolic"},
        {"external-only", trNoop("External Only"), trNoop("Use only the external display"),
         "video-display-symbolic"},
        {"internal-only", trNoop("Internal Only"), trNoop("Use only the built-in display"),
         "video-single-display-symbolic"},
};

} // namespace

DisplayPanel::DisplayPanel(ControlCenterServices &services)
    : StatusPanelView(tr("Display"), tr("Display Settings"), "display", services)
{
    m_modesHeading = body()->addChild<ui::Label>(tr("Display Mode"));
    m_modesHeading->setWeight(kDemiBold);
    for (const DisplayModeEntry &entry : kDisplayModes) {
        PanelRow *row = body()->addChild<PanelRow>();
        row->setGlyph(entry.glyph);
        row->setText(tr(entry.label));
        row->setDetail(tr(entry.detail));
        row->onClicked = [this, id = std::string(entry.id)] {
            this->services().setDisplayMode(id);
        };
        m_modeRows.push_back(row);
    }
    m_separator = body()->addChild<Separator>();
    m_displaysHeading = body()->addChild<ui::Label>(tr("Displays"));
    m_displaysHeading->setWeight(kDemiBold);
    refresh();
}

DisplayPanel::~DisplayPanel() = default;

void DisplayPanel::retranslate()
{
    setTitles(tr("Display"), tr("Display Settings"));
    m_modesHeading->setText(tr("Display Mode"));
    for (size_t i = 0; i < std::size(kDisplayModes); ++i) {
        m_modeRows[i]->setText(tr(kDisplayModes[i].label));
        m_modeRows[i]->setDetail(tr(kDisplayModes[i].detail));
    }
    m_displaysHeading->setText(tr("Displays"));
    refresh();
}

void DisplayPanel::refresh()
{
    ControlCenterServices &services = this->services();
    const std::string current = services.displayMode();
    std::string detail;
    for (size_t i = 0; i < std::size(kDisplayModes); ++i) {
        const bool active = current == kDisplayModes[i].id;
        m_modeRows[i]->setActive(active);
        m_modeRows[i]->setBold(active);
        if (active)
            detail = tr(kDisplayModes[i].label);
    }
    setTitleDetail(detail);

    const std::vector<DisplaySummary> displays = services.displays();
    if (displays != m_displays) {
        while (m_displayRows.size() > displays.size()) {
            body()->takeChild(m_displayRows.back());
            m_displayRows.pop_back();
        }
        while (m_displayRows.size() < displays.size()) {
            PanelRow *row = body()->addChild<PanelRow>();
            row->setRowEnabled(false);
            m_displayRows.push_back(row);
        }
        bool multiGpu = false;
        for (size_t i = 1; i < displays.size(); ++i) {
            if (!displays[i].gpu.empty() && !displays[0].gpu.empty()
                && displays[i].gpu != displays[0].gpu) {
                multiGpu = true;
                break;
            }
        }
        for (size_t i = 0; i < displays.size(); ++i) {
            const DisplaySummary &display = displays[i];
            PanelRow *row = m_displayRows[i];
            row->setGlyph(display.internal ? "video-single-display-symbolic"
                                           : "video-display-symbolic");
            row->setText(display.name);
            std::string sub;
            if (!display.connector.empty() && display.connector != display.name)
                sub = display.connector;
            if (multiGpu && !display.gpu.empty())
                sub = sub.empty() ? display.gpu : sub + " · " + display.gpu;
            row->setDetail(sub);
            row->setActive(display.enabled);
            row->setTrailingText(display.primary ? tr("Primary")
                                 : display.enabled ? tr("On")
                                                   : tr("Off"));
        }
        m_displays = displays;
    }
    const bool hasDisplays = !m_displays.empty();
    m_separator->setVisible(hasDisplays);
    m_displaysHeading->setVisible(hasDisplays);
    contentChanged();
}

double DisplayPanel::bodyInkInset() const
{
    return kBadgeInset;
}

double DisplayPanel::bodyHeight() const
{
    const double width = kWidth - 2 * kHorizontalPadding;
    double height = m_modesHeading->sizeHint().height;
    for (const PanelRow *row : m_modeRows)
        height += row->heightForWidth(kWidth);
    height += kSectionSpacing + (m_modeRows.size() - 1) * kListSpacing;
    if (!m_displayRows.empty()) {
        const double margin = std::max(0.0, kSeparatorSpacing - kSectionSpacing);
        height += kSectionSpacing + margin + 1 + margin;
        height += kSectionSpacing + m_displaysHeading->sizeHint().height;
        height += kSectionSpacing + (m_displayRows.size() - 1) * kListSpacing;
        for (const PanelRow *row : m_displayRows)
            height += row->heightForWidth(kWidth);
    }
    (void)width;
    return height;
}

void DisplayPanel::layoutBody(double top)
{
    const double x = kHorizontalPadding;
    const double width = kWidth - 2 * kHorizontalPadding;
    m_modesHeading->setColor(panel::secondaryTextColor(this));
    m_displaysHeading->setColor(panel::secondaryTextColor(this));
    double y = top;
    m_modesHeading->setGeometry({x, y, width, m_modesHeading->sizeHint().height});
    y += m_modesHeading->sizeHint().height + kSectionSpacing;
    for (PanelRow *row : m_modeRows) {
        const double height = row->heightForWidth(kWidth);
        row->setGeometry({kBackgroundMargin, y, kWidth - 2 * kBackgroundMargin, height});
        y += height + kListSpacing;
    }
    if (m_displayRows.empty())
        return;
    y -= kListSpacing;
    const double margin = std::max(0.0, kSeparatorSpacing - kSectionSpacing);
    const double separator = snapToDevice(y + kSectionSpacing + margin, windowScale(this));
    m_separator->setGeometry({x, separator, width, 1});
    y = separator + 1 + margin + kSectionSpacing;
    m_displaysHeading->setGeometry({x, y, width, m_displaysHeading->sizeHint().height});
    y += m_displaysHeading->sizeHint().height + kSectionSpacing;
    for (PanelRow *row : m_displayRows) {
        const double height = row->heightForWidth(kWidth);
        row->setGeometry({kBackgroundMargin, y, kWidth - 2 * kBackgroundMargin, height});
        y += height + kListSpacing;
    }
}

} // namespace cutefish::shell
