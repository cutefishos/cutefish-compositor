// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/xkb_tracker.h
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#ifndef CUTEFISH_INPUT_XKB_TRACKER_H_
#define CUTEFISH_INPUT_XKB_TRACKER_H_

#include <array>
#include <memory>
#include <optional>
#include <span>
#include <string>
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

    // Everything after the first '-' is the variant; an empty name is the built-in default.
    // Returns false and keeps the previous keymap on failure; only Caps Lock and Num Lock carry over.
    bool updateKeyboardLayout(const std::string &name);

    void updateKey(uint32_t evdevCode, bool pressed);

    uint32_t keysym(uint32_t evdevCode) const;

    // Lower-cased, at the base shift level of the active layout: Shift+1 is "1", not "!".
    uint32_t baseKeysym(uint32_t evdevCode) const;

    // Uses Shift and the layout's AltGr at most, fewest modifiers first; nothing when no key types it.
    std::optional<KeyStroke> keyStroke(uint32_t keysym) const;

    // Whether a modifier is depressed or latched, ignoring locks: Caps Lock
    // does not make Ctrl+A a different accelerator.
    bool modifierPressed(const char *name) const;

    // The first configured layout, or empty for the built-in default.
    std::string layoutName() const;
    bool keyRepeats(uint32_t evdevCode) const;

    // The keymap in XKB_KEYMAP_FORMAT_TEXT_V1, which is what
    // wl_keyboard.keymap carries.
    std::string keymap() const;

    KeyboardModifiers modifiers() const;
    bool modifierActive(const char *name) const;

    // The lock lights the state has on, as KeyboardLed bits.
    uint32_t leds() const;

    // Takes the locked modifiers and layout of `source`, which must run the
    // same keymap. Returns whether anything changed.
    bool copyLocks(const XkbTracker &source);

    // Evdev codes are offset by 8 from xkb keycodes; the shift comes from X11's
    // keycode range and every Linux keymap is written against it.
    static constexpr uint32_t kEvdevToXkbOffset = 8;

private:
    friend class Seat;

    struct ContextDeleter {
        void operator()(xkb_context *context) const { xkb_context_unref(context); }
    };

    struct KeymapDeleter {
        void operator()(xkb_keymap *keymap) const { xkb_keymap_unref(keymap); }
    };

    struct StateDeleter {
        void operator()(xkb_state *state) const { xkb_state_unref(state); }
    };

    struct Keymap {
        std::unique_ptr<xkb_keymap, KeymapDeleter> handle;
        std::vector<std::string> layouts;
    };
    using SharedKeymap = std::shared_ptr<const Keymap>;
    using State = std::unique_ptr<xkb_state, StateDeleter>;

    explicit XkbTracker(SharedKeymap keymap);
    SharedKeymap compileKeymap(const std::string &name) const;
    SharedKeymap compileKeymap(const std::vector<std::string> &layouts) const;
    SharedKeymap compileKeymapFromNames(const xkb_rule_names *names,
                                       std::vector<std::string> layouts) const;
    State prepareState(const Keymap &keymap, std::span<const uint32_t> heldKeys) const;
    void applyKeymap(SharedKeymap keymap, State state);

    std::unique_ptr<xkb_context, ContextDeleter> m_context;
    SharedKeymap m_keymap;
    State m_state;
    // Caps Lock and Num Lock can unlock on release.
    std::array<bool, 2> m_lockedBeforePress {};
};

} // namespace cutefish::input

#endif // CUTEFISH_INPUT_XKB_TRACKER_H_
