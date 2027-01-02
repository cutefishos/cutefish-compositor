// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "accelerators/menu_shortcut.h"


#include <xkbcommon/xkbcommon.h>

#include "accelerators/accelerator.h"
#include "accelerators/accelerator_configuration.h"
#include "base/strings.h"
#include "input/key_translator.h"
#include "input/xkb_tracker.h"
#include "ui/event.h"

namespace cutefish::accelerators {

namespace {

struct Resolved {
    uint32_t keysym = XKB_KEY_NoSymbol;
    input::PressedShortcut pressed;
    // The entry is pressed with the Super key itself.
    bool super = false;
};

Resolved resolve(const std::string &key, uint32_t modifiers, input::ShortcutConvention convention, bool terminal,
                 bool bindsCommand, const AcceleratorConfiguration *configuration)
{
    Resolved result;
    uint32_t keysym = XKB_KEY_NoSymbol;
    if (key.size() == 1)
        keysym = xkb_utf32_to_keysym(uint32_t(static_cast<unsigned char>(base::strings::toAsciiLower(key[0]))));
    if (keysym == XKB_KEY_NoSymbol)
        keysym = xkb_keysym_from_name(key.c_str(), XKB_KEYSYM_NO_FLAGS);
    if (keysym == XKB_KEY_NoSymbol)
        return result;
    result.keysym = keysym;

    const bool ctrl = modifiers & ui::ControlModifier;
    const bool alt = modifiers & ui::AltModifier;
    const bool shift = modifiers & ui::ShiftModifier;
    input::PressedShortcut pressed = input::pressedShortcut(convention, terminal, keysym, ctrl, alt, shift);
    // A Command shortcut the compositor takes never reaches the application,
    // so the Control key is the one to press; Quit is the same either way.
    // A program that binds Command gets Control as its own Control key, so
    // nothing else reaches the entry, and the compositor's Command shortcuts
    // there are the ones its platform reserves for the same actions.
    if (pressed.command && !bindsCommand && configuration) {
        uint32_t flags = MetaDown;
        if (pressed.alt)
            flags |= AltDown;
        if (pressed.shift)
            flags |= ShiftDown;
        const AcceleratorAction *action = configuration->findAcceleratorAction(Accelerator(keysym, flags));
        if (action && *action != AcceleratorAction::QuitApplication)
            pressed = {false, ctrl, alt, shift};
    }
    // A program that binds Command receives the Control key as Super, so its
    // Super entries are pressed with Control.
    result.super = modifiers & ui::SuperModifier;
    if (result.super && bindsCommand && convention == input::ShortcutConvention::Command) {
        pressed.control = true;
        result.super = false;
    }
    result.pressed = pressed;
    return result;
}

} // namespace

std::string menuShortcutText(const std::string &key, uint32_t modifiers, input::ShortcutConvention convention,
                             bool terminal, bool bindsCommand, const AcceleratorConfiguration *configuration)
{
    const Resolved resolved = resolve(key, modifiers, convention, terminal, bindsCommand, configuration);
    if (resolved.keysym == XKB_KEY_NoSymbol)
        return {};
    const input::PressedShortcut &pressed = resolved.pressed;

    std::string text;
    if (pressed.control)
        text += "Ctrl+";
    if (pressed.command)
        text += "Command+";
    if (pressed.alt)
        text += "Alt+";
    if (pressed.shift)
        text += "Shift+";
    if (resolved.super)
        text += "Super+";
    if (key.size() == 1 && key[0] >= 'a' && key[0] <= 'z') {
        text += char(key[0] - 'a' + 'A');
    } else if (key.size() == 1 && (static_cast<unsigned char>(key[0]) < 0x20 || key[0] == 0x7f)) {
        // A control character, such as Escape, which shows nothing by itself.
        char name[64];
        if (xkb_keysym_get_name(resolved.keysym, name, sizeof(name)) > 0)
            text += name;
    } else {
        text += key;
    }
    return text;
}

PressedKey pressedKey(const input::XkbTracker &xkb, uint32_t keysym, uint32_t modifiers, uint32_t evdevCode)
{
    return {keysym, xkb.shiftedKeysym(evdevCode), xkb.latinKeysym(evdevCode), modifiers};
}

bool menuShortcutCanMatch(uint32_t keysym, uint32_t modifiers)
{
    if (keysym == XKB_KEY_NoSymbol || isModifierKeysym(keysym))
        return false;
    // Typing, with or without Shift, is not a shortcut.
    return (modifiers & (ControlDown | AltDown | MetaDown)) || keysym >= 0xff00;
}

MenuShortcutPress::MenuShortcutPress(input::ShortcutConvention convention, bool terminal, bool bindsCommand,
                                     const AcceleratorConfiguration *configuration, const PressedKey &key)
    : m_convention(convention)
    , m_terminal(terminal)
    , m_bindsCommand(bindsCommand)
    , m_configuration(configuration)
    , m_key(key)
{
    m_key.keysym = xkb_keysym_to_lower(m_key.keysym);
    m_key.shiftedKeysym = xkb_keysym_to_lower(m_key.shiftedKeysym);
    m_key.latinKeysym = xkb_keysym_to_lower(m_key.latinKeysym);
    // The keypad's symbols stand for the same symbols on the main keys.
    switch (m_key.keysym) {
    case XKB_KEY_KP_Add:
        m_keypadSymbol = XKB_KEY_plus;
        break;
    case XKB_KEY_KP_Subtract:
        m_keypadSymbol = XKB_KEY_minus;
        break;
    case XKB_KEY_KP_Multiply:
        m_keypadSymbol = XKB_KEY_asterisk;
        break;
    case XKB_KEY_KP_Divide:
        m_keypadSymbol = XKB_KEY_slash;
        break;
    default:
        break;
    }
}

bool MenuShortcutPress::matches(const std::string &key, uint32_t modifiers) const
{
    const Resolved resolved = resolve(key, modifiers, m_convention, m_terminal, m_bindsCommand, m_configuration);
    if (resolved.keysym == XKB_KEY_NoSymbol)
        return false;
    uint32_t wanted = NoModifier;
    if (resolved.pressed.control)
        wanted |= ControlDown;
    if (resolved.pressed.command || resolved.super)
        wanted |= MetaDown;
    if (resolved.pressed.alt)
        wanted |= AltDown;
    if (resolved.pressed.shift)
        wanted |= ShiftDown;
    const uint32_t pressed = m_key.modifiers & kModifierMask;
    const uint32_t keysym = resolved.keysym;
    if ((keysym == m_key.keysym || keysym == m_keypadSymbol) && pressed == wanted)
        return true;
    // A symbol Shift types on the key, such as plus or question, is the
    // entry's key without Shift being one of its modifiers. Programs that
    // zoom in on plus take the key without Shift as well.
    if (keysym == m_key.shiftedKeysym && keysym != m_key.keysym) {
        if ((pressed & ShiftDown) && (pressed == wanted || (pressed & ~ShiftDown) == wanted))
            return true;
        if (keysym == XKB_KEY_plus && pressed == wanted)
            return true;
    }
    // A layout without Latin letters keeps the shortcuts of the first Latin one.
    return keysym == m_key.latinKeysym && pressed == wanted;
}

} // namespace cutefish::accelerators
