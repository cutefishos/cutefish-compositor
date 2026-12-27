// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "accelerator_test_fixture.h"

TEST(Accelerator, IdentityIgnoresTheEvdevCodeAndTextNamesTheKey)
{
    const Accelerator a(XKB_KEY_q, KEY_Q, ControlDown | ShiftDown, Accelerator::KeyState::Pressed);
    const Accelerator b(XKB_KEY_q, ControlDown | ShiftDown);
    EXPECT_EQ(a, b);
    EXPECT_EQ(a.hash(), b.hash());
    EXPECT_NE(a, Accelerator(XKB_KEY_q, ControlDown | ShiftDown, Accelerator::KeyState::Released));
    EXPECT_EQ("Ctrl+Shift+Q", a.shortcutText());
    EXPECT_EQ("Meta+Up", Accelerator(XKB_KEY_Up, MetaDown).shortcutText());
    EXPECT_EQ("Up", keysymName(XKB_KEY_Up));
    EXPECT_EQ(XKB_KEY_XF86AudioRaiseVolume, keysymFromName("XF86AudioRaiseVolume"));
    EXPECT_TRUE(keysymText(XKB_KEY_Tab).empty());
    EXPECT_EQ("[", keysymText(XKB_KEY_bracketleft));
    EXPECT_EQ("\u00c9", keysymText(XKB_KEY_eacute));
    EXPECT_EQ("SS", keysymText(XKB_KEY_ssharp));
}

TEST(AcceleratorMap, PositionalLookupPinsPunctuationToTheUsLayout)
{
    AcceleratorMap<int> map;
    map.insertNew(Accelerator(XKB_KEY_bracketright, AltDown), 1);
    map.insertNew(Accelerator(XKB_KEY_semicolon, AltDown), 2);

    // A German layout has "+" where the US layout has "]".
    const Accelerator germanPlus(XKB_KEY_plus, KEY_RIGHTBRACE, AltDown,
                                 Accelerator::KeyState::Pressed);
    EXPECT_EQ(nullptr, map.find(germanPlus));
    map.setUsePositionalLookup(true);
    ASSERT_NE(nullptr, map.find(germanPlus));
    EXPECT_EQ(1, *map.find(germanPlus));

    // A French layout has "m" where the US layout has ";".
    const Accelerator frenchM(XKB_KEY_m, KEY_SEMICOLON, AltDown, Accelerator::KeyState::Pressed);
    EXPECT_EQ(nullptr, map.find(frenchM));
    EXPECT_EQ(0u, positionalUsKeysym(KEY_A, XKB_KEY_a));
}

TEST(AcceleratorMap, EraseRemovesWhatFindReturns)
{
    AcceleratorMap<int> map;
    map.insertNew(Accelerator(XKB_KEY_bracketright, AltDown), 1);
    map.insertNew(Accelerator(XKB_KEY_plus, AltDown), 2);
    map.setUsePositionalLookup(true);

    const Accelerator germanPlus(XKB_KEY_plus, KEY_RIGHTBRACE, AltDown,
                                 Accelerator::KeyState::Pressed);
    EXPECT_TRUE(map.erase(germanPlus));
    EXPECT_EQ(nullptr, map.find(germanPlus));
    ASSERT_NE(nullptr, map.find(Accelerator(XKB_KEY_plus, AltDown)));
    EXPECT_EQ(2, *map.find(Accelerator(XKB_KEY_plus, AltDown)));
}

namespace {

class CountingTarget : public AcceleratorTarget
{
public:
    explicit CountingTarget(bool handles)
        : handles(handles)
    {
    }

    bool acceleratorPressed(const Accelerator &) override
    {
        ++presses;
        return handles;
    }

    bool canHandleAccelerators() const override { return true; }

    bool handles;
    int presses = 0;
};

} // namespace

TEST(AcceleratorManager, LaterTargetsWinAndPriorityHandlersGoFirst)
{
    AcceleratorManager manager;
    const Accelerator accelerator(XKB_KEY_a, ControlDown);
    CountingTarget first(true), second(false), priority(true);
    manager.registerAccelerators({accelerator}, AcceleratorManager::NormalPriority, &first);
    manager.registerAccelerators({accelerator}, AcceleratorManager::NormalPriority, &second);
    EXPECT_TRUE(manager.process(accelerator));
    EXPECT_EQ(1, second.presses);
    EXPECT_EQ(1, first.presses);

    manager.registerAccelerators({accelerator}, AcceleratorManager::HighPriority, &priority);
    EXPECT_TRUE(manager.hasPriorityHandler(accelerator));
    EXPECT_TRUE(manager.process(accelerator));
    EXPECT_EQ(1, priority.presses);
    EXPECT_EQ(1, second.presses);

    manager.unregisterAll(&priority);
    manager.unregisterAccelerator(accelerator, &second);
    manager.unregisterAccelerator(accelerator, &first);
    EXPECT_FALSE(manager.isRegistered(accelerator));
    EXPECT_FALSE(manager.process(accelerator));
}

TEST(AcceleratorManager, UnregisteringByPositionRemovesTheUsKey)
{
    AcceleratorManager manager;
    manager.setUsePositionalLookup(true);
    const Accelerator usBracket(XKB_KEY_bracketright, AltDown);
    const Accelerator germanPlus(XKB_KEY_plus, KEY_RIGHTBRACE, AltDown,
                                 Accelerator::KeyState::Pressed);
    const Accelerator plainPlus(XKB_KEY_plus, AltDown);
    CountingTarget target(true), other(true);
    manager.registerAccelerators({usBracket}, AcceleratorManager::NormalPriority, &target);
    manager.registerAccelerators({plainPlus}, AcceleratorManager::NormalPriority, &other);
    ASSERT_TRUE(manager.isRegistered(germanPlus));

    manager.unregisterAccelerator(germanPlus, &target);
    EXPECT_FALSE(manager.isRegistered(usBracket));
    EXPECT_FALSE(manager.process(germanPlus));
    EXPECT_TRUE(manager.isRegistered(plainPlus));
    EXPECT_TRUE(manager.process(plainPlus));
    EXPECT_EQ(1, other.presses);
}

