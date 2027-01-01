// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/xkb_tracker.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "input/xkb_tracker.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <iterator>
#include <span>
#include <string_view>

#include <linux/input-event-codes.h>

#include "core/logging.h"

namespace cutefish::input {

namespace {

// XKB text V1 and Xwayland carry at most four groups.
constexpr size_t kMaxGroups = 4;

constexpr std::array<std::pair<uint32_t, const char *>, 2> lockKeys {{
        {KEY_CAPSLOCK, XKB_MOD_NAME_CAPS},
        {KEY_NUMLOCK, XKB_MOD_NAME_NUM},
}};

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
    auto state = prepareState(*keymap, {}, 0);
    if (!state)
        return;
    applyKeymap(std::move(keymap), std::move(state));
}

XkbTracker::~XkbTracker() = default;

bool XkbTracker::updateKeyboardLayout(const std::string &name)
{
    auto keymap = compileKeymap(name);
    if (!keymap)
        return false;
    auto state = prepareState(*keymap, {}, 0);
    if (!state)
        return false;
    applyKeymap(std::move(keymap), std::move(state));
    return true;
}

bool XkbTracker::updateKeyboardLayouts(const std::vector<std::string> &layouts)
{
    auto keymap = compileKeymap(layouts);
    if (!keymap)
        return false;
    auto state = prepareState(*keymap, {}, 0);
    if (!state)
        return false;
    applyKeymap(std::move(keymap), std::move(state));
    return true;
}

bool XkbTracker::setActiveLayout(const std::string &name)
{
    const auto group = groupFor(name);
    return group && setGroup(*group);
}

XkbTracker::SharedKeymap XkbTracker::compileKeymap(const std::string &name,
                                                  const std::string &options) const
{
    if (name.empty() && options.empty())
        return compileKeymapFromNames(nullptr, {});

    // Keep the original parsing for saved single-layout settings.
    const auto dash = name.find('-');
    const std::string layout = name.substr(0, dash);
    const std::string variant = dash == std::string::npos ? std::string() : name.substr(dash + 1);
    xkb_rule_names names = {};
    names.model = "pc101";
    names.layout = name.empty() ? "us" : layout.c_str();
    names.variant = variant.c_str();
    names.options = options.c_str();
    return compileKeymapFromNames(&names, name.empty() ? std::vector<std::string> {}
                                                        : std::vector<std::string> {name});
}

XkbTracker::SharedKeymap XkbTracker::compileKeymap(const std::vector<std::string> &layouts,
                                                  const std::string &options) const
{
    if (!isValidLayoutList(layouts))
        return {};

    std::string layoutList;
    std::string variantList;
    for (const std::string &id : layouts) {
        const auto dash = id.find('-');
        if (!layoutList.empty()) {
            layoutList += ',';
            variantList += ',';
        }
        layoutList += id.substr(0, dash);
        variantList += dash == std::string::npos ? std::string() : id.substr(dash + 1);
    }

    xkb_rule_names names = {};
    names.model = "pc101";
    names.layout = layoutList.c_str();
    names.variant = variantList.c_str();
    names.options = options.c_str();
    auto keymap = compileKeymapFromNames(&names, layouts);
    if (keymap && xkb_keymap_num_layouts(keymap->handle.get()) != layouts.size()) {
        CF_WARNING(cfInput) << "The compiled xkb keymap has an unexpected number of layouts";
        return {};
    }
    return keymap;
}

bool XkbTracker::isValidLayoutList(const std::vector<std::string> &layouts)
{
    if (layouts.empty() || layouts.size() > kMaxGroups)
        return false;

    constexpr std::string_view nameCharacters =
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_";
    constexpr std::string_view variantCharacters =
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
    for (auto it = layouts.begin(); it != layouts.end(); ++it) {
        const std::string_view id = *it;
        const auto dash = id.find('-');
        const auto layout = id.substr(0, dash);
        const auto variant = dash == id.npos ? std::string_view {} : id.substr(dash + 1);
        // The lists are joined with commas, so nothing else may carry one, and a variant
        // that cannot be named is refused rather than silently dropped.
        if (layout.empty()
            || layout.find_first_not_of(nameCharacters) != std::string_view::npos
            || (dash != id.npos && variant.empty())
            || variant.find_first_not_of(variantCharacters) != std::string_view::npos
            || std::find(layouts.begin(), it, *it) != it)
            return false;
    }
    return true;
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
    // Inspect the compiled symbols, not locale names or a fixed QWERTY
    // position (e.g. French AZERTY and US Dvorak place letters differently).
    std::vector<xkb_layout_index_t> latinGroups;
    for (xkb_layout_index_t group = 0; group < xkb_keymap_num_layouts(handle.get()); ++group) {
        for (uint32_t code = KEY_1; code <= KEY_SLASH; ++code) {
            const xkb_keycode_t key = code + kEvdevToXkbOffset;
            const xkb_keysym_t *syms = nullptr;
            if (group < xkb_keymap_num_layouts_for_key(handle.get(), key)
                && xkb_keymap_key_get_syms_by_level(handle.get(), key, group, 0, &syms) == 1
                && xkb_keysym_to_lower(syms[0]) == XKB_KEY_a) {
                latinGroups.push_back(group);
                break;
            }
        }
    }
    return std::make_shared<Keymap>(Keymap {std::move(handle), std::move(layouts), std::move(latinGroups),
                                            names && names->options ? names->options : ""});
}

XkbTracker::State XkbTracker::prepareState(const Keymap &keymap,
                                          std::span<const uint32_t> heldKeys,
                                          xkb_layout_index_t group) const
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
        const bool held = std::find(heldKeys.begin(), heldKeys.end(), code) != heldKeys.end();
        if (held ? m_lockedBeforePress[i] : locked)
            locksBeforeReplay |= mask;
    }
    // The held keys are replayed in the group the state will keep, so a key resolves the
    // action it has there: its lock filter is what the release that follows acts on.
    const xkb_layout_index_t layouts = xkb_keymap_num_layouts(keymap.handle.get());
    xkb_state_update_mask(state.get(), 0, 0, locksBeforeReplay, 0, 0,
                          group < layouts ? group : xkb_layout_index_t(0));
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
    // The replacement may map a held lock key to an ordinary key (Colemak).
    // Finish its original action on the discarded state, not on the new map.
    if (m_state) {
        for (size_t i = 0; i < lockKeys.size(); ++i) {
            const auto &[code, name] = lockKeys[i];
            if (!m_lockOnRelease[i] && m_lockedBeforePress[i]) {
                xkb_state_update_key(m_state.get(), code + kEvdevToXkbOffset, XKB_KEY_UP);
                m_lockOnRelease[i] = isLocked(m_state.get(), name);
            }
        }
    }
    m_keymap = std::move(keymap);
    m_state = std::move(state);
    m_typesLatin = -1;
    m_shiftState.reset();
}

