// SPDX-FileCopyrightText: 2026 Jordi Gomez <gnugomez@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#ifndef CUTEFISH_SHELL_CONTROLCENTER_PRIVACY_PANEL_H_
#define CUTEFISH_SHELL_CONTROLCENTER_PRIVACY_PANEL_H_

#include "shell/controlcenter/status_panel.h"

namespace cutefish::shell {

// The camera and the microphone, each allowed or not, with the applications
// using it now.
class PrivacyPanel : public StatusPanelView
{
public:
    explicit PrivacyPanel(ControlCenterServices &services);
    ~PrivacyPanel() override;

    void refresh() override;
    void retranslate() override;

    PanelRow *cameraRow() const { return m_camera; }
    PanelRow *microphoneRow() const { return m_microphone; }

protected:
    double bodyHeight() const override;
    void layoutBody(double top) override;
    double bodyInkInset() const override;

private:
    double listLead() const;

    Separator *m_separator;
    PanelRow *m_camera;
    PanelRow *m_microphone;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_CONTROLCENTER_PRIVACY_PANEL_H_
