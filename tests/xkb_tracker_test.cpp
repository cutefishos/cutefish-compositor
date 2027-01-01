// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Cutefish counterpart to the XkbTracker half of
// chromium/src/components/exo/keyboard_unittest.cc.
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include <gtest/gtest.h>

#include <memory>
#include <vector>

#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon.h>

#include "input/xkb_tracker.h"
#include "process_test_util.h"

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

TEST(XkbTrackerTest, TheDefaultKeymapIgnoresEnvironmentNames)
{
    const cutefish::test::ScopedEnvironmentVariable layout("XKB_DEFAULT_LAYOUT", "de");
    const cutefish::test::ScopedEnvironmentVariable variant("XKB_DEFAULT_VARIANT", "nodeadkeys");
    const cutefish::test::ScopedEnvironmentVariable options("XKB_DEFAULT_OPTIONS", "ctrl:nocaps");
    XkbTracker tracker;
    EXPECT_EQ(XKB_KEY_y, tracker.keysym(KEY_Y));
    EXPECT_EQ(XKB_KEY_Caps_Lock, tracker.keysym(KEY_CAPSLOCK));
    ASSERT_TRUE(tracker.updateKeyboardLayout("de"));
    EXPECT_EQ(XKB_KEY_z, tracker.keysym(KEY_Y));
    ASSERT_TRUE(tracker.updateKeyboardLayout(""));
    EXPECT_EQ(XKB_KEY_y, tracker.keysym(KEY_Y));
    EXPECT_EQ(XKB_KEY_Caps_Lock, tracker.keysym(KEY_CAPSLOCK));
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

TEST(XkbTrackerTest, AReturnedLayoutNameSurvivesAKeymapChange)
{
    XkbTracker tracker;
    ASSERT_TRUE(tracker.updateKeyboardLayout("de"));
    const auto &previous = tracker.layoutName();

    ASSERT_TRUE(tracker.updateKeyboardLayout("us"));
    EXPECT_EQ("de", previous);
    EXPECT_EQ("us", tracker.layoutName());
}

TEST(XkbTrackerTest, ALayoutNameMayHaveAnExplicitlyEmptyVariant)
{
    XkbTracker tracker;
    ASSERT_TRUE(tracker.updateKeyboardLayout("de"));
    const std::string germanKeymap = tracker.keymap();

    ASSERT_TRUE(tracker.updateKeyboardLayout("de-"));
    EXPECT_EQ("de-", tracker.layoutName());
    EXPECT_EQ(germanKeymap, tracker.keymap());
    EXPECT_EQ(XKB_KEY_z, tracker.keysym(KEY_Y));
}

TEST(XkbTrackerTest, AKeymapHasAGroupPerLayoutInOrder)
{
    XkbTracker tracker;
    ASSERT_TRUE(tracker.updateKeyboardLayouts({"us", "ru", "ua"}));
    EXPECT_EQ(XKB_KEY_s, tracker.keysym(KEY_S));

    const auto context = std::unique_ptr<xkb_context, decltype(&xkb_context_unref)>(
            xkb_context_new(XKB_CONTEXT_NO_ENVIRONMENT_NAMES), xkb_context_unref);
    ASSERT_TRUE(context);
    const auto keymap = std::unique_ptr<xkb_keymap, decltype(&xkb_keymap_unref)>(
            xkb_keymap_new_from_string(context.get(), tracker.keymap().c_str(),
                                       XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS),
            xkb_keymap_unref);
    ASSERT_TRUE(keymap);
    ASSERT_EQ(3u, xkb_keymap_num_layouts(keymap.get()));

    const auto symbolAt = [&](uint32_t code, xkb_layout_index_t group) {
        const xkb_keysym_t *symbols = nullptr;
        const int count = xkb_keymap_key_get_syms_by_level(
                keymap.get(), code + XkbTracker::kEvdevToXkbOffset, group, 0, &symbols);
        return count > 0 ? symbols[0] : XKB_KEY_NoSymbol;
    };
    EXPECT_EQ(XKB_KEY_s, symbolAt(KEY_S, 0));
    EXPECT_EQ(XKB_KEY_Cyrillic_yeru, symbolAt(KEY_S, 1));
    EXPECT_EQ(XKB_KEY_Ukrainian_i, symbolAt(KEY_S, 2));
}

TEST(XkbTrackerTest, AGroupSwitchKeepsTheKeymapTheModifiersAndTheLocks)
{
    XkbTracker tracker;
    ASSERT_TRUE(tracker.updateKeyboardLayouts({"us", "ru", "ua"}));
    const std::string keymap = tracker.keymap();
    tracker.updateKey(KEY_CAPSLOCK, true);
    tracker.updateKey(KEY_CAPSLOCK, false);
    tracker.updateKey(KEY_LEFTSHIFT, true);
    const KeyboardModifiers before = tracker.modifiers();
    ASSERT_EQ(0u, before.group);

    ASSERT_TRUE(tracker.setActiveLayout("ru"));
    EXPECT_EQ(keymap, tracker.keymap());
    EXPECT_EQ(XKB_KEY_Cyrillic_yeru, tracker.keysym(KEY_S));
    EXPECT_EQ("ru", tracker.layoutName());
    const KeyboardModifiers after = tracker.modifiers();
    EXPECT_EQ(before.depressed, after.depressed);
    EXPECT_EQ(before.locked, after.locked);
    EXPECT_EQ(before.latched, after.latched);
    EXPECT_EQ(1u, after.group);
    EXPECT_TRUE(tracker.modifierActive(XKB_MOD_NAME_CAPS));

    // The same group again changes nothing, and a layout the keymap lacks is refused.
    EXPECT_FALSE(tracker.setActiveLayout("ru"));
    EXPECT_FALSE(tracker.setActiveLayout("fr"));
    EXPECT_EQ(keymap, tracker.keymap());
    EXPECT_EQ(1u, tracker.modifiers().group);

    // The Latin fallback follows the active group, not the compiled keymap.
    EXPECT_EQ(uint32_t(XKB_KEY_s), tracker.latinKeysym(KEY_S));

    ASSERT_TRUE(tracker.setActiveLayout("us"));
    EXPECT_EQ(0u, tracker.modifiers().group);
    EXPECT_EQ(XKB_KEY_s, tracker.keysym(KEY_S));
    tracker.updateKey(KEY_LEFTSHIFT, false);
    EXPECT_EQ(0u, tracker.modifiers().depressed);
    EXPECT_TRUE(tracker.modifierActive(XKB_MOD_NAME_CAPS));
}

TEST(XkbTrackerTest, AnEmptyNameSelectsTheFirstGroup)
{
    XkbTracker tracker;
    ASSERT_TRUE(tracker.updateKeyboardLayouts({"ru", "us"}));
    ASSERT_TRUE(tracker.setActiveLayout("us"));
    ASSERT_EQ(1u, tracker.modifiers().group);

    EXPECT_TRUE(tracker.setActiveLayout(""));
    EXPECT_EQ(0u, tracker.modifiers().group);
    EXPECT_EQ("ru", tracker.layoutName());
}

TEST(XkbTrackerTest, AnInvalidLayoutListLeavesThePreviousKeymapInPlace)
{
    XkbTracker tracker;
    ASSERT_TRUE(tracker.updateKeyboardLayouts({"us", "ru"}));
    const std::string keymap = tracker.keymap();

    for (const auto &layouts : std::vector<std::vector<std::string>> {
            {}, {""}, {"us", ""}, {"us", "us"}, {"us", "ru,ua"}, {"us", "de-"},
            {"us", "ru", "ua", "de", "fr"}}) {
        EXPECT_FALSE(tracker.updateKeyboardLayouts(layouts));
        EXPECT_EQ(keymap, tracker.keymap());
        EXPECT_EQ(0u, tracker.modifiers().group);
    }

    // The single-layout setter keeps its own, looser parsing.
    EXPECT_FALSE(tracker.updateKeyboardLayout("definitely-not-a-layout"));
    EXPECT_EQ(keymap, tracker.keymap());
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

TEST(XkbTrackerTest, CompositorShortcutLettersUseTheFirstLatinGroupWithoutChangingSpecialKeys)
{
    XkbTracker tracker;
    ASSERT_TRUE(tracker.updateKeyboardLayouts({"ru", "de", "us"}));
    const auto lookup = [&](uint32_t key) { return tracker.shortcutKeysym(key, tracker.baseKeysym(key)); };
    for (const char *active : {"de", "ru"}) {
        ASSERT_TRUE(tracker.setActiveLayout(active));
        EXPECT_EQ(XKB_KEY_z, lookup(KEY_Y)); // German QWERTZ, not US QWERTY.
        EXPECT_EQ(XKB_KEY_y, lookup(KEY_Z));
        for (const uint32_t key : {KEY_VOLUMEUP, KEY_LEFTCTRL, KEY_RIGHTALT, KEY_ESC, KEY_F1, KEY_KP1})
            EXPECT_EQ(tracker.baseKeysym(key), lookup(key));
    }
    ASSERT_TRUE(tracker.setActiveLayout("de"));
    EXPECT_EQ(XKB_KEY_udiaeresis, lookup(KEY_LEFTBRACE));
    ASSERT_TRUE(tracker.setActiveLayout("us"));
    EXPECT_EQ(XKB_KEY_y, lookup(KEY_Y));
}
