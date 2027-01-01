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
using Layouts = std::vector<std::string>;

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
    const auto applier = [&applied](const std::string &name) {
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
    settings.setLayoutApplier([](const std::string &) {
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
    settings.setLayoutApplier([](const std::string &name) {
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
    const auto applier = [&applied](const std::string &name) {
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

TEST(KeyboardSettings, InheritsSystemGroupsVariantsAndNonGroupOptions)
{
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    const auto keyboard = directory.filePath("keyboard");
    ASSERT_TRUE(cutefish::base::file::writeAtomically(
            keyboard, "XKBLAYOUT=\"us,ru,de\" # positional groups\n"
                      "XKBVARIANT=\",,neo\"\n"
                      "XKBOPTIONS=\"caps:escape,grp:alt_shift_toggle,compose:ralt\"\n"));
    SystemKeyboardFilesGuard guard({keyboard});
    const auto file = directory.filePath("compositor.conf");
    KeyboardSettings settings(file);
    EXPECT_EQ(settings.layouts(), (Layouts {"us", "ru", "de-neo"}));
    EXPECT_EQ(settings.layout(), "us");
    EXPECT_EQ(settings.xkbOptions(), "caps:escape,compose:ralt");
    EXPECT_EQ(settings.layoutSwitchShortcut(), "Alt+Shift");

    Layouts applied;
    std::string current;
    settings.setLayoutsApplier([&](const Layouts &layouts, const std::string &active) {
        applied = layouts;
        current = active;
        return true;
    });
    EXPECT_EQ(applied, settings.layouts());
    ASSERT_TRUE(settings.cycleLayout());
    EXPECT_EQ(current, "ru");
    EXPECT_EQ(settings.layout(), "ru");
    ASSERT_TRUE(settings.setLayoutSwitchShortcut("Super+Space"));
    ASSERT_TRUE(settings.setLayout("fr"));
    ASSERT_TRUE(settings.setLayout({}));
    EXPECT_EQ(applied, (Layouts {"us", "ru", "de-neo"}));
    EXPECT_EQ(current, "us");
    KeyboardSettings reloaded(file);
    EXPECT_EQ(reloaded.layoutSwitchShortcut(), "Super+Space");
    EXPECT_EQ(reloaded.layouts(), settings.layouts());
    EXPECT_EQ(reloaded.xkbOptions(), settings.xkbOptions());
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
    settings.setLayoutApplier([](const std::string &name) { return name != "broken"; });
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

TEST(KeyboardSettings, LayoutsApplierRejectionIsAtomic)
{
    SystemKeyboardFilesGuard noSystemKeyboard;
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    const std::string file = directory.filePath("compositor.conf");
    KeyboardSettings settings(file);
    Layouts applied;
    std::string active = "?";
    settings.setLayoutsApplier([&](const Layouts &list, const std::string &current) {
        applied = list;
        active = current;
        return true;
    });
    ASSERT_TRUE(settings.setLayouts({"us", "de", "ru"}));
    EXPECT_EQ(settings.layout(), "us");
    applied.clear();
    active.clear();
    settings.setLayoutsApplier([&](const Layouts &list, const std::string &) {
        applied = list;
        return list != Layouts {"fr", "ua"};
    });
    EXPECT_FALSE(settings.setLayouts({"fr", "ua"}));
    EXPECT_EQ(applied, (Layouts {"fr", "ua"}));
    EXPECT_EQ(settings.layouts(), (Layouts {"us", "de", "ru"}));
    EXPECT_EQ(settings.layout(), "us");
    EXPECT_EQ(settings.savedLayout(), "us");
}

TEST(KeyboardSettings, LegacySetLayoutAppliesThroughLayoutsApplier)
{
    SystemKeyboardFilesGuard noSystemKeyboard;
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    KeyboardSettings settings(directory.filePath("compositor.conf"));
    Layouts applied;
    std::string active;
    settings.setLayoutsApplier([&](const Layouts &list, const std::string &current) {
        applied = list;
        active = current;
        return true;
    });
    EXPECT_TRUE(settings.setLayout("de-neo"));
    EXPECT_EQ(applied, (Layouts {"de-neo"}));
    EXPECT_EQ(active, "de-neo");
    EXPECT_EQ(settings.layouts(), (Layouts {"de-neo"}));
    EXPECT_EQ(settings.layout(), "de-neo");
    applied.clear();
    active.clear();
    EXPECT_TRUE(settings.setLayout({}));
    EXPECT_EQ(applied, (Layouts {"us"}));
    EXPECT_EQ(active, "us");
    EXPECT_EQ(settings.layouts(), (Layouts {"us"}));
    EXPECT_EQ(settings.layout(), "us");
}

TEST(KeyboardSettings, LayoutsKeepOneToFourUniqueOrderedVariants)
{
    SystemKeyboardFilesGuard noSystemKeyboard;
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    KeyboardSettings settings(directory.filePath("compositor.conf"));
    settings.setLayoutsApplier([](const Layouts &, const std::string &) { return true; });
    EXPECT_TRUE(settings.setLayouts({"de-neo"}));
    EXPECT_TRUE(settings.setLayouts({"de-neo", "us-intl", "ru"}));
    EXPECT_EQ(settings.layouts(), (Layouts {"de-neo", "us-intl", "ru"}));
    EXPECT_TRUE(settings.setLayouts({"us", "ru", "ua", "de-neo"}));
    EXPECT_EQ(settings.layouts(), (Layouts {"us", "ru", "ua", "de-neo"}));
    EXPECT_FALSE(settings.setLayouts({"us", "ru", "ua", "de-neo", "fr"}));
    EXPECT_FALSE(settings.setLayouts({"us", "us"}));
    EXPECT_FALSE(settings.setLayouts({}));
    EXPECT_EQ(settings.layouts(), (Layouts {"us", "ru", "ua", "de-neo"}));
}

TEST(KeyboardSettings, ReorderPreservesActiveLayout)
{
    SystemKeyboardFilesGuard noSystemKeyboard;
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    KeyboardSettings settings(directory.filePath("compositor.conf"));
    settings.setLayoutsApplier([](const Layouts &, const std::string &) { return true; });
    ASSERT_TRUE(settings.setLayouts({"us", "de", "ru"}));
    ASSERT_TRUE(settings.setLayout("de"));
    EXPECT_TRUE(settings.setLayouts({"ru", "de", "us"}));
    EXPECT_EQ(settings.layouts(), (Layouts {"ru", "de", "us"}));
    EXPECT_EQ(settings.layout(), "de");
    EXPECT_EQ(settings.savedLayout(), "de");
}

TEST(KeyboardSettings, CycleLayoutAdvancesAndWraps)
{
    SystemKeyboardFilesGuard noSystemKeyboard;
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    KeyboardSettings settings(directory.filePath("compositor.conf"));
    settings.setLayoutsApplier([](const Layouts &, const std::string &) { return true; });
    EXPECT_FALSE(settings.cycleLayout());
    ASSERT_TRUE(settings.setLayouts({"us", "de", "ru"}));
    ASSERT_TRUE(settings.setLayout("us"));
    EXPECT_TRUE(settings.cycleLayout());
    EXPECT_EQ(settings.layout(), "de");
    EXPECT_TRUE(settings.cycleLayout());
    EXPECT_EQ(settings.layout(), "ru");
    EXPECT_TRUE(settings.cycleLayout());
    EXPECT_EQ(settings.layout(), "us");
}

TEST(KeyboardSettings, LayoutsAndShortcutPersistAndFallbackOnReload)
{
    SystemKeyboardFilesGuard noSystemKeyboard;
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    const std::string file = directory.filePath("compositor.conf");
    {
        KeyboardSettings settings(file);
        settings.setLayoutsApplier([](const Layouts &, const std::string &) { return true; });
        ASSERT_TRUE(settings.setLayouts({"us", "ru"}));
        ASSERT_TRUE(settings.setLayout("us"));
        ASSERT_TRUE(settings.setLayoutSwitchShortcut("Alt+Shift"));
        settings.setRepeatEnabled(false);
        EXPECT_FALSE(settings.repeatEnabled());
        EXPECT_EQ(settings.layoutSwitchShortcut(), "Alt+Shift");
    }
    {
        KeyboardSettings restored(file);
        EXPECT_FALSE(restored.repeatEnabled());
        EXPECT_EQ(restored.layouts(), (Layouts {"us", "ru"}));
        EXPECT_EQ(restored.layout(), "us");
        EXPECT_EQ(restored.layoutSwitchShortcut(), "Alt+Shift");
        EXPECT_FALSE(restored.setLayoutSwitchShortcut("Invalid"));
        EXPECT_TRUE(restored.setLayoutSwitchShortcut("Ctrl+Shift"));
        EXPECT_EQ(restored.layoutSwitchShortcut(), "Ctrl+Shift");
        EXPECT_TRUE(restored.setLayoutSwitchShortcut("Super+Space"));
        EXPECT_EQ(restored.layoutSwitchShortcut(), "Super+Space");
    }
    {
        Settings stored(file);
        stored.setValue("Keyboard/layouts", Layouts {"us", "ru", "ru"});
        ASSERT_TRUE(stored.sync());
    }
    {
        KeyboardSettings invalid(file);
        EXPECT_EQ(invalid.layouts().size(), 1u);
        EXPECT_EQ(invalid.layout(), invalid.layouts().front());
    }
    {
        Settings stored(file);
        stored.setValue("Keyboard/layouts", Layouts {"us", "ru"});
        stored.setValue("Keyboard/layout", "us");
        stored.setValue("Keyboard/layoutSwitchShortcut", "Alt+Shift");
        ASSERT_TRUE(stored.sync());
    }
    {
        KeyboardSettings restored(file);
        restored.setLayoutsApplier([](const Layouts &list, const std::string &) { return list.size() == 1; });
        EXPECT_EQ(restored.layouts(), (Layouts {"us"}));
        EXPECT_EQ(restored.layout(), "us");
    }
    {
        KeyboardSettings restored(file);
        restored.setLayoutsApplier([](const Layouts &, const std::string &) { return true; });
        EXPECT_EQ(restored.layouts(), (Layouts {"us"}));
        EXPECT_EQ(restored.layout(), "us");
    }
}

TEST(KeyboardSettings, DBusLayoutPropertiesMethodsAndBooleanSetters)
{
    EventLoop loop;
    TemporaryDirectory directory;
    ASSERT_TRUE(directory.isValid());
    KeyboardSettings settings(directory.filePath("compositor.conf"));
    settings.setLayoutsApplier([](const Layouts &, const std::string &) { return true; });
    ASSERT_TRUE(settings.registerService());
    RemoteObject proxy(loop, "org.cutefish.Keyboard1", "/org/cutefish/Keyboard1",
                       "org.cutefish.Keyboard1");
    ASSERT_TRUE(proxy.isValid());
    const auto invoke = [&proxy](const std::string &method, auto value) {
        const auto reply = proxy.call(method, value);
        EXPECT_FALSE(reply.isError()) << method << ": " << reply.error().message;
        return reply;
    };
    EXPECT_EQ(invoke("setLayouts", Layouts {"us", "ru"}).value<bool>(), true);
    EXPECT_EQ(proxy.property<Layouts>("layouts"), (Layouts {"us", "ru"}));
    EXPECT_EQ(proxy.property<std::string>("layoutSwitchShortcut"), "Super+Space");
    EXPECT_EQ(invoke("setLayoutSwitchShortcut", std::string("Ctrl+Shift")).value<bool>(), true);
    EXPECT_EQ(proxy.property<std::string>("layoutSwitchShortcut"), "Ctrl+Shift");
    EXPECT_EQ(invoke("setLayoutSwitchShortcut", std::string("CapsLock")).value<bool>(), false);
    EXPECT_EQ(invoke("setLayouts", Layouts {"us", "us"}).value<bool>(), false);
    const std::string xml = proxy.introspect();
    EXPECT_NE(xml.find(R"(<property name="layouts" type="as")"), std::string::npos) << xml;
    EXPECT_NE(xml.find(R"(<property name="layoutSwitchShortcut" type="s")"), std::string::npos) << xml;
    EXPECT_NE(xml.find("<method name=\"setLayouts\">"), std::string::npos) << xml;
    EXPECT_NE(xml.find("<method name=\"setLayoutSwitchShortcut\">"), std::string::npos) << xml;
}