TEST(AcceleratorConfiguration, AddRemoveReplaceAndRestore)
{
    input_test::TemporaryDirectory directory;
    AcceleratorConfiguration configuration(directory.filePath("compositor.conf"));
    configuration.initialize();
    int updates = 0;
    auto counted = configuration.acceleratorsUpdated.connect([&updates] { ++updates; });

    const auto maximize = toActionId(AcceleratorAction::ToggleMaximized);
    const auto minimize = toActionId(AcceleratorAction::WindowMinimize);
    const Accelerator metaUp(XKB_KEY_Up, MetaDown);
    const Accelerator metaDown(XKB_KEY_Down, MetaDown);
    const Accelerator custom(XKB_KEY_k, MetaDown | ControlDown);

    ASSERT_TRUE(configuration.findAcceleratorAction(metaUp));
    EXPECT_EQ(AcceleratorAction::ToggleMaximized, *configuration.findAcceleratorAction(metaUp));
    EXPECT_FALSE(configuration.hasCustomAccelerators());

    EXPECT_EQ(AcceleratorConfigResult::Success, configuration.addUserAccelerator(maximize, custom));
    EXPECT_EQ(AcceleratorAction::ToggleMaximized, *configuration.findAcceleratorAction(custom));
    EXPECT_TRUE(configuration.hasCustomAccelerators());
    EXPECT_EQ(1, updates);

    EXPECT_EQ(AcceleratorConfigResult::Success,
              configuration.addUserAccelerator(maximize, metaDown));
    EXPECT_EQ(AcceleratorAction::ToggleMaximized, *configuration.findAcceleratorAction(metaDown));
    EXPECT_EQ(1u, configuration.acceleratorsForAction(minimize)->size());

    EXPECT_EQ(AcceleratorConfigResult::Success,
              configuration.replaceAccelerator(maximize, custom,
                                               Accelerator(XKB_KEY_j, MetaDown | ControlDown)));
    EXPECT_FALSE(configuration.findAcceleratorAction(custom));
    EXPECT_EQ(AcceleratorConfigResult::NotFound,
              configuration.replaceAccelerator(minimize, custom, metaUp));

    EXPECT_EQ(AcceleratorConfigResult::Success, configuration.removeAccelerator(maximize, metaUp));
    EXPECT_FALSE(configuration.findAcceleratorAction(metaUp));
    EXPECT_EQ(AcceleratorConfigResult::NotFound,
              configuration.removeAccelerator(maximize, metaUp));

    EXPECT_EQ(AcceleratorConfigResult::RestoreSuccessWithConflicts,
              configuration.restoreDefault(minimize));
    EXPECT_EQ(AcceleratorConfigResult::Success, configuration.restoreDefault(maximize));
    EXPECT_EQ(AcceleratorAction::ToggleMaximized, *configuration.findAcceleratorAction(metaUp));
    EXPECT_EQ(AcceleratorAction::WindowMinimize, *configuration.findAcceleratorAction(metaDown));
    EXPECT_FALSE(configuration.hasCustomAccelerators());

    EXPECT_EQ(AcceleratorConfigResult::Success,
              configuration.addUserAccelerator(maximize, metaDown));
    EXPECT_EQ(AcceleratorConfigResult::Success,
              configuration.removeAccelerator(maximize, metaDown));
    EXPECT_EQ(AcceleratorAction::WindowMinimize, *configuration.findAcceleratorAction(metaDown));
    EXPECT_FALSE(configuration.hasCustomAccelerators());
    EXPECT_EQ(AcceleratorConfigResult::Success,
              configuration.removeAccelerator(minimize, metaDown));
    EXPECT_EQ(AcceleratorConfigResult::Success,
              configuration.addUserAccelerator(maximize, metaDown));
    EXPECT_EQ(AcceleratorConfigResult::Success,
              configuration.removeAccelerator(maximize, metaDown));
    EXPECT_FALSE(configuration.findAcceleratorAction(metaDown));
    EXPECT_EQ(AcceleratorConfigResult::Success, configuration.restoreAllDefaults());
    EXPECT_EQ(AcceleratorAction::WindowMinimize, *configuration.findAcceleratorAction(metaDown));
    EXPECT_FALSE(configuration.hasCustomAccelerators());
    EXPECT_EQ(configuration.defaultAcceleratorsForId(maximize),
              *configuration.acceleratorsForAction(maximize));
}

TEST(AcceleratorConfiguration, RemovingByPositionRemovesTheUsKey)
{
    input_test::TemporaryDirectory directory;
    AcceleratorConfiguration configuration(directory.filePath("compositor.conf"));
    configuration.initialize();
    configuration.setUsePositionalLookup(true);

    const auto snapRight = toActionId(AcceleratorAction::WindowCycleSnapRight);
    const Accelerator usBracket(XKB_KEY_bracketright, AltDown);
    const Accelerator germanPlus(XKB_KEY_plus, KEY_RIGHTBRACE, AltDown,
                                 Accelerator::KeyState::Pressed);
    ASSERT_TRUE(configuration.findAcceleratorAction(germanPlus));
    const size_t accelerators = configuration.acceleratorsForAction(snapRight)->size();

    EXPECT_EQ(AcceleratorConfigResult::Success,
              configuration.removeAccelerator(snapRight, germanPlus));
    EXPECT_FALSE(configuration.findAcceleratorAction(usBracket));
    EXPECT_EQ(accelerators - 1, configuration.acceleratorsForAction(snapRight)->size());

    AcceleratorConfiguration reloaded(directory.filePath("compositor.conf"));
    reloaded.initialize();
    EXPECT_FALSE(reloaded.findAcceleratorAction(usBracket));
}