bool XkbTracker::hasLayouts(const std::vector<std::string> &layouts, const std::string &options) const
{
    return m_keymap && !layouts.empty() && m_keymap->layouts == layouts && m_keymap->options == options;
}

std::optional<xkb_layout_index_t> XkbTracker::groupFor(const Keymap &keymap, const std::string &name)
{
    if (name.empty())
        return xkb_layout_index_t(0);
    const auto &layouts = keymap.layouts;
    const auto it = std::find(layouts.begin(), layouts.end(), name);
    if (it == layouts.end())
        return std::nullopt;
    return xkb_layout_index_t(std::distance(layouts.begin(), it));
}

std::optional<xkb_layout_index_t> XkbTracker::groupFor(const std::string &name) const
{
    if (!m_keymap)
        return std::nullopt;
    return groupFor(*m_keymap, name);
}

bool XkbTracker::setGroup(xkb_layout_index_t group)
{
    if (!m_keymap || !m_state)
        return false;
    if (group >= xkb_keymap_num_layouts(m_keymap->handle.get()))
        return false;
    xkb_state *state = m_state.get();
    const xkb_layout_index_t before = xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_EFFECTIVE);
    // A held key's own group action goes, so the group asked for is the effective one.
    xkb_state_update_mask(state, xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED),
                          xkb_state_serialize_mods(state, XKB_STATE_MODS_LATCHED),
                          xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED), 0, 0, group);
    // The active group types its own letters, so the Latin fallback is asked again.
    m_typesLatin = -1;
    return before != xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_EFFECTIVE);
}

