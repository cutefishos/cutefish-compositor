// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/xkb_tracker.h
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a
//
// The shared keymap with a group per layout follows cutefishos/cutefish-compositor#110
// by belzEnn <vladimirlytvynenko1@gmail.com>, adapted to this revision.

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

    // The same for one keymap with a group per layout ID, in the order given.
    bool updateKeyboardLayouts(const std::vector<std::string> &layouts);

    // Switches to another layout of the compiled keymap, without compiling a new one:
    // the keymap, the held keys and the locks stay as they are. An empty name is the
    // first group; false when the keymap has no such layout.
    bool setActiveLayout(const std::string &name);

    void updateKey(uint32_t evdevCode, bool pressed);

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

    // For compositor shortcuts only: prefer the active group's symbols. An
    // alternate script can borrow a letter or digit from the first configured
    // Latin group, or from US when none is configured. Never changes XKB state.
    uint32_t shortcutKeysym(uint32_t evdevCode, uint32_t base) const;

    // Uses Shift and the layout's AltGr at most, fewest modifiers first; nothing when no key types it.
    std::optional<KeyStroke> keyStroke(uint32_t keysym) const;

    // Whether a modifier is depressed or latched, ignoring locks: Caps Lock
    // does not make Ctrl+A a different accelerator.
    bool modifierPressed(const char *name) const;

    // The active layout ID, or empty for the built-in default.
    std::string layoutName() const;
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
        // The layout IDs in group order; empty for the built-in default.
        std::vector<std::string> layouts;
        std::vector<xkb_layout_index_t> latinGroups;
        std::string options;
    };
    using SharedKeymap = std::shared_ptr<const Keymap>;
    using State = std::unique_ptr<xkb_state, StateDeleter>;

    explicit XkbTracker(SharedKeymap keymap);
    // Whether `layouts` can become the groups of one keymap.
    static bool isValidLayoutList(const std::vector<std::string> &layouts);
    SharedKeymap compileKeymap(const std::string &name, const std::string &options = {}) const;
    SharedKeymap compileKeymap(const std::vector<std::string> &layouts, const std::string &options = {}) const;
    SharedKeymap compileKeymapFromNames(const xkb_rule_names *names,
                                        std::vector<std::string> layouts) const;
    // A state for `keymap` with `heldKeys` down, replayed in `group`, and the locks this state had.
    State prepareState(const Keymap &keymap, std::span<const uint32_t> heldKeys,
                       xkb_layout_index_t group) const;
    void applyKeymap(SharedKeymap keymap, State state);
    bool hasLayouts(const std::vector<std::string> &layouts, const std::string &options) const;
    // The group of `keymap` that `name` selects; an empty name is the first.
    static std::optional<xkb_layout_index_t> groupFor(const Keymap &keymap, const std::string &name);
    std::optional<xkb_layout_index_t> groupFor(const std::string &name) const;
    // Returns whether the effective group changed.
    bool setGroup(xkb_layout_index_t group);
    bool setLock(const char *name, bool enabled);
    uint32_t usBaseKeysym(uint32_t evdevCode, uint32_t fallback) const;

    std::unique_ptr<xkb_context, ContextDeleter> m_context;
    SharedKeymap m_keymap;
    State m_state;
    mutable std::unique_ptr<xkb_keymap, KeymapDeleter> m_latinKeymap;
    mutable bool m_latinKeymapFailed = false;
    // A state with only Shift down, made on first use for the current keymap.
    mutable std::unique_ptr<xkb_state, StateDeleter> m_shiftState;
    // Whether the keymap types a-z on the A key; -1 until asked.
    mutable int m_typesLatin = -1;
    // Caps Lock and Num Lock can unlock on release.
    std::array<bool, 2> m_lockedBeforePress {};
    std::array<std::optional<bool>, 2> m_lockOnRelease {};
};

} // namespace cutefish::input

#endif // CUTEFISH_INPUT_XKB_TRACKER_H_
