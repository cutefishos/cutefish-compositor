// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <linux/input-event-codes.h>

#include "base/dbus.h"
#include "compositor/compositor.h"
#include "core/main_loop.h"
#include "input/input_manager.h"
#include "input/seat.h"
#include "loop_test_util.h"
#include "scene/node.h"
#include "scene/scene.h"
#include "shell/secrets/keyring_dialog.h"
#include "shell/secrets/keyring_exchange.h"
#include "shell/secrets/secret_prompts.h"
#include "shell/shell.h"
#include "shell/shell_window.h"
#include "shell_test_util.h"
#include "temporary_directory.h"
#include "ui/check_box.h"
#include "ui/dialog_window.h"
#include "ui/embedded_window.h"
#include "ui/keys.h"
#include "ui/label.h"
#include "ui/text_field.h"
#include "wm/window.h"
#include "wm/window_manager.h"

using namespace cutefish;
using base::dbus::MethodCall;
using base::dbus::ObjectPath;
using base::dbus::Variant;
using base::dbus::VariantMap;

namespace {

const std::string kService = "org.gnome.keyring.SystemPrompter";
const std::string kPath = "/org/gnome/keyring/Prompter";
const std::string kInterface = "org.gnome.keyring.internal.Prompter";
const base::Rect kOutput(0, 0, 1440, 960);

Variant text(const char *value)
{
    return Variant(std::string(value));
}

// What the keyring daemon does on its side.
class Client
{
public:
    explicit Client(const std::string &path = "/org/gnome/keyring/Prompt/p1")
        : bus(base::dbus::Connection::open(base::dbus::Connection::Bus::Session, core::mainLoop()))
        , m_path(path)
        , m_object(std::make_unique<base::dbus::Object>(bus.get(), path, kInterface + ".Callback"))
    {
        m_object->addMethod("PromptReady", "sa{sv}s", "", [this](MethodCall &call) {
            std::string exchanged;
            call.read(reply, properties, exchanged);
            valid = exchange.receive(exchanged);
            ++ready;
            if (refuse)
                call.replyError("org.freedesktop.DBus.Error.Failed", "No");
            else
                call.reply();
        });
        m_object->addMethod("PromptDone", "", "", [this](MethodCall &call) {
            ++done;
            call.reply();
        });
        m_object->publish();
    }

    // The error's name, empty when it went well.
    template<typename... Args>
    std::string call(const std::string &method, const Args &...args)
    {
        std::optional<std::string> error;
        base::dbus::Message message = bus->newMethodCall(kService, kPath, kInterface, method);
        message.append(ObjectPath {m_path}, args...);
        auto pending = bus->callAsync(message, [&error](const base::dbus::Reply &answer) {
            error = answer.isError() ? answer.error().name : std::string();
        });
        EXPECT_TRUE(test::runUntil([&error] { return error.has_value(); }));
        return error.value_or("timeout");
    }

    std::string begin() { return call("BeginPrompting"); }
    std::string perform(const std::string &type, const VariantMap &changed)
    {
        return call("PerformPrompt", type, changed, exchange.send());
    }
    std::string stop() { return call("StopPrompting"); }

    bool waitReady(int count)
    {
        return test::runUntil([this, count] { return ready == count; });
    }

    std::unique_ptr<base::dbus::Connection> bus;
    shell::KeyringExchange exchange;
    std::string reply;
    VariantMap properties;
    bool valid = false;
    bool refuse = false;
    int ready = 0;
    int done = 0;

private:
    std::string m_path;
    std::unique_ptr<base::dbus::Object> m_object;
};

class KeyringPrompterTest : public testing::Test
{
protected:
    scene::Scene scene;
    scene::Node *surfaceContainer = scene.root()->addChild(std::make_unique<scene::Node>("surfaces"));
    compositor::Compositor compositor {surfaceContainer};
    input::Seat seat {&compositor};
    input::InputManager input {&seat};
    wm::WindowManager manager {&compositor, &seat};
    test::TemporaryDirectory directory;
    std::unique_ptr<shell::Shell> shell;
    shell::KeyringDialog *dialog = nullptr;

