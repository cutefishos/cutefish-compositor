// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "input/keyboard_settings.h"
#include "core/logging.h"

#include <algorithm>
#include <limits>

#include <xkbcommon/xkbcommon.h>

#include "core/preferences.h"
#include "input/dbus_export.h"
#include "input/types.h"

namespace cutefish::input {

static constexpr auto service = "org.cutefish.Keyboard1";
static constexpr auto path = "/org/cutefish/Keyboard1";
static constexpr auto group = "Keyboard/";

static constexpr auto pcConvention = "pc";
static constexpr auto commandConvention = "command";

static bool compilesLayout(const std::string &name)
{
    if (name.empty())
        return false;
    std::string layout = name;
    std::string variant;
    const size_t separator = name.find('-');
    if (separator != std::string::npos) {
        layout = name.substr(0, separator);
        variant = name.substr(separator + 1);
    }
    if (layout.empty() || (separator != std::string::npos && variant.empty())
        || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")
                != std::string::npos)
        return false;

    xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
    if (!context)
        return false;
    xkb_rule_names rules {};
    rules.model = "pc101";
    rules.layout = layout.c_str();
    rules.variant = variant.c_str();
    rules.options = "";
    xkb_keymap *keymap = xkb_keymap_new_from_names(context, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);
    const bool valid = keymap != nullptr;
    if (keymap)
        xkb_keymap_unref(keymap);
    xkb_context_unref(context);
    return valid;
}

// What xkbcommon compiles for empty rule names.
static std::string defaultLayout()
{
    return "us";
}

static int storedMilliseconds(const base::Settings &settings, const std::string &key,
                              int fallback, int min, int max)
{
    // A value out of int's range is not a number either.
    constexpr int64_t invalid = std::numeric_limits<int64_t>::min();
    const int64_t value = settings.intValue(key, invalid);
    if (!settings.contains(key))
        return std::clamp(fallback, min, max);
    if (value == invalid || value < std::numeric_limits<int>::min()
        || value > std::numeric_limits<int>::max())
        return fallback;
    return std::clamp(int(value), min, max);
}

KeyboardSettings::KeyboardSettings(const std::string &settingsFile)
    : m_settings(settingsFile.empty() ? preferencesFile("compositor") : settingsFile)
{
    m_repeatEnabled = m_settings.boolValue("Keyboard/repeatEnabled", true);
    m_repeatDelay = storedMilliseconds(m_settings, "Keyboard/repeatDelay", kDefaultKeyRepeatDelayMs,
                                       kMinRepeatDelayMs, kMaxRepeatDelayMs);
    m_repeatInterval = storedMilliseconds(m_settings, "Keyboard/repeatInterval",
                                          kDefaultKeyRepeatIntervalMs, kMinRepeatIntervalMs,
                                          kMaxRepeatIntervalMs);
    m_layout = m_settings.stringValue("Keyboard/layout");
    m_layouts = m_settings.stringListValue("Keyboard/layouts");
    std::erase_if(m_layouts, [](const std::string &name) { return !compilesLayout(name); });
    if (m_layouts.empty())
        m_layouts.push_back(m_layout.empty() || !compilesLayout(m_layout) ? defaultLayout() : m_layout);
    if (!m_layout.empty() && compilesLayout(m_layout)
        && std::find(m_layouts.begin(), m_layouts.end(), m_layout) == m_layouts.end())
        m_layouts.push_back(m_layout);
    if (m_settings.stringValue("Keyboard/shortcutConvention") == pcConvention)
        m_shortcutConvention = ShortcutConvention::Pc;
}

KeyboardSettings::~KeyboardSettings() = default;

bool KeyboardSettings::registerService()
{
    if (m_object)
        return true;
    auto exported = DBusExport::create(service, path, service);
    if (!exported) {
        CF_WARNING(cfInput) << "Cannot export keyboard settings: no session bus";
        return false;
    }
    base::dbus::Object &object = exported->object();
    object.addProperty("repeatEnabled", [this] { return m_repeatEnabled; });
    object.addProperty("repeatDelay", [this] { return int32_t(m_repeatDelay); });
    object.addProperty("repeatInterval", [this] { return int32_t(m_repeatInterval); });
    object.addProperty("layout", [this] { return layout(); });
    object.addProperty("layouts", [this] { return m_layouts; });
    object.addProperty("shortcutConvention", [this] { return shortcutConventionName(); });
    object.addMethod("setRepeatEnabled", [this](bool enabled) { setRepeatEnabled(enabled); },
                     base::dbus::ArgumentNames{{"enabled"}, {}});
    object.addMethod("setRepeatDelay",
                     [this](int32_t milliseconds) { setRepeatDelay(milliseconds); },
                     base::dbus::ArgumentNames{{"milliseconds"}, {}});
    object.addMethod("setRepeatInterval",
                     [this](int32_t milliseconds) { setRepeatInterval(milliseconds); },
                     base::dbus::ArgumentNames{{"milliseconds"}, {}});
    object.addMethod("setLayout", [this](const std::string &name) { return setLayout(name); },
                     base::dbus::ArgumentNames{{"name"}, {"result"}});
    object.addMethod("setLayouts",
                     [this](const std::vector<std::string> &layouts) { return setLayouts(layouts); },
                     base::dbus::ArgumentNames{{"layouts"}, {"result"}});
    object.addMethod("setShortcutConvention",
                     [this](const std::string &name) { return setShortcutConvention(name); },
                     base::dbus::ArgumentNames{{"name"}, {"result"}});
    for (const char *member : {"repeatEnabledChanged", "repeatDelayChanged",
                               "repeatIntervalChanged", "layoutChanged", "layoutsChanged",
                               "shortcutConventionChanged"})
        object.addSignal(member, "");
    if (!exported->publish("keyboard settings"))
        return false;
    m_object = std::move(exported);
    return true;
}

void KeyboardSettings::notify(const base::Signal<> &signal, const char *member)
{
    signal();
    if (m_object)
        m_object->emitSignal(member);
}

void KeyboardSettings::setLayoutApplier(LayoutApplier applier)
{
    m_applier = std::move(applier);
    if (m_layout.empty() || !m_applier || m_applier(m_layout))
        return;
    CF_WARNING(cfInput).printf("Cannot use the saved keyboard layout \"%s\"", m_layout.c_str());
    m_layout.clear();
    std::erase_if(m_layouts, [](const std::string &name) { return !compilesLayout(name); });
    const bool addedDefault = std::find(m_layouts.begin(), m_layouts.end(), defaultLayout()) == m_layouts.end();
    if (addedDefault)
        m_layouts.push_back(defaultLayout());
    if (addedDefault) {
        save("layouts", std::optional(m_layouts));
        notify(layoutsChanged, "layoutsChanged");
    }
    notify(layoutChanged, "layoutChanged");
}

std::string KeyboardSettings::layout() const
{
    return m_layout.empty() ? defaultLayout() : m_layout;
}

std::string KeyboardSettings::shortcutConventionName() const
{
    return m_shortcutConvention == ShortcutConvention::Command ? commandConvention : pcConvention;
}

template<typename T>
void KeyboardSettings::save(const std::string &key, const std::optional<T> &value)
{
    if (value)
        m_settings.setValue(group + key, *value);
    else
        m_settings.remove(group + key);
    if (!m_settings.sync())
        CF_WARNING(cfInput) << "Cannot persist keyboard settings to" << m_settings.path();
}

void KeyboardSettings::setRepeatEnabled(bool enabled)
{
    if (m_repeatEnabled == enabled)
        return;
    m_repeatEnabled = enabled;
    save("repeatEnabled", std::optional(enabled));
    notify(repeatEnabledChanged, "repeatEnabledChanged");
}

void KeyboardSettings::setRepeatDelay(int milliseconds)
{
    milliseconds = std::clamp(milliseconds, kMinRepeatDelayMs, kMaxRepeatDelayMs);
    if (m_repeatDelay == milliseconds)
        return;
    m_repeatDelay = milliseconds;
    save("repeatDelay", std::optional(milliseconds));
    notify(repeatDelayChanged, "repeatDelayChanged");
}

void KeyboardSettings::setRepeatInterval(int milliseconds)
{
    milliseconds = std::clamp(milliseconds, kMinRepeatIntervalMs, kMaxRepeatIntervalMs);
    if (m_repeatInterval == milliseconds)
        return;
    m_repeatInterval = milliseconds;
    save("repeatInterval", std::optional(milliseconds));
    notify(repeatIntervalChanged, "repeatIntervalChanged");
}

bool KeyboardSettings::setLayout(const std::string &name)
{
    if (name == m_layout)
        return true;
    if (!name.empty() && !compilesLayout(name))
        return false;
    if (!m_applier || !m_applier(name))
        return false;
    m_layout = name;
    save("layout", name.empty() ? std::nullopt : std::optional(name));
    const std::string active = name.empty() ? defaultLayout() : name;
    if (std::find(m_layouts.begin(), m_layouts.end(), active) == m_layouts.end()) {
        m_layouts.push_back(active);
        save("layouts", std::optional(m_layouts));
        notify(layoutsChanged, "layoutsChanged");
    }
    notify(layoutChanged, "layoutChanged");
    return true;
}

bool KeyboardSettings::setLayouts(const std::vector<std::string> &layouts)
{
    std::vector<std::string> unique;
    for (const std::string &name : layouts) {
        if (!compilesLayout(name))
            return false;
        if (std::find(unique.begin(), unique.end(), name) == unique.end())
            unique.push_back(name);
    }
    if (unique.empty())
        return false;
    if (unique == m_layouts)
        return true;

    const std::string current = layout();
    const bool currentEnabled = std::find(unique.begin(), unique.end(), current) != unique.end();
    if (!currentEnabled) {
        const std::string &next = unique.front();
        if (!m_applier || !m_applier(next))
            return false;
        m_layout = next;
        save("layout", std::optional(next));
        notify(layoutChanged, "layoutChanged");
    }
    m_layouts = std::move(unique);
    save("layouts", std::optional(m_layouts));
    notify(layoutsChanged, "layoutsChanged");
    return true;
}

bool KeyboardSettings::selectNextLayout()
{
    if (m_layouts.size() < 2)
        return false;
    const auto current = std::find(m_layouts.begin(), m_layouts.end(), layout());
    const size_t index = current == m_layouts.end()
            ? 0
            : (size_t(current - m_layouts.begin()) + 1) % m_layouts.size();
    return setLayout(m_layouts[index]);
}

bool KeyboardSettings::setShortcutConvention(const std::string &name)
{
    ShortcutConvention convention;
    if (name == pcConvention)
        convention = ShortcutConvention::Pc;
    else if (name == commandConvention)
        convention = ShortcutConvention::Command;
    else
        return false;
    if (convention == m_shortcutConvention)
        return true;
    m_shortcutConvention = convention;
    save("shortcutConvention",
         convention == ShortcutConvention::Command ? std::nullopt : std::optional(name));
    notify(shortcutConventionChanged, "shortcutConventionChanged");
    return true;
}

} // namespace cutefish::input
