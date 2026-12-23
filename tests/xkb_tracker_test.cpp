// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Cutefish counterpart to the XkbTracker half of
// chromium/src/components/exo/keyboard_unittest.cc.
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include <gtest/gtest.h>

#include <vector>

#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon.h>

#include "input/xkb_tracker.h"

using namespace cutefish::input;

TEST(XkbTrackerTest, TheDefaultKeymapCompilesAndIsSerializable)
{
    XkbTracker tracker;
    const std::string keymap = tracker.keymap();

    EXPECT_FALSE(keymap.empty());
    EXPECT_NE(std::string::npos, keymap.find("xkb_keymap"));
    EXPECT_NE(std::string::npos, keymap.find("xkb_symbols"));
}

TEST(XkbTrackerTest, KeysymsFollowTheEvdevOffset)
{
    XkbTracker tracker;
    EXPECT_EQ(XKB_KEY_a, tracker.keysym(KEY_A));
    EXPECT_EQ(XKB_KEY_1, tracker.keysym(KEY_1));
}

TEST(XkbTrackerTest, ShiftChangesTheEffectiveKeysymAndTheModifierMask)
{
    XkbTracker tracker;
    EXPECT_EQ(0u, tracker.modifiers().depressed);

    tracker.updateKey(KEY_LEFTSHIFT, true);
    const KeyboardModifiers pressed = tracker.modifiers();
    EXPECT_NE(0u, pressed.depressed);
    EXPECT_EQ(XKB_KEY_A, tracker.keysym(KEY_A));

    tracker.updateKey(KEY_LEFTSHIFT, false);
    EXPECT_EQ(0u, tracker.modifiers().depressed);
    EXPECT_EQ(XKB_KEY_a, tracker.keysym(KEY_A));
}

TEST(XkbTrackerTest, CapsLockLatchesIntoTheLockedMask)
{
    XkbTracker tracker;
    tracker.updateKey(KEY_CAPSLOCK, true);
    tracker.updateKey(KEY_CAPSLOCK, false);

    const KeyboardModifiers modifiers = tracker.modifiers();
    EXPECT_NE(0u, modifiers.locked);
    EXPECT_EQ(0u, modifiers.depressed);
    EXPECT_EQ(XKB_KEY_A, tracker.keysym(KEY_A));
}

TEST(XkbTrackerTest, NumLockStartsOffAndCanBeSet)
{
    XkbTracker tracker;
    EXPECT_FALSE(tracker.numLock());
    EXPECT_FALSE(tracker.modifierActive(XKB_MOD_NAME_NUM));
    EXPECT_EQ(0u, tracker.leds());
    EXPECT_EQ(XKB_KEY_KP_End, tracker.keysym(KEY_KP1));
    EXPECT_EQ(0u, tracker.modifiers().depressed);

    tracker.updateKey(KEY_NUMLOCK, true);
    tracker.updateKey(KEY_NUMLOCK, false);
    EXPECT_TRUE(tracker.numLock());
    EXPECT_TRUE(tracker.modifierActive(XKB_MOD_NAME_NUM));
    EXPECT_EQ(KeyboardLed::NumLock, tracker.leds());
    EXPECT_EQ(XKB_KEY_KP_1, tracker.keysym(KEY_KP1));

    tracker.updateKey(KEY_CAPSLOCK, true);
    tracker.updateKey(KEY_CAPSLOCK, false);
    tracker.updateKey(KEY_LEFTSHIFT, true);
    EXPECT_FALSE(tracker.setNumLock(true));
    EXPECT_TRUE(tracker.setNumLock(false));
    EXPECT_FALSE(tracker.numLock());
    EXPECT_EQ(KeyboardLed::CapsLock, tracker.leds());
    EXPECT_TRUE(tracker.modifierPressed(XKB_MOD_NAME_SHIFT));
    EXPECT_TRUE(tracker.setNumLock(true));
    EXPECT_TRUE(tracker.numLock());
    EXPECT_EQ(KeyboardLed::CapsLock | KeyboardLed::NumLock, tracker.leds());
    EXPECT_TRUE(tracker.modifierPressed(XKB_MOD_NAME_SHIFT));
}

