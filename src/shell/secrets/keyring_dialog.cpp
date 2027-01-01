// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/secrets/keyring_dialog.h"

#include <algorithm>

#include "base/i18n.h"
#include "ui/check_box.h"
#include "ui/dialog_window.h"
#include "ui/label.h"
#include "ui/text_field.h"

using cutefish::i18n::tr;

namespace cutefish::shell {

static constexpr const char *kPasswordCharacter = "\u25cf";

// Some clients leave their own program name as the title.
static bool programName(const std::string &title)
{
    return !title.empty() && std::all_of(title.begin(), title.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.';
    });
}

KeyringDialog::KeyringDialog(Shell *shell, KeyringPrompter *prompter)
    : SecretDialog(shell)
    , m_prompter(prompter)
{
}

std::string KeyringDialog::title(const KeyringPrompter::Request &request)
{
    if (!request.confirm && programName(request.title))
        return tr("Password Required");
    // A password prompt's message mostly says that a password is needed; its
    // title says what for. A question is in the message.
    const std::string &first = request.confirm ? request.message : request.title;
    const std::string &second = request.confirm ? request.title : request.message;
    return !first.empty() ? first : !second.empty() ? second : tr("Password Required");
}

std::string KeyringDialog::text(const KeyringPrompter::Request &request)
{
    if (!request.description.empty())
        return request.description;
    return request.message == title(request) ? std::string() : request.message;
}

ui::TextField *KeyringDialog::addField(ui::View *frame)
{
    ui::TextField *field = frame->addChild<ui::TextField>();
    field->setEchoMode(ui::TextField::EchoMode::Password);
    field->setPasswordCharacter(kPasswordCharacter);
    field->setInputHints(ui::SensitiveDataHint);
    field->setSelectByMouse(true);
    field->onTextChanged = [this] { textChanged(); };
    return field;
}

void KeyringDialog::build(ui::View *frame)
{
    m_mismatch = false;
    m_password = addField(frame);
    m_password->onAccepted = [this] {
        if (m_repeat->isVisible())
            m_repeat->setFocus();
        else
            accept();
    };
    m_repeat = addField(frame);
    m_repeat->onAccepted = [this] { accept(); };
    m_warning = frame->addChild<ui::Label>();
    m_warning->setWrap(true);
    m_show = frame->addChild<ui::CheckBox>(tr("Show password"));
    m_show->onToggled = [this](bool) { applyEcho(); };
    m_choice = frame->addChild<ui::CheckBox>(std::string());
    m_choice->setWrap(true);
    if (const KeyringPrompter::Request *request = m_prompter->request())
        m_choice->setChecked(request->choice);
    setRows({{m_password}, {m_repeat, 8}, {m_warning, 8}, {m_show, kSpacing - 8, false}, {m_choice, 8}});
}

ui::View *KeyringDialog::initialFocus() const
{
    const KeyringPrompter::Request *request = m_prompter->request();
    return request && request->confirm ? static_cast<ui::View *>(cancelButton()) : m_password;
}

bool KeyringDialog::returnConfirms() const
{
    const KeyringPrompter::Request *request = m_prompter->request();
    return request && !request->confirm;
}

bool KeyringDialog::complete() const
{
    const KeyringPrompter::Request *request = m_prompter->request();
    // A new keyring may go without a password; its owner asks again then.
    return request && m_prompter->pending()
           && (request->confirm || request->newPassword || !m_password->text().empty());
}

void KeyringDialog::textChanged()
{
    if (!primaryButton())
        return;
    if (m_mismatch) {
        m_mismatch = false;
        refresh();
    }
    primaryButton()->setEnabled(complete());
}

void KeyringDialog::applyEcho()
{
    for (ui::TextField *field : {m_password, m_repeat})
        field->setEchoMode(m_show->isChecked() ? ui::TextField::EchoMode::Normal : ui::TextField::EchoMode::Password);
}

void KeyringDialog::accept()
{
    if (!complete())
        return;
    const KeyringPrompter::Request *request = m_prompter->request();
    if (!request->confirm && request->newPassword && m_password->text() != m_repeat->text()) {
        m_mismatch = true;
        refresh();
        return;
    }
    m_prompter->respond(m_password->text(), m_choice->isChecked());
    // It stays until the client has checked the password.
    refresh();
}

void KeyringDialog::update()
{
    const KeyringPrompter::Request *request = m_prompter->request();
    if (!request)
        return;
    setTitle(title(*request));
    setText(text(*request));

    const bool asks = !request->confirm;
    m_password->setVisible(asks);
    m_password->setPlaceholder(request->newPassword ? tr("New password") : tr("Password"));
    m_repeat->setVisible(asks && request->newPassword);
    m_repeat->setPlaceholder(tr("Repeat password"));
    m_show->setVisible(asks);

    const std::string warning = m_mismatch ? tr("The passwords do not match.") : request->warning;
    m_warning->setText(warning);
    m_warning->setColor(ui::ColorId::DestructiveAction);
    m_warning->setVisible(!warning.empty());

    m_choice->setText(request->choiceLabel);
    m_choice->setVisible(!request->choiceLabel.empty());

    cancelButton()->setText(request->cancelLabel.empty() ? tr("Cancel") : request->cancelLabel);
    primaryButton()->setText(request->continueLabel.empty() ? tr("Continue") : request->continueLabel);
    primaryButton()->setEnabled(complete());
}

void KeyringDialog::retranslateRows()
{
    m_show->setText(tr("Show password"));
}

void KeyringDialog::requestChanged()
{
    const KeyringPrompter::Request *request = m_prompter->request();
    if (!request) {
        close();
        return;
    }
    if (isOpen()) {
        m_mismatch = false;
        m_password->clear();
        m_repeat->clear();
        m_show->setChecked(false);
        applyEcho();
        m_choice->setChecked(request->choice);
    }
    open();
}

} // namespace cutefish::shell
