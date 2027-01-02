// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "accelerators/accelerator_configuration.h"
#include "accelerators/menu_shortcut.h"
#include "input/types.h"
#include "input_test_util.h"
#include "ui/event.h"

using namespace cutefish;
using namespace cutefish::accelerators;

namespace {

constexpr uint32_t kControl = ui::ControlModifier;
constexpr uint32_t kControlAlt = ui::ControlModifier | ui::AltModifier;

} // namespace

TEST(MenuShortcut, CompositorCommandShortcutsArePressedWithControl)
{
    input_test::TemporaryDirectory directory;
    AcceleratorConfiguration configuration(directory.filePath("compositor.conf"));
    configuration.setConvention(input::ShortcutConvention::Command);
    const auto command = input::ShortcutConvention::Command;

    EXPECT_EQ("Command+N", menuShortcutText("n", kControl, command, false, false, &configuration));
    EXPECT_EQ("Command+Q", menuShortcutText("q", kControl, command, false, false, &configuration));
    EXPECT_EQ("Ctrl+H", menuShortcutText("h", kControl, command, false, false, &configuration));
    EXPECT_EQ("Ctrl+Alt+H", menuShortcutText("h", kControlAlt, command, false, false, &configuration));
    EXPECT_EQ("Ctrl+M", menuShortcutText("m", kControl, command, false, false, &configuration));
    EXPECT_EQ("Ctrl+H", menuShortcutText("h", kControl, input::ShortcutConvention::Pc, false, false,
                                         &configuration));
}

TEST(MenuShortcut, ProgramsBindingCommandKeepCommandForTheCompositorsShortcuts)
{
    input_test::TemporaryDirectory directory;
    AcceleratorConfiguration configuration(directory.filePath("compositor.conf"));
    configuration.setConvention(input::ShortcutConvention::Command);
    const auto command = input::ShortcutConvention::Command;

    EXPECT_EQ("Command+H", menuShortcutText("h", kControl, command, false, true, &configuration));
    EXPECT_EQ("Command+Alt+H", menuShortcutText("h", kControlAlt, command, false, true, &configuration));
    EXPECT_EQ("Command+M", menuShortcutText("m", kControl, command, false, true, &configuration));
    EXPECT_EQ("Command+Q", menuShortcutText("q", kControl, command, false, true, &configuration));
    EXPECT_EQ("Command+N", menuShortcutText("n", kControl, command, false, true, &configuration));
}

TEST(MenuShortcut, SuperEntriesOfProgramsBindingCommandArePressedWithControl)
{
    const auto command = input::ShortcutConvention::Command;
    const auto pc = input::ShortcutConvention::Pc;
    constexpr uint32_t kSuper = ui::SuperModifier;

    EXPECT_EQ("Ctrl+F", menuShortcutText("f", kSuper, command, false, true, nullptr));
    EXPECT_EQ("Ctrl+Command+F", menuShortcutText("f", kControl | kSuper, command, false, true, nullptr));
    // A real Super key keeps its name: no translation gives it to another key.
    EXPECT_EQ("Super+F", menuShortcutText("f", kSuper, command, false, false, nullptr));
    EXPECT_EQ("Super+F", menuShortcutText("f", kSuper, pc, false, true, nullptr));
    EXPECT_EQ("Ctrl+Super+F", menuShortcutText("f", kControl | kSuper, pc, false, true, nullptr));
}

// Chromium exports Escape and Delete as the control characters they type.
TEST(MenuShortcut, ControlCharacterKeysShowTheirNames)
{
    const auto pc = input::ShortcutConvention::Pc;
    EXPECT_EQ("Shift+Escape", menuShortcutText("\x1b", ui::ShiftModifier, pc, false, false, nullptr));
    EXPECT_EQ("Ctrl+Shift+Delete",
              menuShortcutText("\x7f", kControl | ui::ShiftModifier, pc, false, false, nullptr));
}

