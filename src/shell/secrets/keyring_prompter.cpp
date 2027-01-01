// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/secrets/keyring_prompter.h"

#include <algorithm>

#include "base/event_loop.h"
#include "base/logging.h"
#include "core/main_loop.h"
#include "shell/secrets/keyring_exchange.h"

namespace cutefish::shell {

using base::dbus::ObjectPath;
using base::dbus::Variant;
using base::dbus::VariantMap;

static const base::LogCategory cfSecrets("cutefish.shell.secrets");

static const std::string kService = "org.gnome.keyring.SystemPrompter";
static const std::string kPath = "/org/gnome/keyring/Prompter";
static const std::string kInterface = "org.gnome.keyring.internal.Prompter";
static const std::string kCallbackInterface = "org.gnome.keyring.internal.Prompter.Callback";
static const std::string kFailed = "org.freedesktop.DBus.Error.Failed";
static const std::string kInvalidArguments = "org.freedesktop.DBus.Error.InvalidArgs";

struct KeyringPrompter::Client {
    std::string sender;
    std::string path;
    KeyringExchange exchange;
    Request request;
    // Told that its turn has come.
    bool started = false;
    // Has performed a prompt, answered or not.
    bool shown = false;
    bool pending = false;
    base::dbus::NameWatch watch;
    base::dbus::PendingCall readyCall;
};

KeyringPrompter::KeyringPrompter(base::dbus::Connection *bus)
    : m_bus(bus)
{
}

KeyringPrompter::~KeyringPrompter()
{
    if (!m_object)
        return;
    for (const auto &client : m_clients)
        m_bus->send(m_bus->newMethodCall(client->sender, client->path, kCallbackInterface, "PromptDone"));
    m_bus->releaseName(kService);
}

bool KeyringPrompter::registerService()
{
    if (!m_bus)
        return false;
    m_object = std::make_unique<base::dbus::Object>(m_bus, kPath, kInterface);
    m_object->addMethod("BeginPrompting", "o", "", [this](base::dbus::MethodCall &call) { begin(call); },
                        {{"callback"}, {}});
    m_object->addMethod("PerformPrompt", "osa{sv}s", "", [this](base::dbus::MethodCall &call) { perform(call); },
                        {{"callback", "type", "properties", "exchange"}, {}});
    m_object->addMethod("StopPrompting", "o", "", [this](base::dbus::MethodCall &call) { stop(call); },
                        {{"callback"}, {}});
    if (!m_object->publish()) {
        CF_WARNING(cfSecrets) << "Cannot export the keyring prompter";
        m_object.reset();
        return false;
    }
    // Queued: the bus may have started the keyring's own prompter before the
    // shell was up, and that one leaves when it is idle.
    m_bus->requestName(kService, 0);
    return true;
}

const KeyringPrompter::Request *KeyringPrompter::request() const
{
    return m_clients.empty() || !m_clients.front()->shown ? nullptr : &m_clients.front()->request;
}

bool KeyringPrompter::pending() const
{
    return !m_clients.empty() && m_clients.front()->pending;
}

KeyringPrompter::Client *KeyringPrompter::find(const std::string &sender, const std::string &path) const
{
    for (const auto &client : m_clients) {
        if (client->sender == sender && client->path == path)
            return client.get();
    }
    return nullptr;
}

void KeyringPrompter::begin(base::dbus::MethodCall &call)
{
    ObjectPath path;
    call.read(path);
    const std::string sender = call.message().sender();
    if (find(sender, path.path)) {
        call.replyError(kFailed, "Already prompting for this callback");
        return;
    }
    call.reply();

    Client *client = m_clients.emplace_back(std::make_unique<Client>()).get();
    client->sender = sender;
    client->path = path.path;
    std::weak_ptr<char> alive = m_alive;
    client->watch = m_bus->watchName(sender, [this, alive, sender, path](const std::string &owner) {
        if (alive.expired() || !owner.empty())
            return;
        if (Client *gone = find(sender, path.path))
            remove(gone, false);
    });
    startNext();
}

void KeyringPrompter::startNext()
{
    if (m_clients.empty() || m_clients.front()->started)
        return;
    m_clients.front()->started = true;
    reply(*m_clients.front(), {}, nullptr);
}

static void readText(const VariantMap &properties, const std::string &name, std::string &text)
{
    if (const auto it = properties.find(name); it != properties.end())
        text = it->second.value<std::string>();
}

static void readFlag(const VariantMap &properties, const std::string &name, bool &flag)
{
    if (const auto it = properties.find(name); it != properties.end())
        flag = it->second.value<bool>();
}

// Button labels may mark a mnemonic with an underscore; two stand for one.
static std::string withoutMnemonic(const std::string &label)
{
    std::string text;
    for (size_t i = 0; i < label.size(); ++i) {
        if (label[i] == '_' && ++i == label.size())
            break;
        text += label[i];
    }
    return text;
}

void KeyringPrompter::perform(base::dbus::MethodCall &call)
{
    ObjectPath path;
    std::string type;
    VariantMap properties;
    std::string exchange;
    call.read(path, type, properties, exchange);
    Client *client = find(call.message().sender(), path.path);
    if (!client || !client->started || client->pending) {
        call.replyError(kFailed, "It is not this callback's turn to prompt");
        return;
    }
    if ((type != "password" && type != "confirm") || !client->exchange.receive(exchange)) {
        call.replyError(kInvalidArguments, "Invalid prompt type or secret exchange");
        return;
    }
    call.reply();

    // Only what changed since the client's previous prompt is sent.
    Request &request = client->request;
    request.confirm = type == "confirm";
    readText(properties, "title", request.title);
    readText(properties, "message", request.message);
    readText(properties, "description", request.description);
    readText(properties, "warning", request.warning);
    readText(properties, "choice-label", request.choiceLabel);
    readText(properties, "continue-label", request.continueLabel);
    readText(properties, "cancel-label", request.cancelLabel);
    for (std::string *label : {&request.choiceLabel, &request.continueLabel, &request.cancelLabel}) {
        *label = withoutMnemonic(*label);
    }
    readFlag(properties, "choice-chosen", request.choice);
    readFlag(properties, "password-new", request.newPassword);
    client->shown = true;
    client->pending = true;
    requestChanged.emit();
}

void KeyringPrompter::stop(base::dbus::MethodCall &call)
{
    ObjectPath path;
    call.read(path);
    call.reply();
    if (Client *client = find(call.message().sender(), path.path))
        remove(client, true);
}

void KeyringPrompter::respond(const std::string &password, bool choice)
{
    if (!pending())
        return;
    Client &client = *m_clients.front();
    client.pending = false;
    client.request.choice = choice;
    reply(client, "yes", client.request.confirm ? nullptr : &password);
}

void KeyringPrompter::cancel()
{
    if (m_clients.empty())
        return;
    Client &client = *m_clients.front();
    if (!client.pending) {
        remove(&client, true);
        return;
    }
    client.pending = false;
    reply(client, "no", nullptr);
}

void KeyringPrompter::reply(Client &client, const std::string &response, const std::string *password)
{
    base::dbus::Message message = m_bus->newMethodCall(client.sender, client.path, kCallbackInterface, "PromptReady");
    VariantMap properties;
    // The client unwraps two variants.
    if (response == "yes")
        properties["choice-chosen"] = base::dbus::Type<Variant>::toVariant(Variant(client.request.choice));
    // Zero makes the keyring daemon ask whether to go without a password.
    if (password && client.request.newPassword)
        properties["password-strength"] = base::dbus::Type<Variant>::toVariant(Variant(int32_t(!password->empty())));
    // Only the message that starts its turn has no response.
    message.append(response, properties,
                   response.empty() ? KeyringExchange::withoutKey()
                                    : client.exchange.send(password ? std::optional<std::string>(*password) : std::nullopt));
    std::weak_ptr<char> alive = m_alive;
    client.readyCall = m_bus->callAsync(message, [this, alive, sender = client.sender,
                                                  path = client.path](const base::dbus::Reply &reply) {
        if (alive.expired() || !reply.isError())
            return;
        if (Client *gone = find(sender, path))
            remove(gone, false);
    });
}

void KeyringPrompter::remove(Client *client, bool notify)
{
    const auto it = std::find_if(m_clients.begin(), m_clients.end(),
                                 [client](const auto &entry) { return entry.get() == client; });
    if (it == m_clients.end())
        return;
    if (notify)
        m_bus->send(m_bus->newMethodCall(client->sender, client->path, kCallbackInterface, "PromptDone"));
    const bool active = it == m_clients.begin();
    // Not from inside its own bus callbacks.
    std::shared_ptr<Client> doomed(std::move(*it));
    m_clients.erase(it);
    core::mainLoop()->post([doomed] {});
    if (!active)
        return;
    requestChanged.emit();
    startNext();
}

} // namespace cutefish::shell
