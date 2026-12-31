// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "input/keyboard_settings.h"

#include <gtest/gtest.h>

#include "base/event_loop.h"
#include "base/file.h"
#include "base/settings.h"
#include "input_test_util.h"

using cutefish::base::EventLoop;
using cutefish::base::Settings;
using cutefish::input::KeyboardSettings;
using cutefish::input::ShortcutConvention;
using cutefish::input::readSystemKeyboardLayout;
using cutefish::input::setSystemKeyboardFilesForTesting;
using input_test::RemoteObject;
using input_test::TemporaryDirectory;

namespace {

struct SystemKeyboardFilesGuard {
    explicit SystemKeyboardFilesGuard(std::vector<std::string> files = {})
    {
        setSystemKeyboardFilesForTesting(std::move(files));
    }

    ~SystemKeyboardFilesGuard()
    {
        setSystemKeyboardFilesForTesting(std::nullopt);
    }
};

} // namespace

TEST(KeyboardSettings, DefaultsAndClampedStoredValues)
{
    SystemKeyboardFilesGuard noSystemKeyboard;
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    const std::string file = directory.filePath("compositor.conf");
    {
        KeyboardSettings settings(file);
        EXPECT_TRUE(settings.repeatEnabled());
        EXPECT_EQ(settings.repeatDelay(), 500);
        EXPECT_EQ(settings.repeatInterval(), 40);
        EXPECT_FALSE(settings.layout().empty());
    }
    {
        Settings stored(file);
        stored.setValue("Keyboard/repeatDelay", 1);
        stored.setValue("Keyboard/repeatInterval", "fast");
    }
    KeyboardSettings settings(file);
    EXPECT_EQ(settings.repeatDelay(), KeyboardSettings::kMinRepeatDelayMs);
    EXPECT_EQ(settings.repeatInterval(), 40);
}

TEST(KeyboardSettings, RepeatPersistsAndNotifiesOnlyOnChanges)
{
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    const std::string file = directory.filePath("compositor.conf");
    {
        KeyboardSettings settings(file);
        int delay = 0;
        auto delayCounter = settings.repeatDelayChanged.connect([&delay] { ++delay; });
        int interval = 0;
        auto intervalCounter = settings.repeatIntervalChanged.connect([&interval] { ++interval; });
        int enabled = 0;
        auto enabledCounter = settings.repeatEnabledChanged.connect([&enabled] { ++enabled; });
        settings.setRepeatDelay(300);
        settings.setRepeatDelay(300);
        settings.setRepeatInterval(100000);
        settings.setRepeatEnabled(false);
        EXPECT_EQ(delay, 1);
        EXPECT_EQ(interval, 1);
        EXPECT_EQ(enabled, 1);
        EXPECT_EQ(settings.repeatInterval(), KeyboardSettings::kMaxRepeatIntervalMs);
    }
    KeyboardSettings restored(file);
    EXPECT_FALSE(restored.repeatEnabled());
    EXPECT_EQ(restored.repeatDelay(), 300);
    EXPECT_EQ(restored.repeatInterval(), KeyboardSettings::kMaxRepeatIntervalMs);
}

TEST(KeyboardSettings, LayoutIsSavedOnlyWhenItApplies)
{
    SystemKeyboardFilesGuard noSystemKeyboard;
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    const std::string file = directory.filePath("compositor.conf");
    std::vector<std::string> applied;
    const auto applier = [&applied](const std::string &name, const std::string &) {
        if (name == "broken")
            return false;
        applied.push_back(name);
        return true;
    };
    {
        KeyboardSettings settings(file);
        const std::string fallback = settings.layout();
        EXPECT_FALSE(settings.setLayout("de"));
        settings.setLayoutApplier(applier);
        EXPECT_TRUE(applied.empty());

        int changes = 0;
        auto changesCounter = settings.layoutChanged.connect([&changes] { ++changes; });
        EXPECT_FALSE(settings.setLayout("broken"));
        EXPECT_EQ(settings.layout(), fallback);
        EXPECT_TRUE(settings.setLayout("de-neo"));
        EXPECT_TRUE(settings.setLayout("de-neo"));
        EXPECT_EQ(changes, 1);
        EXPECT_EQ(settings.layout(), "de-neo");
    }
    applied.clear();
    {
        KeyboardSettings restored(file);
        restored.setLayoutApplier(applier);
        EXPECT_EQ(applied, std::vector<std::string> {"de-neo"});
        EXPECT_TRUE(restored.setLayout({}));
        EXPECT_NE(restored.layout(), "de-neo");
    }
    Settings stored(file);
    EXPECT_FALSE(stored.contains("Keyboard/layout"));
}