namespace {

bool pressMatches(input::ShortcutConvention convention, const AcceleratorConfiguration &configuration,
                  const PressedKey &press, const std::string &key, uint32_t modifiers, bool terminal = false)
{
    return MenuShortcutPress(convention, terminal, false, &configuration, press).matches(key, modifiers);
}

TEST(MenuShortcut, SuperEntriesOfProgramsBindingCommandMatchTheControlKey)
{
    const auto command = input::ShortcutConvention::Command;
    constexpr uint32_t kSuper = ui::SuperModifier;
    AcceleratorConfiguration configuration;
    const auto matches = [&](uint32_t held, uint32_t modifiers) {
        return MenuShortcutPress(command, false, true, &configuration, {'f', 'F', 'f', held}).matches("f", modifiers);
    };

    EXPECT_TRUE(matches(ControlDown, kSuper));
    EXPECT_FALSE(matches(MetaDown, kSuper));
    EXPECT_TRUE(matches(ControlDown | MetaDown, kControl | kSuper));
    EXPECT_FALSE(matches(ControlDown, kControl | kSuper));
    EXPECT_FALSE(matches(MetaDown, kControl | kSuper));
}

} // namespace

TEST(MenuShortcut, APressMatchesTheKeysTheTextTells)
{
    input_test::TemporaryDirectory directory;
    AcceleratorConfiguration configuration(directory.filePath("compositor.conf"));
    configuration.setConvention(input::ShortcutConvention::Command);
    const auto command = input::ShortcutConvention::Command;
    const auto pc = input::ShortcutConvention::Pc;
    constexpr uint32_t kShiftFlag = ui::ShiftModifier;
    const auto key = [](uint32_t keysym, uint32_t modifiers) {
        return PressedKey {keysym, keysym, keysym, modifiers};
    };

    // Command is the Super key as the accelerators see it.
    EXPECT_TRUE(pressMatches(command, configuration, key('n', MetaDown), "n", kControl));
    EXPECT_FALSE(pressMatches(command, configuration, key('n', ControlDown), "n", kControl));
    EXPECT_TRUE(pressMatches(pc, configuration, key('n', ControlDown), "n", kControl));
    EXPECT_FALSE(pressMatches(pc, configuration, key('n', MetaDown), "n", kControl));
    // A compositor shortcut is pressed with Control.
    EXPECT_TRUE(pressMatches(command, configuration, key('h', ControlDown), "h", kControl));
    EXPECT_FALSE(pressMatches(command, configuration, key('h', MetaDown), "h", kControl));
    // Shift chords, an upper-case entry key and press.
    EXPECT_TRUE(pressMatches(pc, configuration, key('N', ControlDown | ShiftDown), "N", kControl | kShiftFlag));
    EXPECT_TRUE(pressMatches(command, configuration, key('z', MetaDown | ShiftDown), "z", kControl | kShiftFlag));
    EXPECT_FALSE(pressMatches(command, configuration, key('z', MetaDown), "z", kControl | kShiftFlag));
    // Named keys and the other letter.
    EXPECT_TRUE(pressMatches(pc, configuration, key(0xff0d, ControlDown), "Return", kControl));
    EXPECT_TRUE(pressMatches(pc, configuration, key(0xffc2, NoModifier), "F5", 0));
    EXPECT_FALSE(pressMatches(pc, configuration, key('n', ControlDown), "m", kControl));
    EXPECT_FALSE(pressMatches(pc, configuration, key('n', NoModifier), "nosuchkey", 0));
    // A terminal keeps Control for its control characters.
    EXPECT_TRUE(pressMatches(command, configuration, key('c', ControlDown), "c", kControl, true));
}