TEST(XkbTrackerTest, TheLockLightsFollowTheLocks)
{
    XkbTracker tracker;
    EXPECT_EQ(0u, tracker.leds());

    tracker.updateKey(KEY_CAPSLOCK, true);
    tracker.updateKey(KEY_CAPSLOCK, false);
    EXPECT_EQ(KeyboardLed::CapsLock, tracker.leds());
    tracker.updateKey(KEY_NUMLOCK, true);
    tracker.updateKey(KEY_NUMLOCK, false);
    EXPECT_EQ(KeyboardLed::CapsLock | KeyboardLed::NumLock, tracker.leds());

    ASSERT_TRUE(tracker.updateKeyboardLayout("de"));
    EXPECT_EQ(KeyboardLed::CapsLock | KeyboardLed::NumLock, tracker.leds());
    tracker.updateKey(KEY_NUMLOCK, true);
    tracker.updateKey(KEY_NUMLOCK, false);
    EXPECT_EQ(KeyboardLed::CapsLock, tracker.leds());
    tracker.updateKey(KEY_CAPSLOCK, true);
    tracker.updateKey(KEY_CAPSLOCK, false);
    EXPECT_EQ(0u, tracker.leds());
}

TEST(XkbTrackerTest, CopyingLocksKeepsTheHeldModifiers)
{
    XkbTracker source;
    XkbTracker tracker;
    source.updateKey(KEY_CAPSLOCK, true);
    source.updateKey(KEY_CAPSLOCK, false);
    tracker.updateKey(KEY_LEFTSHIFT, true);

    EXPECT_TRUE(tracker.copyLocks(source));
    EXPECT_FALSE(tracker.copyLocks(source));
    EXPECT_EQ(KeyboardLed::CapsLock, tracker.leds());
    EXPECT_TRUE(tracker.modifierPressed(XKB_MOD_NAME_SHIFT));

    tracker.updateKey(KEY_LEFTSHIFT, false);
    EXPECT_FALSE(tracker.modifierPressed(XKB_MOD_NAME_SHIFT));
    EXPECT_EQ(KeyboardLed::CapsLock, tracker.leds());
}

TEST(XkbTrackerTest, ANamedLayoutReplacesTheKeymap)
{
    XkbTracker tracker;
    const std::string original = tracker.keymap();

    ASSERT_TRUE(tracker.updateKeyboardLayout("de"));
    const std::string german = tracker.keymap();
    EXPECT_NE(original, german);
    EXPECT_EQ(XKB_KEY_z, tracker.keysym(KEY_Y));
}

TEST(XkbTrackerTest, ALayoutChangeKeepsTheLocksAndAnEmptyNameRestoresTheDefault)
{
    XkbTracker tracker;
    const std::string original = tracker.keymap();
    tracker.updateKey(KEY_CAPSLOCK, true);
    tracker.updateKey(KEY_CAPSLOCK, false);
    tracker.updateKey(KEY_LEFTSHIFT, true);

    ASSERT_TRUE(tracker.updateKeyboardLayout("de"));
    EXPECT_EQ("de", tracker.layoutName());
    EXPECT_TRUE(tracker.modifierActive(XKB_MOD_NAME_CAPS));
    EXPECT_FALSE(tracker.modifierPressed(XKB_MOD_NAME_SHIFT));

    ASSERT_TRUE(tracker.updateKeyboardLayout(""));
    EXPECT_TRUE(tracker.layoutName().empty());
    EXPECT_EQ(original, tracker.keymap());
    EXPECT_TRUE(tracker.modifierActive(XKB_MOD_NAME_CAPS));
}