TEST(KeyboardSettings, ModelAndLayoutOrderSurviveRestartAndFailures)
{
    SystemKeyboardFilesGuard noSystemKeyboard;
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    const std::string file = directory.filePath("compositor.conf");
    std::string appliedLayout;
    std::string appliedModel;
    const auto apply = [&](const std::string &name, const std::string &model) {
        if (name == "broken" || model == "pc104")
            return false;
        appliedLayout = name;
        appliedModel = model;
        return true;
    };
    {
        KeyboardSettings settings(file);
        settings.setLayoutApplier(apply);
        EXPECT_FALSE(settings.nextLayout());
        EXPECT_FALSE(settings.removeLayout("us"));
        ASSERT_TRUE(settings.setModel("pc105"));
        EXPECT_FALSE(settings.setModel("not-a-real-model"));
        EXPECT_FALSE(settings.setModel("pc104"));
        EXPECT_EQ("pc105", settings.model());
        ASSERT_TRUE(settings.addLayout("ru"));
        ASSERT_TRUE(settings.addLayout("de-nodeadkeys"));
        EXPECT_FALSE(settings.addLayout("ru"));
        EXPECT_FALSE(settings.addLayout("ru,de"));
        EXPECT_FALSE(settings.addLayout("broken"));
        EXPECT_EQ("de-nodeadkeys", settings.layout());
        EXPECT_EQ("pc105", appliedModel);
        ASSERT_TRUE(settings.removeLayout("us"));
    }

    KeyboardSettings restored(file);
    restored.setLayoutApplier(apply);
    EXPECT_EQ((std::vector<std::string>{"ru", "de-nodeadkeys"}), restored.layouts());
    EXPECT_EQ("de-nodeadkeys", appliedLayout);
    EXPECT_EQ("pc105", appliedModel);
    ASSERT_TRUE(restored.nextLayout());
    EXPECT_EQ("ru", appliedLayout);
    ASSERT_TRUE(restored.nextLayout());
    EXPECT_EQ("de-nodeadkeys", appliedLayout);
    ASSERT_TRUE(restored.removeLayout("de-nodeadkeys"));
    EXPECT_EQ("ru", appliedLayout);
    EXPECT_FALSE(restored.removeLayout("ru"));
    ASSERT_TRUE(restored.setModel({}));
    EXPECT_TRUE(appliedModel.empty());
    EXPECT_TRUE(restored.setLayout({}));
    EXPECT_EQ("us", restored.layout());
    Settings stored(file);
    EXPECT_FALSE(stored.contains("Keyboard/layouts"));
    EXPECT_FALSE(stored.contains("Keyboard/model"));
}

TEST(KeyboardSettings, MigratesOneLayoutAndSkipsMissingVariants)
{
    SystemKeyboardFilesGuard noSystemKeyboard;
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    const std::string file = directory.filePath("compositor.conf");
    {
        Settings stored(file);
        stored.setValue("Keyboard/layout", "ru");
    }
    {
        KeyboardSettings settings(file);
        EXPECT_EQ((std::vector<std::string>{"ru"}), settings.layouts());
        settings.setLayoutApplier([](const auto &, const auto &) { return true; });
        ASSERT_TRUE(settings.addLayout("missing"));
        ASSERT_TRUE(settings.addLayout("de"));
    }
    KeyboardSettings restored(file);
    restored.setLayoutApplier([](const auto &name, const auto &) { return name != "missing"; });
    ASSERT_TRUE(restored.nextLayout());
    EXPECT_EQ("ru", restored.layout());
    ASSERT_TRUE(restored.nextLayout());
    EXPECT_EQ("de", restored.layout());
}

TEST(KeyboardSettings, ASavedLayoutThatNoLongerAppliesFallsBack)
{
    SystemKeyboardFilesGuard noSystemKeyboard;
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    const std::string file = directory.filePath("compositor.conf");
    {
        Settings stored(file);
        stored.setValue("Keyboard/layout", "broken");
    }
    KeyboardSettings settings(file);
    EXPECT_EQ(settings.layout(), "broken");
    int changes = 0;
        auto changesCounter = settings.layoutChanged.connect([&changes] { ++changes; });
    settings.setLayoutApplier([](const std::string &, const std::string &) {
        return false;
    });
    EXPECT_EQ(changes, 1);
    EXPECT_NE(settings.layout(), "broken");
}

