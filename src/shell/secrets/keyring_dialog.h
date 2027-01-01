// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_SECRETS_KEYRING_DIALOG_H_
#define CUTEFISH_SHELL_SECRETS_KEYRING_DIALOG_H_

#include <string>

#include "shell/secrets/keyring_prompter.h"
#include "shell/secrets/secret_dialog.h"

namespace cutefish::ui {
class CheckBox;
class Label;
class TextField;
} // namespace cutefish::ui

namespace cutefish::shell {

class KeyringDialog final : public SecretDialog
{
public:
    KeyringDialog(Shell *shell, KeyringPrompter *prompter);

    static std::string title(const KeyringPrompter::Request &request);
    static std::string text(const KeyringPrompter::Request &request);

    // Another prompt while it is open starts with empty fields.
    void requestChanged();

    ui::TextField *passwordField() const { return m_password; }
    ui::TextField *repeatField() const { return m_repeat; }
    ui::Label *warning() const { return m_warning; }
    ui::CheckBox *choice() const { return m_choice; }
    ui::CheckBox *showPassword() const { return m_show; }

protected:
    void build(ui::View *frame) override;
    ui::View *initialFocus() const override;
    void accept() override;
    bool returnConfirms() const override;
    void update() override;
    void retranslateRows() override;

private:
    ui::TextField *addField(ui::View *frame);
    bool complete() const;
    void textChanged();
    void applyEcho();

    KeyringPrompter *m_prompter;
    ui::TextField *m_password = nullptr;
    ui::TextField *m_repeat = nullptr;
    ui::Label *m_warning = nullptr;
    ui::CheckBox *m_show = nullptr;
    ui::CheckBox *m_choice = nullptr;
    bool m_mismatch = false;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_SECRETS_KEYRING_DIALOG_H_