TEST(XkbTrackerTest, AnUncompilableLayoutLeavesThePreviousKeymapInPlace)
{
    XkbTracker tracker;
    ASSERT_TRUE(tracker.updateKeyboardLayout("de"));
    const std::string german = tracker.keymap();

    EXPECT_FALSE(tracker.updateKeyboardLayout("definitely-not-a-layout"));
    EXPECT_EQ(german, tracker.keymap());
    EXPECT_EQ(XKB_KEY_z, tracker.keysym(KEY_Y));
}

TEST(XkbTrackerTest, AKeyStrokeUsesTheFewestModifiers)
{
    XkbTracker tracker;
    const auto plain = tracker.keyStroke(XKB_KEY_a);
    ASSERT_TRUE(plain);
    EXPECT_EQ(uint32_t(KEY_A), plain->key);
    EXPECT_TRUE(plain->modifiers.empty());

    const auto shifted = tracker.keyStroke(XKB_KEY_exclam);
    ASSERT_TRUE(shifted);
    EXPECT_EQ(uint32_t(KEY_1), shifted->key);
    EXPECT_EQ(std::vector<uint32_t> {KEY_LEFTSHIFT}, shifted->modifiers);

    EXPECT_FALSE(tracker.keyStroke(XKB_KEY_Greek_alpha));
    EXPECT_FALSE(tracker.keyStroke(XKB_KEY_NoSymbol));
}

TEST(XkbTrackerTest, AKeyStrokeFollowsTheLayoutAndItsAltGr)
{
    XkbTracker tracker;
    ASSERT_TRUE(tracker.updateKeyboardLayout("de"));

    const auto z = tracker.keyStroke(XKB_KEY_z);
    ASSERT_TRUE(z);
    EXPECT_EQ(uint32_t(KEY_Y), z->key);

    const auto at = tracker.keyStroke(XKB_KEY_at);
    ASSERT_TRUE(at);
    EXPECT_EQ(uint32_t(KEY_Q), at->key);
    EXPECT_EQ(std::vector<uint32_t> {KEY_RIGHTALT}, at->modifiers);
}

TEST(XkbTrackerTest, AKeyStrokeAccountsForCapsLock)
{
    XkbTracker tracker;
    tracker.updateKey(KEY_CAPSLOCK, true);
    tracker.updateKey(KEY_CAPSLOCK, false);

    const auto upper = tracker.keyStroke(XKB_KEY_A);
    ASSERT_TRUE(upper);
    EXPECT_EQ(uint32_t(KEY_A), upper->key);
    EXPECT_TRUE(upper->modifiers.empty());
}

TEST(XkbTrackerTest, ALatinKeysymStandsInForAnotherScript)
{
    XkbTracker tracker;
    EXPECT_EQ(uint32_t(XKB_KEY_z), tracker.latinKeysym(KEY_Z));
    ASSERT_TRUE(tracker.updateKeyboardLayout("ru"));
    EXPECT_NE(uint32_t(XKB_KEY_z), tracker.baseKeysym(KEY_Z));
    EXPECT_EQ(uint32_t(XKB_KEY_z), tracker.latinKeysym(KEY_Z));
    EXPECT_EQ(uint32_t(XKB_KEY_a), tracker.latinKeysym(KEY_A));

    // A layout with Latin letters never borrows a US symbol.
    ASSERT_TRUE(tracker.updateKeyboardLayout("de"));
    EXPECT_EQ(uint32_t(XKB_KEY_ssharp), tracker.latinKeysym(KEY_MINUS));
    EXPECT_EQ(uint32_t(XKB_KEY_udiaeresis), tracker.latinKeysym(KEY_LEFTBRACE));
    ASSERT_TRUE(tracker.updateKeyboardLayout("fr"));
    EXPECT_EQ(uint32_t(XKB_KEY_agrave), tracker.baseKeysym(KEY_0));
    EXPECT_EQ(uint32_t(XKB_KEY_agrave), tracker.latinKeysym(KEY_0));
    EXPECT_EQ(uint32_t(XKB_KEY_eacute), tracker.latinKeysym(KEY_2));
    // And Cyrillic falls back again after them.
    ASSERT_TRUE(tracker.updateKeyboardLayout("ru"));
    EXPECT_EQ(uint32_t(XKB_KEY_z), tracker.latinKeysym(KEY_Z));
}