    void SetUp() override
    {
        scene.setSize(kOutput.size());
        manager.setOutputBounds(kOutput);
        input.setBounds(kOutput.size());
        input.setEventSink(&manager);
        base::dbus::Connection *session = base::dbus::Connection::session(core::mainLoop());
        shell::ShellEnvironment environment {&compositor, &manager, &seat, session};
        environment.servicesSettings = directory.filePath("services.conf");
        shell = std::make_unique<shell::Shell>(environment);
        shell->setApplications(std::make_unique<test::FakeApplications>());
        shell->setTaskWindows(std::make_unique<test::FakeTaskWindows>());
        auto *prompts = shell->addComponent(
                std::make_unique<shell::SecretPrompts>(shell.get(), nullptr, session, nullptr));
        prompts->start();
        dialog = prompts->keyringDialog();
    }

    void TearDown() override
    {
        shell.reset();
        seat.shutdown();
    }

    bool waitOpen(bool open = true)
    {
        return test::runUntil([this, open] { return dialog->isOpen() == open; });
    }

    void press(uint32_t key)
    {
        ui::EmbeddedWindow *window = dialog->window()->window();
        window->key(ui::KeyEvent {key, KEY_ENTER, "\r"}, true);
        window->key(ui::KeyEvent {key, KEY_ENTER, "\r"}, false);
    }

