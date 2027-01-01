// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_SECRETS_KEYRING_PROMPTER_H_
#define CUTEFISH_SHELL_SECRETS_KEYRING_PROMPTER_H_

#include <list>
#include <memory>
#include <string>

#include "base/dbus.h"
#include "base/signal.h"

namespace cutefish::shell {

// org.gnome.keyring.SystemPrompter: the keyring and other key stores ask
// for passwords through it. A client begins, is told when its turn comes, then
// performs one prompt after another until it stops. One client is shown at a
// time; the others wait.
class KeyringPrompter
{
public:
    struct Request {
        // A question without a password.
        bool confirm = false;
        bool newPassword = false;
        bool choice = false;
        std::string title;
        std::string message;
        std::string description;
        std::string warning;
        // Empty for no check box.
        std::string choiceLabel;
        std::string continueLabel;
        std::string cancelLabel;
    };

    explicit KeyringPrompter(base::dbus::Connection *bus);
    ~KeyringPrompter();

    KeyringPrompter(const KeyringPrompter &) = delete;
    KeyringPrompter &operator=(const KeyringPrompter &) = delete;

    bool registerService();

    // Null while no client has its turn. Between two prompts of a client the
    // answered one stays, with pending() false.
    const Request *request() const;
    bool pending() const;
    void respond(const std::string &password, bool choice);
    // Declines the prompt, or ends the client's turn between two prompts.
    void cancel();

    base::Signal<> requestChanged;

private:
    struct Client;

    Client *find(const std::string &sender, const std::string &path) const;
    void begin(base::dbus::MethodCall &call);
    void perform(base::dbus::MethodCall &call);
    void stop(base::dbus::MethodCall &call);
    void startNext();
    void reply(Client &client, const std::string &response, const std::string *password);
    void remove(Client *client, bool notify);

    base::dbus::Connection *m_bus;
    std::unique_ptr<base::dbus::Object> m_object;
    // The first one has its turn.
    std::list<std::unique_ptr<Client>> m_clients;
    std::shared_ptr<char> m_alive = std::make_shared<char>();
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_SECRETS_KEYRING_PROMPTER_H_