TEST(MenuShortcut, ShiftedSymbolsAndOtherScriptsMatch)
{
    input_test::TemporaryDirectory directory;
    AcceleratorConfiguration configuration(directory.filePath("compositor.conf"));
    const auto pc = input::ShortcutConvention::Pc;
    constexpr uint32_t kShiftFlag = ui::ShiftModifier;

    // Ctrl+Shift+= on a US layout types plus: an entry of Control and plus,
    // or of Control, Shift and plus, or of Control and "+".
    const PressedKey plus {'=', '+', '=', ControlDown | ShiftDown};
    EXPECT_TRUE(pressMatches(pc, configuration, plus, "plus", kControl));
    EXPECT_TRUE(pressMatches(pc, configuration, plus, "+", kControl));
    EXPECT_TRUE(pressMatches(pc, configuration, plus, "plus", kControl | kShiftFlag));
    EXPECT_TRUE(pressMatches(pc, configuration, plus, "=", kControl | kShiftFlag));
    EXPECT_FALSE(pressMatches(pc, configuration, plus, "=", kControl));
    EXPECT_FALSE(pressMatches(pc, configuration, plus, "plus", kControl | kShiftFlag | ui::AltModifier));
    // Ctrl+Shift+/ is question.
    const PressedKey question {'/', '?', '/', ControlDown | ShiftDown};
    EXPECT_TRUE(pressMatches(pc, configuration, question, "question", kControl));
    EXPECT_TRUE(pressMatches(pc, configuration, question, "?", kControl));
    // Without Shift held the shifted symbol is not what was typed; plus,
    // the one exception, is checked with Chromium's zoom entries.
    const PressedKey slash {'/', '?', '/', ControlDown};
    EXPECT_FALSE(pressMatches(pc, configuration, slash, "question", kControl));
    EXPECT_FALSE(pressMatches(pc, configuration, slash, "question", kControl | kShiftFlag));
    EXPECT_FALSE(pressMatches(pc, configuration, slash, "question", kControl | ui::AltModifier));
    // Letters have no such second symbol.
    const PressedKey letter {'n', 'N', 'n', ControlDown};
    EXPECT_FALSE(pressMatches(pc, configuration, letter, "n", kControl | kShiftFlag));

    // A Cyrillic key on the Z position: the Latin shortcut still matches.
    const PressedKey cyrillic {0x044f, 0x042f, 'z', ControlDown};
    EXPECT_TRUE(pressMatches(pc, configuration, cyrillic, "z", kControl));
    EXPECT_FALSE(pressMatches(pc, configuration, cyrillic, "x", kControl));
}

TEST(MenuShortcut, BareModifiersAndTypingCannotMatch)
{
    EXPECT_FALSE(menuShortcutCanMatch(0xffe3, ControlDown));
    EXPECT_FALSE(menuShortcutCanMatch(0xffe1, ShiftDown));
    EXPECT_FALSE(menuShortcutCanMatch(0, ControlDown));
    EXPECT_FALSE(menuShortcutCanMatch('a', NoModifier));
    EXPECT_FALSE(menuShortcutCanMatch('a', ShiftDown));
    EXPECT_TRUE(menuShortcutCanMatch('a', ControlDown));
    EXPECT_TRUE(menuShortcutCanMatch('a', MetaDown | ShiftDown));
    EXPECT_TRUE(menuShortcutCanMatch(0xffc2, NoModifier));
    EXPECT_TRUE(menuShortcutCanMatch(0xff0d, NoModifier));
}

// What Chromium exports for View > Zoom In and Zoom Out is Control with "+"
// and "-"; it takes Ctrl+= and Ctrl+Shift+= and Ctrl+keypad plus for the one.
TEST(MenuShortcut, ChromiumsZoomEntriesMatchTheKeysItAccepts)
{
    input_test::TemporaryDirectory directory;
    AcceleratorConfiguration configuration(directory.filePath("compositor.conf"));
    const auto pc = input::ShortcutConvention::Pc;
    const auto command = input::ShortcutConvention::Command;
    const PressedKey equal {'=', '+', '=', ControlDown};
    const PressedKey shiftedEqual {'=', '+', '=', ControlDown | ShiftDown};
    const PressedKey keypadPlus {0xffab, 0xffab, 0xffab, ControlDown};
    const PressedKey minus {'-', '_', '-', ControlDown};
    const PressedKey keypadMinus {0xffad, 0xffad, 0xffad, ControlDown};

    for (const PressedKey &press : {equal, shiftedEqual, keypadPlus})
        EXPECT_TRUE(pressMatches(pc, configuration, press, "+", kControl));
    EXPECT_FALSE(pressMatches(pc, configuration, minus, "+", kControl));
    EXPECT_TRUE(pressMatches(pc, configuration, minus, "-", kControl));
    EXPECT_TRUE(pressMatches(pc, configuration, keypadMinus, "-", kControl));
    EXPECT_FALSE(pressMatches(pc, configuration, equal, "-", kControl));
    // Without Control it is no shortcut.
    EXPECT_FALSE(pressMatches(pc, configuration, PressedKey {'=', '+', '=', NoModifier}, "+", kControl));
    // Under the Command convention the same keys are pressed with Command.
    const PressedKey commandEqual {'=', '+', '=', MetaDown};
    EXPECT_TRUE(pressMatches(command, configuration, commandEqual, "+", kControl));
    EXPECT_FALSE(pressMatches(command, configuration, equal, "+", kControl));
}
