// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <cstdint>
#include <string>

#include "input/types.h"

namespace cutefish::input {
class XkbTracker;
}

namespace cutefish::accelerators {

class AcceleratorConfiguration;

// The keys the user presses for a menu entry's key equivalent `key` (a
// character or a keysym name) with ui modifiers, as text; empty for a key
// xkb does not know. `terminal` is the menu's window being a terminal,
// `bindsCommand` its program binding the Command key itself.
std::string menuShortcutText(const std::string &key, uint32_t modifiers, input::ShortcutConvention convention,
                             bool terminal, bool bindsCommand, const AcceleratorConfiguration *configuration);

// What a key press can be matched by: its keysym at the layout's base level,
// the one it types under Shift, and the one the first Latin layout has on
// the key, each lower-cased, with the accelerator Modifier flags held.
struct PressedKey {
    uint32_t keysym = 0;
    uint32_t shiftedKeysym = 0;
    uint32_t latinKeysym = 0;
    uint32_t modifiers = 0;
};

// The press of `evdevCode` as the accelerators see it, `keysym` being its
// base keysym, read from the keyboard state the key went down in.
PressedKey pressedKey(const input::XkbTracker &xkb, uint32_t keysym, uint32_t modifiers, uint32_t evdevCode);

// Whether a press can be anyone's key equivalent at all: not a modifier by
// itself, not typing.
bool menuShortcutCanMatch(uint32_t keysym, uint32_t modifiers);

// One key press and the state of the window it goes to, resolved once, asked
// of any number of entries. It matches the keys menuShortcutText tells.
class MenuShortcutPress
{
public:
    MenuShortcutPress(input::ShortcutConvention convention, bool terminal, bool bindsCommand,
                      const AcceleratorConfiguration *configuration, const PressedKey &key);

    bool matches(const std::string &key, uint32_t modifiers) const;

private:
    input::ShortcutConvention m_convention;
    bool m_terminal;
    bool m_bindsCommand;
    const AcceleratorConfiguration *m_configuration;
    PressedKey m_key;
    uint32_t m_keypadSymbol = 0;
};

} // namespace cutefish::accelerators
