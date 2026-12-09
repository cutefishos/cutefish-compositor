// SPDX-FileCopyrightText: 2026 Jordi Gomez <gnugomez@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "shell/controlcenter/privacy_panel.h"

#include <string>
#include <vector>

#include "base/i18n.h"
#include "shell/controlcenter/level_slider.h"
#include "shell/controlcenter/panel_style.h"
#include "ui/window.h"

using cutefish::i18n::format;
using cutefish::i18n::tr;

namespace cutefish::shell {

using namespace status_panel;

// The applications using a device, or none.
static std::string usersOf(const std::vector<DeviceUser> &users, bool DeviceUser::*device)
{
    std::string names;
    for (const DeviceUser &user : users) {
        if (!(user.*device))
            continue;
        if (!names.empty())
            names += ", ";
        names += user.name;
    }
    if (names.empty())
        return {};
    // TRANSLATORS: {names} are the applications using the camera or the microphone, joined by commas.
    return format(tr("In use by {names}"), {{"names", names}});
}

PrivacyPanel::PrivacyPanel(ControlCenterServices &services)
    : StatusPanelView(tr("Camera & Microphone"), tr("Privacy Settings"), "privacy", services)
{
    m_separator = body()->addChild<Separator>();
    m_camera = body()->addChild<PanelRow>();
    m_camera->setArtwork(panel::artwork("camera", true));
    m_camera->onClicked = [this] { this->services().setCameraEnabled(!this->services().cameraEnabled()); };
    m_microphone = body()->addChild<PanelRow>();
    m_microphone->setArtwork(panel::artwork("microphone", true));
    m_microphone->onClicked = [this] {
        this->services().setMicrophoneEnabled(!this->services().microphoneEnabled());
    };
    retranslate();
}

PrivacyPanel::~PrivacyPanel() = default;

void PrivacyPanel::retranslate()
{
    setTitles(tr("Camera & Microphone"), tr("Privacy Settings"));
    m_camera->setText(tr("Camera"));
    m_microphone->setText(tr("Microphone"));
    refresh();
}

void PrivacyPanel::refresh()
{
    ControlCenterServices &services = this->services();
    const std::vector<DeviceUser> users = services.deviceUsers();
    const auto update = [](PanelRow *row, bool enabled, const std::string &using_) {
        row->setActive(enabled);
        row->setDetail(!enabled ? tr("Off") : using_);
    };
    update(m_camera, services.cameraEnabled(), usersOf(users, &DeviceUser::camera));
    update(m_microphone, services.microphoneEnabled(), usersOf(users, &DeviceUser::microphone));
    contentChanged();
}

double PrivacyPanel::listLead() const
{
    return kHeaderLineGap - kHorizontalPadding + 1 + kHeaderLineGap - kBadgeInset;
}

double PrivacyPanel::bodyInkInset() const
{
    return kBadgeInset;
}

double PrivacyPanel::bodyHeight() const
{
    return listLead() + m_camera->heightForWidth(kWidth) + kListSpacing + m_microphone->heightForWidth(kWidth);
}

void PrivacyPanel::layoutBody(double top)
{
    const ui::Window *window = this->window();
    const double scale = window && window->scale() > 0 ? window->scale() : 1;
    const double lineY = snapToDevice(top - kHorizontalPadding + kHeaderLineGap, scale);
    m_separator->setGeometry({kHorizontalPadding, lineY, panelWidth() - 2 * kHorizontalPadding, 1});
    double y = top + listLead();
    for (PanelRow *row : {m_camera, m_microphone}) {
        const double height = row->heightForWidth(kWidth);
        row->setGeometry({kBackgroundMargin, y, panelWidth() - 2 * kBackgroundMargin, height});
        y += height + kListSpacing;
    }
}

} // namespace cutefish::shell