TEST(AcceleratorConfiguration, OverridesPersistAcrossInstances)
{
    input_test::TemporaryDirectory directory;
    const std::string file = directory.filePath("compositor.conf");
    const auto lock = toActionId(AcceleratorAction::LockScreen);
    const auto maximize = toActionId(AcceleratorAction::ToggleMaximized);
    const Accelerator metaL(XKB_KEY_l, MetaDown);
    const Accelerator custom(XKB_KEY_Escape, MetaDown | ShiftDown);
    {
        AcceleratorConfiguration configuration(file);
        configuration.initialize();
        EXPECT_EQ(AcceleratorConfigResult::Success,
                  configuration.removeAccelerator(lock, metaL));
        EXPECT_EQ(AcceleratorConfigResult::Success,
                  configuration.addUserAccelerator(maximize, custom));
        EXPECT_EQ(AcceleratorConfigResult::Success,
                  configuration.addUserAccelerator(maximize, Accelerator(XKB_KEY_Down, MetaDown)));
    }
    {
        AcceleratorConfiguration configuration(file);
        configuration.initialize();
        EXPECT_FALSE(configuration.findAcceleratorAction(metaL));
        ASSERT_TRUE(configuration.findAcceleratorAction(custom));
        EXPECT_EQ(AcceleratorAction::ToggleMaximized,
                  *configuration.findAcceleratorAction(custom));
        EXPECT_EQ(AcceleratorAction::ToggleMaximized,
                  *configuration.findAcceleratorAction(Accelerator(XKB_KEY_Down, MetaDown)));
        EXPECT_EQ(1u, configuration.acceleratorsForAction(
                              toActionId(AcceleratorAction::WindowMinimize))->size());
        EXPECT_EQ(AcceleratorConfigResult::Success,
                  configuration.addUserAccelerator(lock, metaL));
        configuration.restoreAllDefaults();
    }
    AcceleratorConfiguration configuration(file);
    configuration.initialize();
    EXPECT_FALSE(configuration.hasCustomAccelerators());
    EXPECT_EQ(AcceleratorAction::LockScreen, *configuration.findAcceleratorAction(metaL));
}

TEST(AcceleratorConfiguration, EachConventionKeepsItsOwnOverrides)
{
    input_test::TemporaryDirectory directory;
    const std::string file = directory.filePath("compositor.conf");
    const auto maximize = toActionId(AcceleratorAction::ToggleMaximized);
    const auto launchpad = toActionId(AcceleratorAction::ToggleAppList);
    const Accelerator pcBinding(XKB_KEY_k, MetaDown | ControlDown);
    const Accelerator commandBinding(XKB_KEY_space, MetaDown);

    AcceleratorConfiguration configuration(file);
    configuration.initialize();
    ASSERT_EQ(AcceleratorConfigResult::Success,
              configuration.addUserAccelerator(maximize, pcBinding));

    configuration.setConvention(input::ShortcutConvention::Command);
    EXPECT_FALSE(configuration.findAcceleratorAction(pcBinding));
    EXPECT_FALSE(configuration.hasCustomAccelerators());
    ASSERT_EQ(AcceleratorConfigResult::Success,
              configuration.addUserAccelerator(launchpad, commandBinding));
    EXPECT_EQ(AcceleratorAction::ToggleAppList,
              *configuration.findAcceleratorAction(commandBinding));

    configuration.setConvention(input::ShortcutConvention::Pc);
    ASSERT_TRUE(configuration.findAcceleratorAction(pcBinding));
    EXPECT_EQ(AcceleratorAction::ToggleMaximized, *configuration.findAcceleratorAction(pcBinding));
    EXPECT_FALSE(configuration.findAcceleratorAction(commandBinding));

    AcceleratorConfiguration reread(file);
    reread.setConvention(input::ShortcutConvention::Command);
    ASSERT_TRUE(reread.findAcceleratorAction(commandBinding));
    EXPECT_EQ(AcceleratorAction::ToggleAppList, *reread.findAcceleratorAction(commandBinding));
    EXPECT_FALSE(reread.findAcceleratorAction(pcBinding));
}

