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
#include <iterator>

#include <linux/input-event-codes.h>

#include "core/logging.h"

namespace cutefish::input {

XkbTracker::XkbTracker()
    // Empty rule names compile xkbcommon's built-in defaults (us), never ones from the
    // environment; the layout comes from the keyboard settings alone.
    : m_context(xkb_context_new(XKB_CONTEXT_NO_ENVIRONMENT_NAMES))
{
    updateKeyboardLayoutInternal(nullptr);
}

XkbTracker::~XkbTracker() = default;

bool XkbTracker::updateKeyboardLayout(const std::string &name, const std::string &model)
{
    const char *const locks[] = {XKB_MOD_NAME_CAPS, XKB_MOD_NAME_NUM};
    bool locked[std::size(locks)] = {};
    for (size_t i = 0; i < std::size(locks); ++i)
        locked[i] = m_state
                && xkb_state_mod_name_is_active(m_state.get(), locks[i], XKB_STATE_MODS_LOCKED)
                        > 0;

    if (name.empty() && model.empty()) {
        if (!updateKeyboardLayoutInternal(nullptr))
            return false;
    } else {
        // "layout-variant".
        std::string layout = name;
        std::string variant;
        const size_t dash = name.find('-');
        if (dash != std::string::npos) {
            layout = name.substr(0, dash);
            variant = name.substr(dash + 1);
        }

        xkb_rule_names names = {};
        names.model = model.empty() ? "pc101" : model.c_str();
        names.layout = layout.empty() ? nullptr : layout.c_str();
        names.variant = variant.c_str();
        names.options = "";
        if (!updateKeyboardLayoutInternal(&names))
            return false;
    }
    if (model != m_model) {
        m_model = model;
        m_latinKeymap.reset();
        m_latinKeymapFailed = false;
    }
    m_layoutName = name;

    xkb_mod_mask_t lockedMask = 0;
    for (size_t i = 0; i < std::size(locks); ++i) {
        const xkb_mod_index_t index = xkb_keymap_mod_get_index(m_keymap.get(), locks[i]);
        if (locked[i] && index != XKB_MOD_INVALID)
            lockedMask |= 1u << index;
    }
    xkb_state_update_mask(m_state.get(), 0, 0, lockedMask, 0, 0, 0);
    return true;
}

bool XkbTracker::updateKeyboardLayoutInternal(const xkb_rule_names *names)
{
    if (!m_context) {
        CF_CRITICAL(cfInput) << "Failed to create an xkb context";
        return false;
    }

    std::unique_ptr<xkb_keymap, KeymapDeleter> keymap(
            xkb_keymap_new_from_names(m_context.get(), names, XKB_KEYMAP_COMPILE_NO_FLAGS));
    if (!keymap) {
        CF_WARNING(cfInput) << "Failed to compile the requested xkb keymap";
        return false;
    }

    std::unique_ptr<xkb_state, StateDeleter> state(xkb_state_new(keymap.get()));
    if (!state) {
        CF_WARNING(cfInput) << "Failed to create an xkb state";
        return false;
    }

    m_keymap = std::move(keymap);
    m_state = std::move(state);
    m_typesLatin = -1;
    m_shiftState.reset();
    return true;
}

void XkbTracker::updateKey(uint32_t evdevCode, bool pressed)
{
    if (!m_state)
        return;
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
    const int count = xkb_keymap_key_get_syms_by_level(m_keymap.get(), keycode, layout, 0, &syms);
    const xkb_keysym_t keysym =
            count > 0 ? syms[0] : xkb_state_key_get_one_sym(m_state.get(), keycode);
    return xkb_keysym_to_lower(keysym);
}

uint32_t XkbTracker::shiftedKeysym(uint32_t evdevCode) const
{
    if (!m_state)
        return XKB_KEY_NoSymbol;
    const xkb_keycode_t keycode = evdevCode + kEvdevToXkbOffset;
    if (!m_shiftState) {
        m_shiftState.reset(xkb_state_new(m_keymap.get()));
        if (!m_shiftState)
            return baseKeysym(evdevCode);
    }
    // The key's own layout group, which the state with nothing but Shift
    // does not know about.
    const xkb_layout_index_t layout = xkb_state_key_get_layout(m_state.get(), keycode);
    const xkb_mod_index_t shift = xkb_keymap_mod_get_index(m_keymap.get(), XKB_MOD_NAME_SHIFT);
    xkb_state_update_mask(m_shiftState.get(), shift == XKB_MOD_INVALID ? 0 : 1u << shift, 0, 0, 0, 0, layout);
    return xkb_keysym_to_lower(xkb_state_key_get_one_sym(m_shiftState.get(), keycode));
}

uint32_t XkbTracker::latinKeysym(uint32_t evdevCode) const
{
    const uint32_t base = baseKeysym(evdevCode);
    if (m_typesLatin < 0) {
        const uint32_t a = baseKeysym(KEY_A);
        m_typesLatin = a >= XKB_KEY_a && a <= XKB_KEY_z ? 1 : 0;
    }
    // A layout with Latin letters, accented or not, keeps its own symbols.
    if (m_typesLatin || m_latinKeymapFailed)
        return base;
    if (!m_latinKeymap) {
        xkb_rule_names names = {};
        names.model = m_model.empty() ? "pc101" : m_model.c_str();
        names.layout = "us";
        names.variant = "";
        names.options = "";
        m_latinKeymap.reset(xkb_keymap_new_from_names(m_context.get(), &names, XKB_KEYMAP_COMPILE_NO_FLAGS));
        if (!m_latinKeymap) {
            m_latinKeymapFailed = true;
            return base;
        }
    }
    const xkb_keysym_t *syms = nullptr;
    if (xkb_keymap_key_get_syms_by_level(m_latinKeymap.get(), evdevCode + kEvdevToXkbOffset, 0, 0, &syms) < 1)
        return base;
    return xkb_keysym_to_lower(syms[0]);
}

std::optional<KeyStroke> XkbTracker::keyStroke(uint32_t keysym) const
{
    if (!m_state || keysym == XKB_KEY_NoSymbol)
        return std::nullopt;
    const std::unique_ptr<xkb_state, StateDeleter> scratch(xkb_state_new(m_keymap.get()));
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
    const xkb_keycode_t first = std::max<xkb_keycode_t>(xkb_keymap_min_keycode(m_keymap.get()),
                                                         kEvdevToXkbOffset);
    const xkb_keycode_t last = xkb_keymap_max_keycode(m_keymap.get());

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

    char *text = xkb_keymap_get_as_string(m_keymap.get(), XKB_KEYMAP_FORMAT_TEXT_V1);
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
    return m_keymap && xkb_keymap_key_repeats(m_keymap.get(), evdevCode + kEvdevToXkbOffset);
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

bool XkbTracker::numLock() const
{
    return m_state
            && xkb_state_mod_name_is_active(m_state.get(), XKB_MOD_NAME_NUM, XKB_STATE_MODS_LOCKED)
                    > 0;
}

bool XkbTracker::setNumLock(bool enabled)
{
    if (!m_keymap || !m_state)
        return false;
    const xkb_mod_index_t num = xkb_keymap_mod_get_index(m_keymap.get(), XKB_MOD_NAME_NUM);
    if (num == XKB_MOD_INVALID)
        return false;
    xkb_state *state = m_state.get();
    const xkb_mod_mask_t mask = 1u << num;
    const xkb_mod_mask_t current = xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED);
    const xkb_mod_mask_t updated = enabled ? (current | mask) : (current & ~mask);
    if (updated == current)
        return false;
    xkb_state_update_mask(state, xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED),
                          xkb_state_serialize_mods(state, XKB_STATE_MODS_LATCHED), updated,
                          xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_DEPRESSED),
                          xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_LATCHED),
                          xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_LOCKED));
    return true;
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
