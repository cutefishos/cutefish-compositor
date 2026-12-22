// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "input/keyboard_modifier_layout.h"

#include <string>
#include <vector>

#include "base/strings.h"

namespace cutefish::input {

static bool isAppleKeyboard(const KeyboardIdentity &keyboard)
{
    constexpr unsigned kAppleUsbVendor = 0x05ac;
    constexpr unsigned kAppleBluetoothVendor = 0x004c;

    // The vendor ids also catch the Magic Keyboard, whose name does not say Apple.
    if (keyboard.vendor == kAppleUsbVendor || keyboard.vendor == kAppleBluetoothVendor)
        return true;

    using base::strings::CaseSensitivity;
    using base::strings::SplitBehavior;
    std::vector<std::string> tokens;
    for (const auto &word : base::strings::split(keyboard.name, ' ',
                                                 SplitBehavior::SkipEmptyParts)) {
        for (auto &token : base::strings::split(word, '.', SplitBehavior::SkipEmptyParts))
            tokens.push_back(std::move(token));
    }
    return base::strings::contains(tokens, "apple", CaseSensitivity::Insensitive)
            && base::strings::contains(tokens, "keyboard", CaseSensitivity::Insensitive);
}

static bool isQemuKeyboard(const KeyboardIdentity &keyboard)
{
    constexpr unsigned kQemuVendor = 0x0627;
    return keyboard.vendor == kQemuVendor;
}

KeyboardModifierLayout keyboardModifierLayout(const KeyboardIdentity &keyboard,
                                              bool kernelSwapsAppleModifiers, bool appleHost)
{
    if (isAppleKeyboard(keyboard))
        return kernelSwapsAppleModifiers ? KeyboardModifierLayout::Pc
                                         : KeyboardModifierLayout::Apple;
    if (appleHost && isQemuKeyboard(keyboard))
        return KeyboardModifierLayout::Apple;
    return KeyboardModifierLayout::Pc;
}

} // namespace cutefish::input