TEST(AcceleratorConfiguration, MalformedOverridesAreDropped)
{
    input_test::TemporaryDirectory directory;
    const std::string file = directory.filePath("compositor.conf");
    {
        Settings settings(file);
        settings.setValue("Shortcuts/no-such-action", "[]");
        settings.setValue("Shortcuts/lock-screen", "not json");
        settings.setValue("Shortcuts/toggle-maximized",
                          "[{\"key\":\"NoSuchKey\",\"action\":\"add\"},"
                          "{\"key\":\"Home\",\"modifiers\":[\"Meta\"],"
                          "\"state\":\"pressed\",\"action\":\"add\"}]");
    }
    AcceleratorConfiguration configuration(file);
    configuration.initialize();
    ASSERT_TRUE(configuration.findAcceleratorAction(Accelerator(XKB_KEY_Home, MetaDown)));
    EXPECT_EQ(AcceleratorAction::LockScreen,
              *configuration.findAcceleratorAction(Accelerator(XKB_KEY_l, MetaDown)));
    Settings settings(file);
    EXPECT_EQ(std::vector<std::string> {"toggle-maximized"}, settings.childKeys("Shortcuts"));
    EXPECT_EQ(settings.rawValue("Shortcuts/toggle-maximized"),
              R"("[{\"action\":\"add\",\"key\":\"Home\",\"modifiers\":[\"Meta\"],\"state\":\"pressed\"}]")");
}

TEST(AcceleratorConfiguration, CustomCommandsPersistSurviveRestoreAllAndAreRemoved)
{
    input_test::TemporaryDirectory directory;
    const std::string file = directory.filePath("compositor.conf");
    const Accelerator metaSpace(XKB_KEY_space, MetaDown);
    AcceleratorActionId slot = 0;
    {
        AcceleratorConfiguration configuration(file);
        configuration.initialize();
        EXPECT_TRUE(configuration.customCommands().empty());
        const auto created =
                configuration.setCustomCommand(std::nullopt, "Launcher", "launcher --toggle");
        ASSERT_TRUE(created);
        slot = *created;
        EXPECT_TRUE(isCustomCommand(slot));
        EXPECT_EQ("custom-0", acceleratorActionName(static_cast<AcceleratorAction>(slot)));
        EXPECT_EQ(static_cast<AcceleratorAction>(slot), *acceleratorActionFromName("custom-0"));
        EXPECT_TRUE(configuration.isValid(slot));
        EXPECT_TRUE(configuration.defaultAcceleratorsForId(slot).empty());

        ASSERT_EQ(AcceleratorConfigResult::Success, configuration.addUserAccelerator(slot, metaSpace));
        EXPECT_EQ(static_cast<AcceleratorAction>(slot), *configuration.findAcceleratorAction(metaSpace));
        // A custom command shortcut is not a change to the defaults.
        EXPECT_FALSE(configuration.hasCustomAccelerators());

        // Restoring every default keeps the user's own shortcuts.
        configuration.restoreAllDefaults();
        ASSERT_TRUE(configuration.findAcceleratorAction(metaSpace));
        EXPECT_EQ(static_cast<AcceleratorAction>(slot), *configuration.findAcceleratorAction(metaSpace));
    }
    {
        AcceleratorConfiguration configuration(file);
        configuration.initialize();
        const auto command = configuration.customCommand(slot);
        ASSERT_TRUE(command);
        EXPECT_EQ("Launcher", command->name);
        EXPECT_EQ("launcher --toggle", command->command);
        ASSERT_TRUE(configuration.findAcceleratorAction(metaSpace));

        // Renaming keeps the slot and its keys.
        EXPECT_EQ(slot, configuration.setCustomCommand(slot, "Search", "launcher --search"));
        EXPECT_EQ("Search", configuration.customCommand(slot)->name);
        EXPECT_TRUE(configuration.findAcceleratorAction(metaSpace));
        // Only custom slots can be given a command.
        EXPECT_FALSE(configuration.setCustomCommand(toActionId(AcceleratorAction::LockScreen), "x", "y"));

        EXPECT_TRUE(configuration.removeCustomCommand(slot));
        EXPECT_FALSE(configuration.customCommand(slot));
        EXPECT_FALSE(configuration.findAcceleratorAction(metaSpace));
    }
    AcceleratorConfiguration configuration(file);
    configuration.initialize();
    EXPECT_TRUE(configuration.customCommands().empty());
    EXPECT_FALSE(configuration.findAcceleratorAction(metaSpace));
    // The freed slot is the first one handed out again.
    EXPECT_EQ(slot, configuration.setCustomCommand(std::nullopt, "Again", "true"));
    EXPECT_FALSE(acceleratorActionFromName("custom-32"));
    EXPECT_FALSE(acceleratorActionFromName("custom-x"));
}

TEST(AcceleratorHistory, TracksCurrentAndPreviousWithoutDoubleCountingHeldKeys)
{
    AcceleratorHistory history;
    const Accelerator altDown(XKB_KEY_Alt_L, AltDown);
    const Accelerator metaDown(XKB_KEY_Super_L, AltDown | MetaDown);
    history.storeCurrentAccelerator(altDown);
    history.storeCurrentAccelerator(metaDown);
    EXPECT_EQ(metaDown, history.currentAccelerator());
    EXPECT_EQ(altDown, history.previousAccelerator());
    history.storeCurrentAccelerator(Accelerator(XKB_KEY_Alt_L, MetaDown, Accelerator::KeyState::Released));
    history.storeCurrentAccelerator(Accelerator(XKB_KEY_Super_L, MetaDown));
    EXPECT_EQ(XKB_KEY_Alt_L, history.currentAccelerator().keysym());
    EXPECT_EQ(1u, history.currentlyPressedKeys().size());
}

TEST(AcceleratorLaunchpadStateMachine, OnlyALoneMetaTapTriggers)
{
    int pressed = 0;
    AcceleratorLaunchpadStateMachine machine([&pressed] {
        return pressed > 0;
    });
    using State = AcceleratorLaunchpadStateMachine::LaunchpadState;

    ++pressed;
    machine.onKey(XKB_KEY_Super_L, true);
    EXPECT_EQ(State::Primed, machine.currentState());
    --pressed;
    machine.onKey(XKB_KEY_Super_L, false);
    EXPECT_EQ(State::Trigger, machine.currentState());
    EXPECT_TRUE(machine.canHandleLaunchpad());

    ++pressed;
    machine.onKey(XKB_KEY_Super_L, true);
    ++pressed;
    machine.onKey(XKB_KEY_l, true);
    EXPECT_EQ(State::Suppress, machine.currentState());
    --pressed;
    machine.onKey(XKB_KEY_l, false);
    EXPECT_EQ(State::Suppress, machine.currentState());
    --pressed;
    machine.onKey(XKB_KEY_Super_L, false);
    EXPECT_EQ(State::Start, machine.currentState());
    EXPECT_FALSE(machine.canHandleLaunchpad());

    ++pressed;
    machine.onKey(XKB_KEY_Super_L, true);
    machine.onPointerButton(true);
    machine.onPointerButton(false);
    --pressed;
    machine.onKey(XKB_KEY_Super_L, false);
    EXPECT_FALSE(machine.canHandleLaunchpad());
}

TEST_F(AcceleratorTest, ServiceValidatesConfirmsAndReportsConflicts)
{
    AcceleratorService service(configuration.get(), controller.get(), seat.xkbTracker());
    const std::string maximize = "toggle-maximized";

    EXPECT_EQ("missing-modifier",
              parse(service.addAccelerator(maximize, KEY_K, 0, NoModifier))
                      ["result"].toString());
    EXPECT_EQ("shift-only-not-allowed",
              parse(service.addAccelerator(maximize, KEY_K, 0, ShiftDown))
                      ["result"].toString());
    EXPECT_EQ("key-not-allowed",
              parse(service.addAccelerator(maximize, KEY_LEFTSHIFT, 0, MetaDown))
                      ["result"].toString());
    EXPECT_EQ("reserved-key-not-allowed",
              parse(service.addAccelerator(maximize, 0, XKB_KEY_Caps_Lock, MetaDown))
                      ["result"].toString());
    EXPECT_EQ("not-found",
              parse(service.addAccelerator("no-such", KEY_K, 0, MetaDown))
                      ["result"].toString());

    base::json::Value answer = parse(service.addAccelerator(maximize, KEY_DOWN, 0, MetaDown));
    EXPECT_EQ("conflict-can-override", answer["result"].toString());
    EXPECT_EQ("window-minimize", answer["conflictAction"].toString());
    answer = parse(service.addAccelerator(maximize, KEY_DOWN, 0, MetaDown));
    EXPECT_EQ("success", answer["result"].toString());
    EXPECT_EQ(AcceleratorAction::ToggleMaximized,
              *configuration->findAcceleratorAction(Accelerator(XKB_KEY_Down, MetaDown)));

    answer = parse(service.addAccelerator(maximize, KEY_UP, 0, MetaDown));
    EXPECT_EQ("conflict", answer["result"].toString());

    answer = parse(service.addAccelerator(maximize, KEY_K, 0, ControlDown | AltDown));
    EXPECT_EQ("non-meta-accelerator-warning",
              answer["result"].toString());
    answer = parse(service.addAccelerator(maximize, KEY_K, 0, ControlDown | AltDown));
    EXPECT_EQ("success", answer["result"].toString());

    answer = parse(service.addAccelerator(maximize, KEY_J, 0, ControlDown | AltDown));
    EXPECT_EQ("non-meta-accelerator-warning",
              answer["result"].toString());
    service.preventProcessingAccelerators(true);
    EXPECT_TRUE(controller->shouldPreventProcessingAccelerators());
    service.preventProcessingAccelerators(false);
    answer = parse(service.addAccelerator(maximize, KEY_J, 0, ControlDown | AltDown));
    EXPECT_EQ("non-meta-accelerator-warning",
              answer["result"].toString());
    answer = parse(service.addAccelerator(maximize, KEY_J, 0, ControlDown | AltDown));
    EXPECT_EQ("success", answer["result"].toString());

    seat.setShortcutConvention(input::ShortcutConvention::Command);
    configuration->setConvention(input::ShortcutConvention::Command);
    const std::string launchpad = "toggle-app-list";
    answer = parse(service.addAccelerator(launchpad, KEY_K, 0, MetaDown));
    EXPECT_EQ("non-meta-accelerator-warning",
              answer["result"].toString());
    answer = parse(service.addAccelerator(launchpad, KEY_K, 0, ControlDown | MetaDown));
    EXPECT_EQ("success", answer["result"].toString());

    // A custom command shortcut takes the keys the user picked at once, with
    // no second press to confirm a combination applications might also use.
    answer = parse(service.setCustomCommand("", "Launcher", "true"));
    ASSERT_EQ("success", answer["result"].toString());
    const std::string custom = answer["action"].toString();
    answer = parse(service.addAccelerator(custom, KEY_SPACE, 0, AltDown));
    EXPECT_EQ("success", answer["result"].toString());
    EXPECT_EQ("success", parse(service.removeCustomCommand(custom))["result"].toString());
    seat.setShortcutConvention(input::ShortcutConvention::Pc);
    configuration->setConvention(input::ShortcutConvention::Pc);

    EXPECT_EQ(5u, configuration->acceleratorsForAction(
                          toActionId(AcceleratorAction::ToggleMaximized))->size());
    EXPECT_EQ("maximum-accelerators-reached",
              parse(service.addAccelerator(maximize, KEY_Z, 0, MetaDown))
                      ["result"].toString());
    EXPECT_EQ("success",
              parse(service.removeAccelerator(maximize, XKB_KEY_j, ControlDown | AltDown))
                      ["result"].toString());

    EXPECT_EQ("success",
              parse(service.addAccelerator(maximize, 0, XKB_KEY_X, MetaDown))
                      ["result"].toString());
    EXPECT_TRUE(configuration->findAcceleratorAction(Accelerator(XKB_KEY_x, MetaDown)));
    answer = parse(service.describeKey(KEY_1, XKB_KEY_exclam));
    EXPECT_EQ("1", answer["keyText"].toString());

    EXPECT_EQ("success",
              parse(service.addAccelerator("toggle-app-list", KEY_SPACE, 0,
                                           MetaDown))
                      ["result"].toString());
    chord({KEY_LEFTMETA}, KEY_SPACE);
    EXPECT_EQ(1, delegate.appListToggles);
    EXPECT_EQ("success",
              parse(service.restoreDefault("toggle-app-list"))
                      ["result"].toString());
    chord({KEY_LEFTMETA}, KEY_SPACE);
    EXPECT_EQ(1, delegate.appListToggles);

    const Accelerator metaTap(XKB_KEY_Super_L, NoModifier, Accelerator::KeyState::Released);
    EXPECT_TRUE(configuration->findAcceleratorAction(metaTap));
    tap(KEY_LEFTMETA);
    EXPECT_EQ(2, delegate.appListToggles);
    chord({KEY_LEFTMETA}, KEY_A);
    EXPECT_EQ(2, delegate.appListToggles);
    EXPECT_EQ("missing-modifier",
              parse(service.addAccelerator("toggle-app-list", KEY_LEFTSHIFT, 0,
                                           NoModifier))
                      ["result"].toString());
    EXPECT_EQ("success",
              parse(service.removeAccelerator("toggle-app-list", XKB_KEY_Super_L,
                                              NoModifier))
                      ["result"].toString());
    tap(KEY_LEFTMETA);
    EXPECT_EQ(2, delegate.appListToggles);
    EXPECT_EQ("success",
              parse(service.addAccelerator("toggle-app-list", KEY_LEFTMETA, 0,
                                           NoModifier))
                      ["result"].toString());
    EXPECT_TRUE(configuration->findAcceleratorAction(metaTap));
    tap(KEY_LEFTMETA);
    EXPECT_EQ(3, delegate.appListToggles);
    EXPECT_EQ("success",
              parse(service.restoreDefault("toggle-app-list"))
                      ["result"].toString());

    EXPECT_TRUE(service.hasCustomAccelerators());
    EXPECT_EQ("success",
              parse(service.restoreDefault(maximize))["result"].toString());
    EXPECT_FALSE(service.hasCustomAccelerators());
    EXPECT_EQ("success",
              parse(service.restoreAllDefaults())["result"].toString());
    EXPECT_FALSE(service.hasCustomAccelerators());
}

TEST_F(AcceleratorTest, ServicePerformsAnActionByName)
{
    AcceleratorService service(configuration.get(), controller.get(), seat.xkbTracker());
    makeWindow(base::Rect(100, 100, 300, 200));

    EXPECT_FALSE(service.performAction("no-such"));
    EXPECT_TRUE(service.performAction("toggle-show-desktop"));
    EXPECT_TRUE(manager.showDesktop()->isActive());

    ASSERT_TRUE(session.requestLock());
    session.notifyFramePresented();
    EXPECT_FALSE(service.performAction("toggle-show-desktop"));
    EXPECT_TRUE(manager.showDesktop()->isActive());
}

TEST_F(AcceleratorTest, PositionalLayoutsPinPunctuationAndStoreTheUsKey)
{
    if (!seat.xkbTracker()->updateKeyboardLayout("de"))
        GTEST_SKIP() << "no German keymap installed";
    controller->setUsePositionalLookup(true);
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);

    // Alt+] is Alt+"+" on a German keyboard, at the same position.
    chord({KEY_LEFTALT}, KEY_RIGHTBRACE);
    EXPECT_EQ(wm::WindowStateType::SecondarySnapped, window->stateType());
    chord({KEY_LEFTALT}, KEY_EQUAL);
    EXPECT_EQ(wm::WindowStateType::Maximized, window->stateType());

    AcceleratorService service(configuration.get(), controller.get(), seat.xkbTracker());
    EXPECT_EQ("success",
              parse(service.addAccelerator("window-minimize", KEY_SLASH, 0,
                                           MetaDown))
                      ["result"].toString());
    EXPECT_TRUE(configuration->findAcceleratorAction(Accelerator(XKB_KEY_slash, MetaDown)));
    chord({KEY_LEFTMETA}, KEY_SLASH);
    EXPECT_EQ(wm::WindowStateType::Minimized, window->stateType());
}

TEST_F(AcceleratorTest, ServiceListsActionsWithTheirDefaultsOverTheBus)
{
    base::EventLoop loop;
    AcceleratorService service(configuration.get(), controller.get(), seat.xkbTracker());
    ASSERT_TRUE(service.registerService());
    input_test::RemoteObject proxy(loop, "org.cutefish.Shortcuts1", "/org/cutefish/Shortcuts1",
                                   "org.cutefish.Shortcuts1");
    ASSERT_TRUE(proxy.isValid());
    int changes = 0;
    auto counted = service.acceleratorsChanged.connect([&changes] { ++changes; });

    const auto reply = proxy.call("accelerators");
    ASSERT_FALSE(reply.isError()) << reply.error().message;
    const base::json::Value actions = parse(reply.value<std::string>().value_or(""))["actions"];
    EXPECT_EQ(51u, actions.size());
    bool sawMaximize = false;
    bool sawOverview = false;
    for (const base::json::Value &action : actions.toArray()) {
        if (action["name"].toString() == "toggle-overview") {
            sawOverview = true;
            const base::json::Value &defaults = action["defaults"];
            ASSERT_EQ(2u, defaults.size());
            EXPECT_EQ("Tab", defaults[0]["keyName"].toString());
            EXPECT_EQ(static_cast<int>(MetaDown), defaults[0]["modifiers"].toInt());
            EXPECT_EQ(XKB_KEY_XF86LaunchA, defaults[1]["keysym"].toInt());
            continue;
        }
        if (action["name"].toString() == "toggle-app-list") {
            const base::json::Value &defaults = action["defaults"];
            ASSERT_EQ(1u, defaults.size());
            const base::json::Value &tap = defaults[0];
            EXPECT_EQ(XKB_KEY_Super_L, tap["keysym"].toInt());
            EXPECT_EQ("released", tap["keyState"].toString());
            continue;
        }
        if (action["name"].toString() != "toggle-maximized")
            continue;
        sawMaximize = true;
        const base::json::Value &accelerators = action["accelerators"];
        ASSERT_EQ(2u, accelerators.size());
        const base::json::Value &metaUp = accelerators[1];
        EXPECT_EQ("Up", metaUp["keyName"].toString());
        EXPECT_EQ(static_cast<int>(MetaDown), metaUp["modifiers"].toInt());
        EXPECT_EQ("default", metaUp["type"].toString());
        EXPECT_EQ(accelerators, action["defaults"]);
        EXPECT_EQ(R"({"keyName":"Up","keyState":"pressed","keyText":"","keysym":65362,)"
                  R"("modifiers":8,"type":"default"})",
                  metaUp.serialize());
    }
    EXPECT_TRUE(sawMaximize);
    EXPECT_TRUE(sawOverview);

    const auto added = proxy.call("addAccelerator", std::string("lock-screen"),
                                  uint32_t(KEY_ESC), uint32_t(0), uint32_t(MetaDown));
    ASSERT_FALSE(added.isError()) << added.error().message;
    EXPECT_EQ(R"({"result":"success"})", added.value<std::string>());
    EXPECT_EQ(1, changes);
}

TEST_F(AcceleratorTest, ARecorderThatLeavesTheBusLiftsTheAcceleratorBlock)
{
    base::EventLoop loop;
    AcceleratorService service(configuration.get(), controller.get(), seat.xkbTracker());
    ASSERT_TRUE(service.registerService());

    {
        input_test::RemoteObject recorder(loop, "org.cutefish.Shortcuts1",
                                          "/org/cutefish/Shortcuts1", "org.cutefish.Shortcuts1");
        ASSERT_TRUE(recorder.isValid());
        EXPECT_FALSE(recorder.call("preventProcessingAccelerators", true).isError());
        EXPECT_TRUE(controller->shouldPreventProcessingAccelerators());
    }
    EXPECT_TRUE(input_test::runUntil(
            loop, [&] { return !controller->shouldPreventProcessingAccelerators(); }));
}

TEST_F(AcceleratorTest, MediaKeysDispatchAndCanBeReassignedWithoutRepeating)
{
    tap(KEY_PLAYPAUSE);
    tap(KEY_PREVIOUSSONG);
    tap(KEY_NEXTSONG);
    tap(KEY_STOPCD);
    tap(KEY_PAUSECD);
    EXPECT_EQ((std::vector<std::string>{"media-play-pause", "media-previous", "media-next", "media-stop", "media-pause"}),
              delegate.media);
    EXPECT_FALSE(controller->isRepeatable(Accelerator(XKB_KEY_XF86AudioPlay, NoModifier)));
    EXPECT_FALSE(controller->isRepeatable(Accelerator(XKB_KEY_XF86AudioNext, NoModifier)));
    const auto action = toActionId(AcceleratorAction::MediaPlayPause);
    const Accelerator original(XKB_KEY_XF86AudioPlay, NoModifier);
    const Accelerator custom(XKB_KEY_F8, MetaDown);
    ASSERT_EQ(AcceleratorConfigResult::Success, configuration->replaceAccelerator(action, original, custom));
    tap(KEY_PLAYPAUSE);
    EXPECT_EQ(5u, delegate.media.size());
    chord({KEY_LEFTMETA}, KEY_F8);
    EXPECT_EQ(6u, delegate.media.size());
    EXPECT_EQ("media-play-pause", delegate.media.back());
    AcceleratorConfiguration reloaded(directory.filePath("compositor.conf"));
    reloaded.initialize();
    ASSERT_TRUE(reloaded.findAcceleratorAction(custom));
    EXPECT_EQ(AcceleratorAction::MediaPlayPause, *reloaded.findAcceleratorAction(custom));
    EXPECT_FALSE(reloaded.findAcceleratorAction(original));
}

TEST_F(AcceleratorTest, AltShiftSwitchesLayoutsOnTheFirstReleaseInEitherOrder)
{
    int switches = 0;
    input.setPhysicalKeySink(filter.get());
    filter->setLayoutSwitchCallbacks([] { return std::string("Alt+Shift"); },
                                     [&switches] {
                                         ++switches;
                                         return true;
                                     });

    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    EXPECT_EQ(0, switches);
    release(KEY_LEFTSHIFT);
    EXPECT_EQ(1, switches);
    release(KEY_LEFTALT);
    EXPECT_EQ(1, switches);

    press(KEY_LEFTSHIFT);
    press(KEY_LEFTALT);
    EXPECT_EQ(1, switches);
    release(KEY_LEFTALT);
    EXPECT_EQ(2, switches);
    release(KEY_LEFTSHIFT);
    EXPECT_EQ(2, switches);

    // A third modifier makes it another chord.
    press(KEY_LEFTCTRL);
    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    release(KEY_LEFTALT);
    release(KEY_LEFTCTRL);
    EXPECT_EQ(2, switches);
}

TEST_F(AcceleratorTest, ALayoutShortcutIgnoresRepeatsAndKeysHeldBesidesIt)
{
    int switches = 0;
    input.setPhysicalKeySink(filter.get());
    filter->setLayoutSwitchCallbacks([] { return std::string("Alt+Shift"); },
                                     [&switches] {
                                         ++switches;
                                         return true;
                                     });

    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    press(KEY_LEFTSHIFT);
    press(KEY_LEFTALT);
    EXPECT_EQ(0, switches);
    release(KEY_LEFTSHIFT);
    EXPECT_EQ(1, switches);
    release(KEY_LEFTALT);
    EXPECT_EQ(1, switches);

    press(KEY_A);
    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    release(KEY_LEFTALT);
    release(KEY_A);
    EXPECT_EQ(1, switches);

    press(KEY_RIGHTALT);
    press(KEY_RIGHTSHIFT);
    release(KEY_RIGHTSHIFT);
    EXPECT_EQ(2, switches);
    release(KEY_RIGHTALT);
}

TEST_F(AcceleratorTest, AThirdKeyCancelsTheLayoutChordEvenWhenItComesUpFirst)
{
    std::string shortcut = "Alt+Shift";
    int switches = 0;
    input.setPhysicalKeySink(filter.get());
    filter->setLayoutSwitchCallbacks([&shortcut] { return shortcut; },
                                     [&switches] {
                                         ++switches;
                                         return true;
                                     });

    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    press(KEY_TAB);
    release(KEY_TAB);
    release(KEY_LEFTSHIFT);
    release(KEY_LEFTALT);
    EXPECT_EQ(0, switches);

    shortcut = "Ctrl+Shift";
    press(KEY_LEFTCTRL);
    press(KEY_LEFTSHIFT);
    press(KEY_C);
    release(KEY_C);
    release(KEY_LEFTSHIFT);
    release(KEY_LEFTCTRL);
    EXPECT_EQ(0, switches);
}

TEST_F(AcceleratorTest, ALayoutChordDoesNotArmAgainWhileItsKeysAreHeld)
{
    int switches = 0;
    input.setPhysicalKeySink(filter.get());
    filter->setLayoutSwitchCallbacks([] { return std::string("Alt+Shift"); },
                                     [&switches] {
                                         ++switches;
                                         return true;
                                     });

    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    EXPECT_EQ(1, switches);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    EXPECT_EQ(1, switches);
    release(KEY_LEFTALT);
    EXPECT_EQ(1, switches);

    // A cancelled chord stays cancelled until its keys are up.
    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    press(KEY_C);
    release(KEY_C);
    release(KEY_LEFTSHIFT);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    release(KEY_LEFTALT);
    EXPECT_EQ(1, switches);

    // A chord of its own, once nothing of the last one is held.
    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    EXPECT_EQ(2, switches);
    release(KEY_LEFTALT);
}

TEST_F(AcceleratorTest, TwoKeysOfOneModifierAreNotTheLayoutChord)
{
    int switches = 0;
    input.setPhysicalKeySink(filter.get());
    filter->setLayoutSwitchCallbacks([] { return std::string("Alt+Shift"); },
                                     [&switches] {
                                         ++switches;
                                         return true;
                                     });

    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    press(KEY_RIGHTSHIFT);
    release(KEY_RIGHTSHIFT);
    release(KEY_LEFTSHIFT);
    release(KEY_LEFTALT);
    EXPECT_EQ(0, switches);

    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    EXPECT_EQ(1, switches);
    release(KEY_LEFTALT);
}

TEST_F(AcceleratorTest, SuperSpaceSwitchesLayoutsWithoutOpeningTheLaunchpad)
{
    int switches = 0;
    input.setPhysicalKeySink(filter.get());
    filter->setLayoutSwitchCallbacks([] { return std::string("Super+Space"); },
                                     [&switches] {
                                         ++switches;
                                         return true;
                                     });

    press(KEY_LEFTMETA);
    press(KEY_SPACE);
    EXPECT_EQ(1, switches);
    release(KEY_SPACE);
    release(KEY_LEFTMETA);
    EXPECT_EQ(0, delegate.appListToggles);

    // Anything else held makes it another chord.
    press(KEY_LEFTMETA);
    press(KEY_LEFTSHIFT);
    press(KEY_SPACE);
    EXPECT_EQ(1, switches);
    release(KEY_SPACE);
    release(KEY_LEFTSHIFT);
    release(KEY_LEFTMETA);
    EXPECT_EQ(0, delegate.appListToggles);
}

TEST_F(AcceleratorTest, TheLayoutShortcutIsAskedForEveryTime)
{
    std::string shortcut;
    int switches = 0;
    input.setPhysicalKeySink(filter.get());
    filter->setLayoutSwitchCallbacks([&shortcut] { return shortcut; },
                                     [&switches] {
                                         ++switches;
                                         return true;
                                     });

    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    release(KEY_LEFTALT);
    EXPECT_EQ(0, switches);

    shortcut = "CapsLock";
    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    release(KEY_LEFTALT);
    EXPECT_EQ(0, switches);

    shortcut = "Ctrl+Shift";
    press(KEY_LEFTCTRL);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    EXPECT_EQ(1, switches);
    release(KEY_LEFTCTRL);

    shortcut.clear();
    press(KEY_LEFTCTRL);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    release(KEY_LEFTCTRL);
    EXPECT_EQ(1, switches);
}

TEST_F(AcceleratorTest, TheLayoutShortcutTakesThePhysicalKeysUnderTheCommandConvention)
{
    std::string shortcut = "Super+Space";
    int switches = 0;
    input.setPhysicalKeySink(filter.get());
    filter->setLayoutSwitchCallbacks([&shortcut] { return shortcut; },
                                     [&switches] {
                                         ++switches;
                                         return true;
                                     });
    seat.setShortcutConvention(input::ShortcutConvention::Command);

    // The physical Super key, which the convention hands over as Alt.
    press(KEY_LEFTMETA);
    press(KEY_SPACE);
    EXPECT_EQ(1, switches);
    release(KEY_SPACE);
    release(KEY_LEFTMETA);

    // The physical Alt key is not Super.
    press(KEY_LEFTALT);
    press(KEY_SPACE);
    EXPECT_EQ(1, switches);
    release(KEY_SPACE);
    release(KEY_LEFTALT);

    shortcut = "Alt+Shift";
    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    EXPECT_EQ(2, switches);
    release(KEY_LEFTALT);
}

TEST_F(AcceleratorTest, AltGrIsNotTheAltOfTheLayoutShortcut)
{
    if (!seat.xkbTracker()->updateKeyboardLayout("de"))
        GTEST_SKIP() << "no German keymap installed";
    if (seat.xkbTracker()->baseKeysym(KEY_RIGHTALT) != XKB_KEY_ISO_Level3_Shift)
        GTEST_SKIP() << "the German keymap does not type with the right Alt";

    int switches = 0;
    input.setPhysicalKeySink(filter.get());
    filter->setLayoutSwitchCallbacks([] { return std::string("Alt+Shift"); },
                                     [&switches] {
                                         ++switches;
                                         return true;
                                     });

    press(KEY_RIGHTALT);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    release(KEY_RIGHTALT);
    EXPECT_EQ(0, switches);

    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    EXPECT_EQ(1, switches);
    release(KEY_LEFTALT);
}

TEST_F(AcceleratorTest, AnInhibitorKeepsTheLayoutShortcut)
{
    struct Inhibitor : input::ShortcutsInhibitorDelegate {
        compositor::Surface *surface = nullptr;
        bool active = false;

        compositor::Surface *inhibitedSurface() const override { return surface; }

        void onInhibitorActivated() override { active = true; }

        void onInhibitorDeactivated() override { active = false; }
    };

    int switches = 0;
    filter->setLayoutSwitchCallbacks([] { return std::string("Alt+Shift"); },
                                     [&switches] {
                                         ++switches;
                                         return true;
                                     });
    input.setPhysicalKeySink(filter.get());
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);

    Inhibitor inhibitor;
    inhibitor.surface = window->rootSurface();
    ASSERT_TRUE(seat.shortcutsInhibition()->add(&inhibitor));
    EXPECT_TRUE(inhibitor.active);

    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    release(KEY_LEFTALT);
    EXPECT_EQ(0, switches);

    seat.shortcutsInhibition()->remove(&inhibitor);
    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    EXPECT_EQ(1, switches);
    release(KEY_LEFTALT);
}

TEST_F(AcceleratorTest, TheLockScreenSwitchesLayoutsAndPerformsNothingElse)
{
    int switches = 0;
    filter->setLayoutSwitchCallbacks([] { return std::string("Alt+Shift"); },
                                     [&switches] {
                                         ++switches;
                                         return true;
                                     });
    input.setPhysicalKeySink(filter.get());
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);
    ASSERT_TRUE(session.requestLock());
    session.notifyFramePresented();
    ASSERT_EQ(session::SessionState::Locked, session.state());

    press(KEY_LEFTALT);
    press(KEY_LEFTSHIFT);
    release(KEY_LEFTSHIFT);
    EXPECT_EQ(1, switches);
    release(KEY_LEFTALT);

    chord({KEY_LEFTMETA}, KEY_UP);
    EXPECT_EQ(wm::WindowStateType::Normal, window->stateType());
}