    const VariantMap unlock {{"title", text("Unlock Login Keyring")},
                             {"message", text("Authentication required")},
                             {"description", text("The login keyring is locked.")},
                             {"continue-label", text("_Unlock")},
                             {"choice-label", text("Unlock at login")},
                             {"choice-chosen", Variant(false)}};
};

TEST(KeyringExchangeTest, CarriesASecretBothWays)
{
    shell::KeyringExchange first;
    shell::KeyringExchange second;
    EXPECT_TRUE(first.send("early").empty());
    ASSERT_TRUE(second.receive(first.send()));
    EXPECT_FALSE(second.secret());
    EXPECT_FALSE(second.receive(shell::KeyringExchange::withoutKey() + "secret=AAAA\niv=AAAA\n"));
    for (const std::string &secret : {std::string(), std::string("hunter22"), std::string(16, 'x'), std::string("\0é", 3)}) {
        const std::string message = second.send(secret);
        EXPECT_EQ(std::string::npos, message.find("hunter22"));
        ASSERT_TRUE(first.receive(message));
        EXPECT_EQ(secret, first.secret());
    }
    ASSERT_TRUE(second.receive(first.send("back")));
    EXPECT_EQ("back", second.secret());
}

// Peers disagree on whether the shared number's leading zero bytes count, so
// it must not have any. With the base as the peer's key it equals the public
// key that is sent: 192 bytes are 256 characters.
TEST(KeyringExchangeTest, PicksAKeyWithoutLeadingZeros)
{
    for (int i = 0; i < 1000; ++i) {
        shell::KeyringExchange exchange;
        ASSERT_TRUE(exchange.receive("[sx-aes-1]\npublic=Ag==\n"));
        const std::string message = exchange.send();
        const size_t start = message.find("public=") + 7;
        ASSERT_EQ(256u, message.find('\n', start) - start);
        ASSERT_NE('=', message[start + 255]);
    }
}

TEST(KeyringExchangeTest, RefusesMalformedMessages)
{
    shell::KeyringExchange exchange;
    EXPECT_FALSE(exchange.receive(""));
    EXPECT_FALSE(exchange.receive("[sx-aes-1]\n"));
    EXPECT_FALSE(exchange.receive("[other]\npublic=Ag==\n"));
    EXPECT_FALSE(exchange.receive("[sx-aes-1]\npublic=!!!!\n"));
    EXPECT_FALSE(exchange.receive("[sx-aes-1]\npublic=AQ==\n"));
    shell::KeyringExchange peer;
    ASSERT_TRUE(exchange.receive(peer.send()));
    EXPECT_FALSE(exchange.receive("[sx-aes-1]\nsecret=AAAA\niv=AAAA\n"));
    EXPECT_FALSE(exchange.receive("[sx-aes-1]\nsecret=AAAA\n"));
}

TEST(KeyringDialogTest, TitlesSayWhatThePasswordIsFor)
{
    shell::KeyringPrompter::Request request;
    request.title = "Unlock Keyring";
    request.message = "Authentication required";
    EXPECT_EQ("Unlock Keyring", shell::KeyringDialog::title(request));
    EXPECT_EQ("Authentication required", shell::KeyringDialog::text(request));
    request.title = "pinentry-gnome3";
    request.message = "Passphrase:";
    request.description = "Unlock the key";
    EXPECT_EQ("Password Required", shell::KeyringDialog::title(request));
    EXPECT_EQ("Unlock the key", shell::KeyringDialog::text(request));
    request = {};
    request.message = "Choose password for new keyring";
    EXPECT_EQ("Choose password for new keyring", shell::KeyringDialog::title(request));
    EXPECT_EQ("", shell::KeyringDialog::text(request));
}

TEST_F(KeyringPrompterTest, AWrongPasswordIsAskedForAgain)
{
    Client client;
    ASSERT_EQ("", client.begin());
    ASSERT_TRUE(client.waitReady(1));
    EXPECT_EQ("", client.reply);
    // The prompter waits for the client's key before it picks its own.
    EXPECT_FALSE(client.valid);
    EXPECT_FALSE(dialog->isOpen());

    ASSERT_EQ("", client.perform("password", unlock));
    ASSERT_TRUE(waitOpen());
    EXPECT_EQ("Unlock Login Keyring", dialog->window()->wmWindow()->title());
    EXPECT_TRUE(dialog->window()->wmWindow()->isProtectedFromControl());
    EXPECT_TRUE(dialog->passwordField()->hasFocus());
    EXPECT_FALSE(dialog->repeatField()->isVisible());
    EXPECT_FALSE(dialog->warning()->isVisible());
    EXPECT_FALSE(dialog->primaryButton()->isEnabled());
    EXPECT_EQ("org.freedesktop.DBus.Error.Failed", client.perform("password", {}));

    dialog->passwordField()->setText("wrong");
    dialog->choice()->setChecked(true);
    dialog->primaryButton()->onClicked();
    ASSERT_TRUE(client.waitReady(2));
    EXPECT_EQ("yes", client.reply);
    EXPECT_EQ("wrong", client.exchange.secret());
    const auto chosen = client.properties["choice-chosen"].get<Variant>();
    ASSERT_TRUE(chosen);
    EXPECT_TRUE(chosen->value<bool>());
    EXPECT_TRUE(dialog->isOpen());
    EXPECT_FALSE(dialog->primaryButton()->isEnabled());

    ASSERT_EQ("", client.perform("password", {{"warning", text("The unlock password was incorrect")}}));
    EXPECT_EQ("The unlock password was incorrect", dialog->warning()->text());
    EXPECT_TRUE(dialog->warning()->isVisible());
    EXPECT_EQ("", dialog->passwordField()->text());
    EXPECT_TRUE(dialog->choice()->isChecked());
    dialog->passwordField()->setText("right");
    dialog->passwordField()->onAccepted();
    ASSERT_TRUE(client.waitReady(3));
    EXPECT_EQ("right", client.exchange.secret());

    ASSERT_EQ("", client.stop());
    ASSERT_TRUE(test::runUntil([&client] { return client.done == 1; }));
    EXPECT_FALSE(dialog->isOpen());
}

TEST_F(KeyringPrompterTest, ANewPasswordIsTypedTwice)
{
    Client client;
    ASSERT_EQ("", client.begin());
    ASSERT_TRUE(client.waitReady(1));
    ASSERT_EQ("", client.perform("password", {{"title", text("New Keyring Password")}, {"password-new", Variant(true)}}));
    ASSERT_TRUE(waitOpen());
    EXPECT_TRUE(dialog->repeatField()->isVisible());
    dialog->passwordField()->setText("one");
    dialog->repeatField()->setText("two");
    dialog->primaryButton()->onClicked();
    EXPECT_TRUE(dialog->warning()->isVisible());
    EXPECT_EQ(1, client.ready);
    dialog->repeatField()->setText("one");
    EXPECT_FALSE(dialog->warning()->isVisible());
    dialog->primaryButton()->onClicked();
    ASSERT_TRUE(client.waitReady(2));
    EXPECT_EQ("one", client.exchange.secret());
    const auto strength = client.properties["password-strength"].get<Variant>();
    ASSERT_TRUE(strength);
    EXPECT_EQ(1, strength->value<int32_t>());

    ASSERT_EQ("", client.perform("confirm", {{"message", text("Store passwords unencrypted?")}}));
    EXPECT_EQ("Store passwords unencrypted?", dialog->window()->wmWindow()->title());
    EXPECT_FALSE(dialog->passwordField()->isVisible());
    EXPECT_FALSE(dialog->repeatField()->isVisible());
    EXPECT_TRUE(dialog->cancelButton()->hasFocus());
    press(ui::key::Return);
    test::runFor(std::chrono::milliseconds(50));
    EXPECT_EQ(2, client.ready);
    dialog->primaryButton()->onClicked();
    ASSERT_TRUE(client.waitReady(3));
    EXPECT_EQ("yes", client.reply);
    EXPECT_FALSE(client.exchange.secret());
}

TEST_F(KeyringPrompterTest, ReturnNeedsSomethingToConfirm)
{
    Client client;
    ASSERT_EQ("", client.begin());
    ASSERT_TRUE(client.waitReady(1));
    ASSERT_EQ("", client.perform("password", unlock));
    ASSERT_TRUE(waitOpen());
    dialog->choice()->setFocus();
    press(ui::key::Return);
    test::runFor(std::chrono::milliseconds(50));
    EXPECT_EQ(1, client.ready);
    dialog->passwordField()->setText("typed");
    press(ui::key::Return);
    ASSERT_TRUE(client.waitReady(2));
    EXPECT_EQ("typed", client.exchange.secret());
}

TEST_F(KeyringPrompterTest, ALongChoiceWraps)
{
    Client client;
    ASSERT_EQ("", client.begin());
    ASSERT_TRUE(client.waitReady(1));
    ASSERT_EQ("", client.perform("password", unlock));
    ASSERT_TRUE(waitOpen());
    const double height = dialog->window()->size().height();
    ASSERT_EQ("", client.stop());
    ASSERT_TRUE(waitOpen(false));

    ASSERT_EQ("", client.begin());
    ASSERT_TRUE(client.waitReady(2));
    VariantMap changed = unlock;
    changed["choice-label"] = text("Automatically unlock this keyring whenever I'm logged in");
    ASSERT_EQ("", client.perform("password", changed));
    ASSERT_TRUE(waitOpen());
    EXPECT_GT(dialog->window()->size().height(), height + 10);
}

TEST_F(KeyringPrompterTest, CancellingAnswersNo)
{
    Client client;
    ASSERT_EQ("", client.begin());
    ASSERT_TRUE(client.waitReady(1));
    ASSERT_EQ("", client.perform("password", unlock));
    ASSERT_TRUE(waitOpen());
    dialog->passwordField()->setText("typed");
    dialog->cancelButton()->onClicked();
    ASSERT_TRUE(client.waitReady(2));
    EXPECT_EQ("no", client.reply);
    EXPECT_FALSE(client.exchange.secret());
    EXPECT_FALSE(dialog->isOpen());
}

TEST_F(KeyringPrompterTest, ClosingBetweenTwoPromptsEndsTheTurn)
{
    Client client;
    ASSERT_EQ("", client.begin());
    ASSERT_TRUE(client.waitReady(1));
    ASSERT_EQ("", client.perform("password", unlock));
    ASSERT_TRUE(waitOpen());
    dialog->passwordField()->setText("typed");
    dialog->primaryButton()->onClicked();
    dialog->cancelButton()->onClicked();
    ASSERT_TRUE(test::runUntil([&client] { return client.done == 1; }));
    EXPECT_EQ("org.freedesktop.DBus.Error.Failed", client.perform("password", {}));
}

TEST_F(KeyringPrompterTest, ClientsTakeTurns)
{
    auto first = std::make_unique<Client>();
    Client second;
    Client third;
    ASSERT_EQ("", first->begin());
    EXPECT_EQ("org.freedesktop.DBus.Error.Failed", first->begin());
    ASSERT_TRUE(first->waitReady(1));
    ASSERT_EQ("", second.begin());
    ASSERT_EQ("", third.begin());
    EXPECT_EQ("org.freedesktop.DBus.Error.Failed", second.perform("password", unlock));
    ASSERT_EQ("", first->perform("password", unlock));
    ASSERT_TRUE(waitOpen());
    EXPECT_EQ(0, second.ready);

    // A client that is gone, and one that no longer wants its turn.
    second.refuse = true;
    first.reset();
    ASSERT_TRUE(waitOpen(false));
    ASSERT_TRUE(second.waitReady(1));
    ASSERT_TRUE(third.waitReady(1));
    ASSERT_EQ("", third.perform("password", unlock));
    EXPECT_TRUE(waitOpen());
}

} // namespace