TEST(KeyboardSettings, TheShortcutConventionIsSavedAndStartsAsCommand)
{
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    const std::string file = directory.filePath("compositor.conf");
    {
        KeyboardSettings settings(file);
        EXPECT_EQ(settings.shortcutConvention(), ShortcutConvention::Command);
        int changes = 0;
        auto changesCounter = settings.shortcutConventionChanged.connect([&changes] { ++changes; });
        EXPECT_FALSE(settings.setShortcutConvention("mac"));
        EXPECT_TRUE(settings.setShortcutConvention("pc"));
        EXPECT_TRUE(settings.setShortcutConvention("pc"));
        EXPECT_EQ(changes, 1);
    }
    {
        KeyboardSettings restored(file);
        EXPECT_EQ(restored.shortcutConvention(), ShortcutConvention::Pc);
        EXPECT_EQ(restored.shortcutConventionName(), "pc");
        EXPECT_TRUE(restored.setShortcutConvention("command"));
    }
    Settings stored(file);
    EXPECT_FALSE(stored.contains("Keyboard/shortcutConvention"));
}

TEST(KeyboardSettings, DBusPropertiesAndMethods)
{
    EventLoop loop;
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    KeyboardSettings settings(directory.filePath("compositor.conf"));
    settings.setLayoutApplier([](const std::string &name, const std::string &) {
        return name != "broken";
    });
    ASSERT_TRUE(settings.registerService());
    RemoteObject proxy(loop, "org.cutefish.Keyboard1", "/org/cutefish/Keyboard1",
                       "org.cutefish.Keyboard1");
    ASSERT_TRUE(proxy.isValid());
    const auto invoke = [&proxy](const std::string &method, auto value) {
        const auto reply = proxy.call(method, value);
        EXPECT_FALSE(reply.isError()) << method << ": " << reply.error().message;
        return reply;
    };
    invoke("setRepeatEnabled", false);
    invoke("setRepeatDelay", int32_t(250));
    invoke("setRepeatInterval", int32_t(25));
    EXPECT_EQ(invoke("setLayout", std::string("broken")).value<bool>(), false);
    EXPECT_EQ(invoke("setLayout", std::string("fr")).value<bool>(), true);
    EXPECT_EQ(invoke("setShortcutConvention", std::string("pc")).value<bool>(), true);
    EXPECT_EQ(proxy.property<bool>("repeatEnabled"), false);
    EXPECT_EQ(proxy.property<int32_t>("repeatDelay"), 250);
    EXPECT_EQ(proxy.property<int32_t>("repeatInterval"), 25);
    EXPECT_EQ(proxy.property<std::string>("layout"), "fr");
    EXPECT_EQ(proxy.property<std::string>("shortcutConvention"), "pc");
    EXPECT_EQ(invoke("setModel", std::string("pc105")).value<bool>(), true);
    EXPECT_EQ(proxy.property<std::string>("model"), "pc105");
    EXPECT_EQ(invoke("addLayout", std::string("ru")).value<bool>(), true);
    EXPECT_EQ(invoke("addLayout", std::string("de")).value<bool>(), true);
    EXPECT_EQ(proxy.property<std::vector<std::string>>("layouts"),
              (std::vector<std::string>{"fr", "ru", "de"}));
    EXPECT_EQ(invoke("removeLayout", std::string("de")).value<bool>(), true);
    EXPECT_EQ(proxy.property<std::string>("layout"), "fr");
}

// sd-bus names all arguments or none, so return values are "result".
TEST(KeyboardSettings, IntrospectionNamesTheArguments)
{
    EventLoop loop;
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    KeyboardSettings settings(directory.filePath("compositor.conf"));
    ASSERT_TRUE(settings.registerService());
    RemoteObject proxy(loop, "org.cutefish.Keyboard1", "/org/cutefish/Keyboard1",
                       "org.cutefish.Keyboard1");
    ASSERT_TRUE(proxy.isValid());
    const std::string xml = proxy.introspect();
    EXPECT_NE(xml.find("<method name=\"setRepeatDelay\">\n"
                       "   <arg type=\"i\" name=\"milliseconds\" direction=\"in\"/>\n"
                       "  </method>"),
              std::string::npos)
            << xml;
    EXPECT_NE(xml.find("<method name=\"setLayout\">\n"
                       "   <arg type=\"s\" name=\"name\" direction=\"in\"/>\n"
                       "   <arg type=\"b\" name=\"result\" direction=\"out\"/>\n"
                       "  </method>"),
              std::string::npos)
            << xml;
}