std::string XkbTracker::layoutName() const
{
    if (!m_keymap || !m_state)
        return std::string();
    const auto &layouts = m_keymap->layouts;
    const xkb_layout_index_t group =
            xkb_state_serialize_layout(m_state.get(), XKB_STATE_LAYOUT_EFFECTIVE);
    if (layouts.empty() || group >= layouts.size())
        return std::string();
    return layouts[group];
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
    if (!pressed) {
        for (size_t i = 0; i < lockKeys.size(); ++i) {
            const auto &[code, name] = lockKeys[i];
            if (evdevCode != code)
                continue;
            m_lockedBeforePress[i] = false;
            if (m_lockOnRelease[i]) {
                setLock(name, *m_lockOnRelease[i]);
                m_lockOnRelease[i].reset();
            }
        }
    }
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

uint32_t XkbTracker::shiftedKeysym(uint32_t evdevCode) const
{
    if (!m_state)
        return XKB_KEY_NoSymbol;
    const xkb_keycode_t keycode = evdevCode + kEvdevToXkbOffset;
    if (!m_shiftState) {
        m_shiftState.reset(xkb_state_new(m_keymap->handle.get()));
        if (!m_shiftState)
            return baseKeysym(evdevCode);
    }
    // The key's own layout group, which the state with nothing but Shift
    // does not know about.
    const xkb_layout_index_t layout = xkb_state_key_get_layout(m_state.get(), keycode);
    const xkb_mod_index_t shift = xkb_keymap_mod_get_index(m_keymap->handle.get(), XKB_MOD_NAME_SHIFT);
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
    if (m_typesLatin)
        return base;
    return usBaseKeysym(evdevCode, base);
}

uint32_t XkbTracker::usBaseKeysym(uint32_t evdevCode, uint32_t base) const
{
    if (m_latinKeymapFailed)
        return base;
    if (!m_latinKeymap) {
        xkb_rule_names names = {};
        names.model = "pc101";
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

uint32_t XkbTracker::shortcutKeysym(uint32_t evdevCode, uint32_t base) const
{
    const auto asciiAlnum = [](uint32_t sym) {
        return (sym >= XKB_KEY_a && sym <= XKB_KEY_z) || (sym >= XKB_KEY_0 && sym <= XKB_KEY_9);
    };
    // Modifiers, dead keys, media keys, keypad keys and control characters
    // must not gain another meaning, even on a remapped keyboard.
    if (!m_state || asciiAlnum(base) || xkb_keysym_to_utf32(base) < 0x20
        || (base >= XKB_KEY_KP_Space && base <= XKB_KEY_KP_Equal))
        return base;
    const auto &latin = m_keymap->latinGroups;
    const auto active = xkb_state_serialize_layout(m_state.get(), XKB_STATE_LAYOUT_EFFECTIVE);
    if (std::find(latin.begin(), latin.end(), active) != latin.end())
        return base;
    uint32_t fallback = base;
    if (latin.empty()) {
        fallback = usBaseKeysym(evdevCode, base);
    } else {
        const xkb_keysym_t *syms = nullptr;
        if (xkb_keymap_key_get_syms_by_level(m_keymap->handle.get(), evdevCode + kEvdevToXkbOffset,
                                             latin.front(), 0, &syms) == 1)
            fallback = xkb_keysym_to_lower(syms[0]);
    }
    return asciiAlnum(fallback) ? fallback : base;
}

std::optional<KeyStroke> XkbTracker::keyStroke(uint32_t keysym) const
{
    if (!m_state || keysym == XKB_KEY_NoSymbol)
        return std::nullopt;
    auto *handle = m_keymap->handle.get();
    const State scratch(xkb_state_new(handle));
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
    const xkb_keycode_t first = std::max<xkb_keycode_t>(xkb_keymap_min_keycode(handle),
                                                         kEvdevToXkbOffset);
    const xkb_keycode_t last = xkb_keymap_max_keycode(handle);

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

bool XkbTracker::numLock() const
{
    return m_state
            && xkb_state_mod_name_is_active(m_state.get(), XKB_MOD_NAME_NUM, XKB_STATE_MODS_LOCKED)
                    > 0;
}

bool XkbTracker::setNumLock(bool enabled)
{
    return setLock(XKB_MOD_NAME_NUM, enabled);
}

bool XkbTracker::setLock(const char *name, bool enabled)
{
    if (!m_keymap || !m_state)
        return false;
    const xkb_mod_index_t num = xkb_keymap_mod_get_index(m_keymap->handle.get(), name);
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