TEST(XkbTrackerTest, TheShiftedKeysymDoesNotDependOnWhatIsHeld)
{
    XkbTracker tracker;
    EXPECT_EQ(uint32_t(XKB_KEY_plus), tracker.shiftedKeysym(KEY_EQUAL));
    EXPECT_EQ(uint32_t(XKB_KEY_question), tracker.shiftedKeysym(KEY_SLASH));
    EXPECT_EQ(uint32_t(XKB_KEY_a), tracker.shiftedKeysym(KEY_A));
    EXPECT_EQ(uint32_t(XKB_KEY_equal), tracker.baseKeysym(KEY_EQUAL));

    // Control alone held: the key still types equal, and its shifted symbol is plus.
    tracker.updateKey(KEY_LEFTCTRL, true);
    EXPECT_EQ(uint32_t(XKB_KEY_equal), tracker.keysym(KEY_EQUAL));
    EXPECT_EQ(uint32_t(XKB_KEY_plus), tracker.shiftedKeysym(KEY_EQUAL));
    tracker.updateKey(KEY_LEFTCTRL, false);

    ASSERT_TRUE(tracker.updateKeyboardLayout("de"));
    EXPECT_EQ(uint32_t(XKB_KEY_plus), tracker.baseKeysym(KEY_RIGHTBRACE));
    EXPECT_EQ(uint32_t(XKB_KEY_asterisk), tracker.shiftedKeysym(KEY_RIGHTBRACE));
}

TEST(XkbTrackerTest, LayoutOptionsAndManualSelectionShareTheSameState)
{
    XkbTracker tracker;
    ASSERT_TRUE(tracker.updateKeyboardLayout("us,ru", "grp:alt_shift_toggle,ctrl:nocaps"));
    ASSERT_EQ(2u, tracker.layoutCount());
    EXPECT_FALSE(tracker.layoutDescription(1).empty());
    EXPECT_EQ(XKB_KEY_a, tracker.latinKeysym(KEY_A));
    tracker.updateKey(KEY_LEFTALT, true);
    tracker.updateKey(KEY_LEFTSHIFT, true);
    tracker.updateKey(KEY_LEFTSHIFT, false);
    tracker.updateKey(KEY_LEFTALT, false);
    EXPECT_EQ(1u, tracker.modifiers().group);
    EXPECT_EQ(XKB_KEY_Cyrillic_ef, tracker.keysym(KEY_A));
    EXPECT_EQ(XKB_KEY_a, tracker.latinKeysym(KEY_A));
    EXPECT_FALSE(tracker.setLayoutGroup(2));
    EXPECT_EQ(1u, tracker.modifiers().group);
    tracker.updateKey(KEY_CAPSLOCK, true);
    ASSERT_TRUE(tracker.setLayoutGroup(0));
    EXPECT_TRUE(tracker.modifierPressed(XKB_MOD_NAME_CTRL));
    tracker.updateKey(KEY_CAPSLOCK, false);
    EXPECT_EQ(0u, tracker.modifiers().group);
    EXPECT_EQ(XKB_KEY_a, tracker.keysym(KEY_A));
}

TEST(XkbTrackerTest, VariantsStayWithTheirGroups)
{
    XkbTracker tracker;
    ASSERT_TRUE(tracker.updateKeyboardLayout("us,us-dvorak"));
    EXPECT_EQ(XKB_KEY_q, tracker.keysym(KEY_Q));
    ASSERT_TRUE(tracker.setLayoutGroup(1));
    EXPECT_EQ(XKB_KEY_apostrophe, tracker.keysym(KEY_Q));
}