TEST(KeyboardSettings, ReadsSystemKeyboardLayoutFromDefaultKeyboard)
{
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    const std::string defaultKeyboard = directory.filePath("keyboard");
    const std::string vconsole = directory.filePath("vconsole.conf");

    ASSERT_TRUE(cutefish::base::file::writeAtomically(
            defaultKeyboard,
            "# KEYBOARD CONFIGURATION FILE\n"
            "XKBMODEL=\"pc105\"\n"
            "XKBLAYOUT=\"fr\"\n"
            "XKBVARIANT=\"mac\"\n"));
    {
        SystemKeyboardFilesGuard guard({defaultKeyboard, vconsole});
        EXPECT_EQ(readSystemKeyboardLayout(), "fr-mac");
    }

    ASSERT_TRUE(cutefish::base::file::writeAtomically(
            defaultKeyboard,
            "XKBLAYOUT=\"fr,us\"\n"
            "XKBVARIANT=\"oss,\"\n"));
    {
        SystemKeyboardFilesGuard guard({defaultKeyboard, vconsole});
        EXPECT_EQ(readSystemKeyboardLayout(), "fr-oss");
    }

    ASSERT_TRUE(cutefish::base::file::writeAtomically(
            defaultKeyboard,
            "XKBLAYOUT='fr,us'\n"
            "XKBVARIANT=',intl'\n"));
    {
        SystemKeyboardFilesGuard guard({defaultKeyboard, vconsole});
        EXPECT_EQ(readSystemKeyboardLayout(), "fr");
    }

    ASSERT_TRUE(cutefish::base::file::writeAtomically(
            defaultKeyboard,
            "XKBLAYOUT=us # comment\n"
            "XKBVARIANT=\n"));
    {
        SystemKeyboardFilesGuard guard({defaultKeyboard, vconsole});
        EXPECT_TRUE(readSystemKeyboardLayout().empty());
    }

    ASSERT_TRUE(cutefish::base::file::writeAtomically(
            vconsole,
            "KEYMAP=fr\n"
            "XKBLAYOUT=be\n"));
    {
        SystemKeyboardFilesGuard guard({directory.filePath("missing"), vconsole});
        EXPECT_EQ(readSystemKeyboardLayout(), "be");
    }
}

TEST(KeyboardSettings, SystemKeyboardLayoutAppliesWhenNoUserLayoutIsSaved)
{
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    const std::string keyboardFile = directory.filePath("keyboard");
    ASSERT_TRUE(cutefish::base::file::writeAtomically(
            keyboardFile,
            "XKBLAYOUT=\"fr\"\n"
            "XKBVARIANT=\"mac\"\n"));
    SystemKeyboardFilesGuard guard({keyboardFile});

    const std::string file = directory.filePath("compositor.conf");
    std::vector<std::string> applied;
    const auto applier = [&applied](const std::string &name, const std::string &) {
        applied.push_back(name);
        return true;
    };

    KeyboardSettings settings(file);
    EXPECT_EQ(settings.layout(), "fr-mac");
    EXPECT_TRUE(settings.savedLayout().empty());
    settings.setLayoutApplier(applier);
    EXPECT_EQ(applied, std::vector<std::string> {"fr-mac"});

    EXPECT_TRUE(settings.setLayout("us"));
    EXPECT_EQ(settings.layout(), "us");
    EXPECT_EQ(settings.savedLayout(), "us");
    EXPECT_EQ(applied.back(), "us");

    EXPECT_TRUE(settings.setLayout({}));
    EXPECT_EQ(settings.layout(), "fr-mac");
    EXPECT_TRUE(settings.savedLayout().empty());
    EXPECT_EQ(applied.back(), "fr-mac");

    Settings stored(file);
    EXPECT_FALSE(stored.contains("Keyboard/layout"));
}

TEST(KeyboardSettings, InvalidSystemKeyboardLayoutFallsBackToDefault)
{
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    const std::string keyboardFile = directory.filePath("keyboard");
    ASSERT_TRUE(cutefish::base::file::writeAtomically(keyboardFile, "XKBLAYOUT=\"broken\"\n"));
    SystemKeyboardFilesGuard guard({keyboardFile});

    KeyboardSettings settings(directory.filePath("compositor.conf"));
    EXPECT_EQ(settings.layout(), "broken");
    int changes = 0;
    auto changesCounter = settings.layoutChanged.connect([&changes] { ++changes; });
    settings.setLayoutApplier([](const std::string &name, const std::string &) { return name != "broken"; });
    EXPECT_EQ(changes, 1);
    EXPECT_EQ(settings.layout(), "us");
}

TEST(KeyboardSettings, NumLockDefaultsToOffAndPersists)
{
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    const std::string file = directory.filePath("compositor.conf");
    {
        KeyboardSettings settings(file);
        EXPECT_FALSE(settings.numLock());
        settings.setNumLock(true);
        EXPECT_TRUE(settings.numLock());
    }
    {
        KeyboardSettings restored(file);
        EXPECT_TRUE(restored.numLock());
        restored.setNumLock(false);
        EXPECT_FALSE(restored.numLock());
    }
    Settings stored(file);
    EXPECT_FALSE(stored.contains("Keyboard/numLock"));
    KeyboardSettings cleared(file);
    EXPECT_FALSE(cleared.numLock());
}
