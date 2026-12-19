// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "input/keyboard_modifier_layout.h"

using namespace cutefish::input;

TEST(KeyboardModifierLayoutTest, AppleKeyboardsByVendorOrName)
{
    EXPECT_EQ(keyboardModifierLayout({0x05ac, "Magic Keyboard"}, false, false),
              KeyboardModifierLayout::Apple);
    EXPECT_EQ(keyboardModifierLayout({0x004c, "Magic Keyboard with Touch ID"}, false, false),
              KeyboardModifierLayout::Apple);
    EXPECT_EQ(keyboardModifierLayout({0x1234, "Apple Inc. Apple Internal Keyboard"}, false, false),
              KeyboardModifierLayout::Apple);
    EXPECT_EQ(keyboardModifierLayout({0x046d, "Logitech USB Keyboard"}, false, false),
              KeyboardModifierLayout::Pc);
}

TEST(KeyboardModifierLayoutTest, KernelSwapMakesAppleKeyboardsPc)
{
    EXPECT_EQ(keyboardModifierLayout({0x05ac, "Magic Keyboard"}, true, false),
              KeyboardModifierLayout::Pc);
}

TEST(KeyboardModifierLayoutTest, QemuKeyboardFollowsHost)
{
    EXPECT_EQ(keyboardModifierLayout({0x0627, "QEMU QEMU USB Keyboard"}, false, true),
              KeyboardModifierLayout::Apple);
    EXPECT_EQ(keyboardModifierLayout({0x0627, "QEMU QEMU USB Keyboard"}, false, false),
              KeyboardModifierLayout::Pc);
    EXPECT_EQ(keyboardModifierLayout({0x046d, "Logitech USB Keyboard"}, false, true),
              KeyboardModifierLayout::Pc);
}
