// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/xkb_tracker.h
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#ifndef CUTEFISH_INPUT_XKB_TRACKER_H_
#define CUTEFISH_INPUT_XKB_TRACKER_H_

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <xkbcommon/xkbcommon.h>

#include "input/types.h"

namespace cutefish::input {

// The evdev key that types a keysym, with the modifier keys to hold for it.
struct KeyStroke {
    uint32_t key = 0;
    std::vector<uint32_t> modifiers;
};

class XkbTracker
{
public:
    XkbTracker();
    XkbTracker(const XkbTracker &) = delete;
    XkbTracker &operator=(const XkbTracker &) = delete;
    ~XkbTracker();

    // Comma-separated layout[-variant] entries. An empty name uses the built-in default.
    // Returns false and keeps the previous keymap on failure; only Caps Lock and Num Lock carry over.
    bool updateKeyboardLayout(const std::string &name, const std::string &options = {});
    uint32_t layoutCount() const;
    std::string_view activeLayout() const;
    std::string layoutDescription(uint32_t group) const;
    bool setLayoutGroup(uint32_t group);

    // Returns whether the effective layout changed.
    bool updateKey(uint32_t evdevCode, bool pressed, std::optional<uint32_t> physicalCode = {});

    uint32_t keysym(uint32_t evdevCode) const;

    // Lower-cased, at the base shift level of the active layout: Shift+1 is "1", not "!".
    uint32_t baseKeysym(uint32_t evdevCode) const;

    // What the key types with Shift held, whatever is held now: plus on the
    // equal key of a US layout. Lower-cased, so a letter is its base keysym.
    uint32_t shiftedKeysym(uint32_t evdevCode) const;

    // The base keysym of the key, or the one a US layout has there when the
    // active layout types no Latin letters at all (another script), so
    // shortcuts keep their letters; layouts with accented Latin letters keep
    // their own symbols.
    uint32_t latinKeysym(uint32_t evdevCode) const;

    // Uses Shift and the layout's AltGr at most, fewest modifiers first; nothing when no key types it.
    std::optional<KeyStroke> keyStroke(uint32_t keysym) const;

    // Whether a modifier is depressed or latched, ignoring locks: Caps Lock
    // does not make Ctrl+A a different accelerator.
    bool modifierPressed(const char *name) const;

    // Empty for the built-in default.
    const std::string &layoutName() const { return m_layoutName; }
    bool keyRepeats(uint32_t evdevCode) const;

    // The keymap in XKB_KEYMAP_FORMAT_TEXT_V1, which is what
    // wl_keyboard.keymap carries.
    std::string keymap() const;

    KeyboardModifiers modifiers() const;
    bool modifierActive(const char *name) const;

    // The lock lights the state has on, as KeyboardLed bits.
    uint32_t leds() const;

    bool numLock() const;
    bool setNumLock(bool enabled);

    // Takes the locked modifiers and layout of `source`, which must run the
    // same keymap. Returns whether anything changed.
    bool copyLocks(const XkbTracker &source);

    // Evdev codes are offset by 8 from xkb keycodes; the shift comes from X11's
    // keycode range and every Linux keymap is written against it.
    static constexpr uint32_t kEvdevToXkbOffset = 8;

private:
    struct ContextDeleter {
        void operator()(xkb_context *context) const { xkb_context_unref(context); }
    };

    struct KeymapDeleter {
        void operator()(xkb_keymap *keymap) const { xkb_keymap_unref(keymap); }
    };

    struct StateDeleter {
        void operator()(xkb_state *state) const { xkb_state_unref(state); }
    };

    bool updateKeyboardLayoutInternal(const xkb_rule_names *names);

    std::unique_ptr<xkb_context, ContextDeleter> m_context;
    std::unique_ptr<xkb_keymap, KeymapDeleter> m_keymap;
    std::unique_ptr<xkb_state, StateDeleter> m_state;
    // Group actions follow the physical keyboard even when Command swaps Alt and Meta.
    std::unique_ptr<xkb_state, StateDeleter> m_physicalState;
    mutable std::unique_ptr<xkb_keymap, KeymapDeleter> m_latinKeymap;
    mutable bool m_latinKeymapFailed = false;
    // A state with only Shift down, made on first use for the current keymap.
    mutable std::unique_ptr<xkb_state, StateDeleter> m_shiftState;
    // Whether the keymap types a-z on the A key; -1 until asked.
    mutable int m_typesLatin = -1;
    std::string m_layoutName;
};

} // namespace cutefish::input

#endif // CUTEFISH_INPUT_XKB_TRACKER_H_
