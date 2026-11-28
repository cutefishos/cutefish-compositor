// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/xkb_tracker.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "input/xkb_tracker.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <string_view>

#include <linux/input-event-codes.h>

#include "core/logging.h"

namespace cutefish::input {

namespace {

constexpr std::array lockKeys {
        std::pair {KEY_CAPSLOCK, XKB_MOD_NAME_CAPS},
        std::pair {KEY_NUMLOCK, XKB_MOD_NAME_NUM},
};

bool isLocked(xkb_state *state, const char *name)
{
    return state && xkb_state_mod_name_is_active(state, name, XKB_STATE_MODS_LOCKED) > 0;
}

} // namespace

XkbTracker::XkbTracker()
    : XkbTracker(nullptr)
{
}

XkbTracker::XkbTracker(SharedKeymap keymap)
    // Empty rule names compile xkbcommon's built-in defaults (us), never ones from the
    // environment; the layout comes from the keyboard settings alone.
    : m_context(xkb_context_new(XKB_CONTEXT_NO_ENVIRONMENT_NAMES))
{
    if (!keymap)
        keymap = compileKeymap("");
    if (!keymap)
        return;
    auto state = prepareState(*keymap, {});
    if (!state)
        return;

    const xkb_mod_index_t num = xkb_keymap_mod_get_index(keymap->handle.get(), XKB_MOD_NAME_NUM);
    if (num != XKB_MOD_INVALID)
        xkb_state_update_mask(state.get(), 0, 0, 1u << num, 0, 0, 0);
    applyKeymap(std::move(keymap), std::move(state));
}

XkbTracker::~XkbTracker() = default;

bool XkbTracker::updateKeyboardLayout(const std::string &name)
{
    auto keymap = compileKeymap(name);
    if (!keymap)
        return false;
    auto state = prepareState(*keymap, {});
    if (!state)
        return false;
    applyKeymap(std::move(keymap), std::move(state));
    return true;
}

XkbTracker::SharedKeymap XkbTracker::compileKeymap(const std::string &name) const
{
    if (name.empty())
        return compileKeymapFromNames(nullptr, {});

    // Keep the original parsing for saved single-layout settings.
    const auto dash = name.find('-');
    const std::string layout = name.substr(0, dash);
    const std::string variant = dash == std::string::npos ? std::string() : name.substr(dash + 1);
    xkb_rule_names names = {};
    names.model = "pc101";
    names.layout = layout.c_str();
    names.variant = variant.c_str();
    names.options = "";
    return compileKeymapFromNames(&names, {name});
}

XkbTracker::SharedKeymap XkbTracker::compileKeymap(const std::vector<std::string> &layouts) const
{
    // XKB text V1 and Xwayland support up to four groups.
    if (layouts.empty() || layouts.size() > 4)
        return {};

    constexpr std::string_view nameCharacters =
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_";
    constexpr std::string_view variantCharacters =
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
    std::string layoutList;
    std::string variantList;
    for (auto it = layouts.begin(); it != layouts.end(); ++it) {
        const std::string_view id = *it;
        const auto dash = id.find('-');
        const auto layout = id.substr(0, dash);
        const auto variant = dash == id.npos ? std::string_view {} : id.substr(dash + 1);
        if (layout.empty() || layout.find_first_not_of(nameCharacters) != id.npos
            || (dash != id.npos && variant.empty())
            || variant.find_first_not_of(variantCharacters) != id.npos
            || std::find(layouts.begin(), it, id) != it)
            return {};
        if (it != layouts.begin()) {
            layoutList += ',';
            variantList += ',';
        }
        layoutList += layout;
        variantList += variant;
    }

    xkb_rule_names names = {};
    names.model = "pc101";
    names.layout = layoutList.c_str();
    names.variant = variantList.c_str();
    names.options = "";
    auto keymap = compileKeymapFromNames(&names, layouts);
    if (keymap && xkb_keymap_num_layouts(keymap->handle.get()) != layouts.size()) {
        CF_WARNING(cfInput) << "The compiled xkb keymap has an unexpected number of layouts";
        return {};
    }
    return keymap;
}

XkbTracker::SharedKeymap XkbTracker::compileKeymapFromNames(const xkb_rule_names *names,
                                                           std::vector<std::string> layouts) const
{
    if (!m_context) {
        CF_CRITICAL(cfInput) << "Failed to create an xkb context";
        return {};
    }

    std::unique_ptr<xkb_keymap, KeymapDeleter> handle(
            xkb_keymap_new_from_names(m_context.get(), names, XKB_KEYMAP_COMPILE_NO_FLAGS));
    if (!handle) {
        CF_WARNING(cfInput) << "Failed to compile the requested xkb keymap";
        return {};
    }
    return std::make_shared<Keymap>(Keymap {std::move(handle), std::move(layouts)});
}

XkbTracker::State XkbTracker::prepareState(const Keymap &keymap,
                                         std::span<const uint32_t> heldKeys) const
{
    State state(xkb_state_new(keymap.handle.get()));
    if (!state) {
        CF_WARNING(cfInput) << "Failed to create an xkb state";
        return {};
    }

    xkb_mod_mask_t namedLocks = 0;
    xkb_mod_mask_t currentLocks = 0;
    xkb_mod_mask_t locksBeforeReplay = 0;
    for (size_t i = 0; i < lockKeys.size(); ++i) {
        const auto &[code, name] = lockKeys[i];
        const auto index = xkb_keymap_mod_get_index(keymap.handle.get(), name);
        if (index == XKB_MOD_INVALID)
            continue;
        const xkb_mod_mask_t mask = 1u << index;
        namedLocks |= mask;
        const bool locked = isLocked(m_state.get(), name);
        if (locked)
            currentLocks |= mask;
        // Lock actions remember whether they should unlock on release.
        const bool held = std::ranges::find(heldKeys, code) != heldKeys.end();
        if (held ? m_lockedBeforePress[i] : locked)
            locksBeforeReplay |= mask;
    }
    xkb_state_update_mask(state.get(), 0, 0, locksBeforeReplay, 0, 0, 0);
    for (const uint32_t code : heldKeys)
        xkb_state_update_key(state.get(), code + kEvdevToXkbOffset, XKB_KEY_DOWN);

    // A layout can give a held key a different action. Keep the named locks
    // as they were at the time of the change.
    const auto locked = xkb_state_serialize_mods(state.get(), XKB_STATE_MODS_LOCKED);
    if ((locked & namedLocks) != currentLocks) {
        xkb_state_update_mask(state.get(),
                              xkb_state_serialize_mods(state.get(), XKB_STATE_MODS_DEPRESSED),
                              xkb_state_serialize_mods(state.get(), XKB_STATE_MODS_LATCHED),
                              (locked & ~namedLocks) | currentLocks,
                              xkb_state_serialize_layout(state.get(), XKB_STATE_LAYOUT_DEPRESSED),
                              xkb_state_serialize_layout(state.get(), XKB_STATE_LAYOUT_LATCHED),
                              xkb_state_serialize_layout(state.get(), XKB_STATE_LAYOUT_LOCKED));
    }
    return state;
}

void XkbTracker::applyKeymap(SharedKeymap keymap, State state)
{
    m_keymap = std::move(keymap);
    m_state = std::move(state);
}

std::string XkbTracker::layoutName() const
{
    return !m_keymap || m_keymap->layouts.empty() ? std::string() : m_keymap->layouts.front();
}

void XkbTracker::updateKey(uint32_t evdevCode, bool pressed)
{
    if (!m_state)
        return;
    if (pressed) {
        for (size_t i = 0; i < lockKeys.size(); ++i) {
            const auto &[code, name] = lockKeys[i];
            if (evdevCode == code)
                m_lockedBeforePress[i] = isLocked(m_state.get(), name);
        }
    }
    xkb_state_update_key(m_state.get(), evdevCode + kEvdevToXkbOffset,
                         pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
}

uint32_t XkbTracker::keysym(uint32_t evdevCode) const
{
    if (!m_state)
        return XKB_KEY_NoSymbol;
    return xkb_state_key_get_one_sym(m_state.get(), evdevCode + kEvdevToXkbOffset);
}

uint32_t XkbTracker::baseKeysym(uint32_t evdevCode) const
{
    if (!m_state)
        return XKB_KEY_NoSymbol;
    const xkb_keycode_t keycode = evdevCode + kEvdevToXkbOffset;
    const xkb_layout_index_t layout = xkb_state_key_get_layout(m_state.get(), keycode);
    const xkb_keysym_t *syms = nullptr;
    const int count = xkb_keymap_key_get_syms_by_level(m_keymap->handle.get(), keycode, layout, 0,
                                                      &syms);
    const xkb_keysym_t keysym =
            count > 0 ? syms[0] : xkb_state_key_get_one_sym(m_state.get(), keycode);
    return xkb_keysym_to_lower(keysym);
}

std::optional<KeyStroke> XkbTracker::keyStroke(uint32_t keysym) const
{
    if (!m_state || keysym == XKB_KEY_NoSymbol)
        return std::nullopt;
    auto *keymap = m_keymap->handle.get();
    const State scratch(xkb_state_new(keymap));
    if (!scratch)
        return std::nullopt;

    // The modifier each key sets, read from the keymap rather than assumed.
    const auto maskOf = [&](uint32_t evdevCode) {
        xkb_state_update_mask(scratch.get(), 0, 0, 0, 0, 0, 0);
        xkb_state_update_key(scratch.get(), evdevCode + kEvdevToXkbOffset, XKB_KEY_DOWN);
        return xkb_state_serialize_mods(scratch.get(), XKB_STATE_MODS_DEPRESSED);
    };
    std::vector<std::pair<uint32_t, xkb_mod_mask_t>> keys {{KEY_LEFTSHIFT, maskOf(KEY_LEFTSHIFT)}};
    if (baseKeysym(KEY_RIGHTALT) == XKB_KEY_ISO_Level3_Shift)
        keys.emplace_back(KEY_RIGHTALT, maskOf(KEY_RIGHTALT));

    const xkb_mod_mask_t locked = xkb_state_serialize_mods(m_state.get(), XKB_STATE_MODS_LOCKED);
    const xkb_layout_index_t layout =
            xkb_state_serialize_layout(m_state.get(), XKB_STATE_LAYOUT_EFFECTIVE);
    const xkb_keycode_t first = std::max<xkb_keycode_t>(xkb_keymap_min_keycode(keymap),
                                                         kEvdevToXkbOffset);
    const xkb_keycode_t last = xkb_keymap_max_keycode(keymap);

    // Subsets of `keys` in order of size: none, Shift, AltGr, both.
    const uint32_t combinations = 1u << keys.size();
    for (uint32_t size = 0; size <= keys.size(); ++size) {
        for (uint32_t combination = 0; combination < combinations; ++combination) {
            if (uint32_t(std::popcount(combination)) != size)
                continue;
            KeyStroke stroke;
            xkb_mod_mask_t depressed = 0;
            for (size_t i = 0; i < keys.size(); ++i) {
                if (combination & (1u << i)) {
                    stroke.modifiers.push_back(keys[i].first);
                    depressed |= keys[i].second;
                }
            }
            xkb_state_update_mask(scratch.get(), depressed, 0, locked, 0, 0, layout);
            for (xkb_keycode_t keycode = first; keycode <= last; ++keycode) {
                if (xkb_state_key_get_one_sym(scratch.get(), keycode) == keysym) {
                    stroke.key = keycode - kEvdevToXkbOffset;
                    return stroke;
                }
            }
        }
    }
    return std::nullopt;
}

bool XkbTracker::modifierPressed(const char *name) const
{
    return m_state
            && xkb_state_mod_name_is_active(
                       m_state.get(), name,
                       static_cast<xkb_state_component>(XKB_STATE_MODS_DEPRESSED
                                                        | XKB_STATE_MODS_LATCHED))
            > 0;
}

std::string XkbTracker::keymap() const
{
    if (!m_keymap)
        return std::string();

    char *text = xkb_keymap_get_as_string(m_keymap->handle.get(), XKB_KEYMAP_FORMAT_TEXT_V1);
    if (!text)
        return std::string();

    std::string result(text);
    std::free(text);
    return result;
}

KeyboardModifiers XkbTracker::modifiers() const
{
    if (!m_state)
        return KeyboardModifiers();

    return KeyboardModifiers {
            xkb_state_serialize_mods(m_state.get(), XKB_STATE_MODS_DEPRESSED),
            xkb_state_serialize_mods(m_state.get(), XKB_STATE_MODS_LOCKED),
            xkb_state_serialize_mods(m_state.get(), XKB_STATE_MODS_LATCHED),
            xkb_state_serialize_layout(m_state.get(), XKB_STATE_LAYOUT_EFFECTIVE),
    };
}

bool XkbTracker::keyRepeats(uint32_t evdevCode) const
{
    return m_keymap
            && xkb_keymap_key_repeats(m_keymap->handle.get(), evdevCode + kEvdevToXkbOffset);
}

uint32_t XkbTracker::leds() const
{
    if (!m_state)
        return 0;
    uint32_t leds = 0;
    for (const auto &[name, led] : {std::pair {XKB_LED_NAME_NUM, KeyboardLed::NumLock},
                                    std::pair {XKB_LED_NAME_CAPS, KeyboardLed::CapsLock},
                                    std::pair {XKB_LED_NAME_SCROLL, KeyboardLed::ScrollLock}}) {
        if (xkb_state_led_name_is_active(m_state.get(), name) > 0)
            leds |= led;
    }
    return leds;
}

bool XkbTracker::copyLocks(const XkbTracker &source)
{
    if (!m_state || !source.m_state)
        return false;
    xkb_state *state = m_state.get();
    const xkb_mod_mask_t locked =
            xkb_state_serialize_mods(source.m_state.get(), XKB_STATE_MODS_LOCKED);
    const xkb_layout_index_t lockedLayout =
            xkb_state_serialize_layout(source.m_state.get(), XKB_STATE_LAYOUT_LOCKED);
    if (locked == xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED)
        && lockedLayout == xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_LOCKED))
        return false;
    xkb_state_update_mask(state, xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED),
                          xkb_state_serialize_mods(state, XKB_STATE_MODS_LATCHED), locked,
                          xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_DEPRESSED),
                          xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_LATCHED),
                          lockedLayout);
    return true;
}

bool XkbTracker::modifierActive(const char *name) const
{
    return m_state
            && xkb_state_mod_name_is_active(m_state.get(), name, XKB_STATE_MODS_EFFECTIVE) > 0;
}

} // namespace cutefish::input
