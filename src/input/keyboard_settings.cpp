// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Keyboard layout list and shortcut persistence adapted from dmitry (niotsai, #114)
// and Wodsfort (#148).
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "input/keyboard_settings.h"
#include "core/logging.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <string_view>

#include "base/file.h"
#include "base/strings.h"
#include "core/preferences.h"
#include "input/dbus_export.h"
#include "input/types.h"

namespace cutefish::input {

static constexpr auto service = "org.cutefish.Keyboard1";
static constexpr auto path = "/org/cutefish/Keyboard1";
static constexpr auto group = "Keyboard/";

static constexpr auto pcConvention = "pc";
static constexpr auto commandConvention = "command";
static constexpr auto defaultLayoutSwitchShortcut = "Super+Space";
static constexpr size_t maxLayouts = 4;

// What xkbcommon compiles for empty rule names.
static std::string defaultLayout()
{
    return "us";
}

static bool isLayoutSwitchShortcut(const std::string &shortcut)
{
    return shortcut == "Super+Space" || shortcut == "Alt+Shift" || shortcut == "Ctrl+Shift";
}

static std::optional<std::vector<std::string>> &testSystemKeyboardFiles()
{
    static std::optional<std::vector<std::string>> files;
    return files;
}

static bool isLayoutToken(std::string_view token)
{
    if (token.empty() || token.size() > 64)
        return false;
    if (!std::isalnum(static_cast<unsigned char>(token.front())))
        return false;
    return std::all_of(token.begin(), token.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '-' || c == '_';
    });
}

static bool validLayouts(const std::vector<std::string> &layouts)
{
    if (layouts.empty() || layouts.size() > maxLayouts)
        return false;
    for (auto it = layouts.begin(); it != layouts.end(); ++it) {
        if (!isLayoutToken(*it) || it->back() == '-' || std::find(layouts.begin(), it, *it) != it)
            return false;
    }
    return true;
}

static std::string unquoteShellValue(std::string_view raw)
{
    raw = base::strings::trimmed(raw);
    if (raw.size() >= 2
        && ((raw.front() == '"' && raw.back() == '"')
            || (raw.front() == '\'' && raw.back() == '\''))) {
        return std::string(raw.substr(1, raw.size() - 2));
    }
    const size_t hash = raw.find('#');
    if (hash != std::string_view::npos)
        raw = base::strings::trimmed(raw.substr(0, hash));
    return std::string(raw);
}

static std::string firstListEntry(std::string_view value)
{
    const size_t comma = value.find(',');
    if (comma != std::string_view::npos)
        value = value.substr(0, comma);
    return std::string(base::strings::trimmed(value));
}

void setSystemKeyboardFilesForTesting(std::optional<std::vector<std::string>> files)
{
    testSystemKeyboardFiles() = std::move(files);
}

std::string readSystemKeyboardLayout()
{
    const std::vector<std::string> defaults {"/etc/default/keyboard", "/etc/vconsole.conf"};
    const auto &overrideFiles = testSystemKeyboardFiles();
    const std::vector<std::string> &files = overrideFiles ? *overrideFiles : defaults;

    for (const std::string &filePath : files) {
        const std::optional<std::string> contents = base::file::read(filePath);
        if (!contents)
            continue;

        std::string xkbLayout;
        std::string xkbVariant;
        size_t pos = 0;
        while (pos < contents->size()) {
            size_t end = contents->find('\n', pos);
            if (end == std::string::npos)
                end = contents->size();
            const std::string_view line =
                    base::strings::trimmed(std::string_view(*contents).substr(pos, end - pos));
            pos = end + 1;
            if (line.empty() || line.front() == '#')
                continue;
            const size_t eq = line.find('=');
            if (eq == std::string_view::npos || eq == 0)
                continue;
            const std::string_view key = base::strings::trimmed(line.substr(0, eq));
            if (key == "XKBLAYOUT")
                xkbLayout = unquoteShellValue(line.substr(eq + 1));
            else if (key == "XKBVARIANT")
                xkbVariant = unquoteShellValue(line.substr(eq + 1));
        }

        const std::string layout = firstListEntry(xkbLayout);
        if (!isLayoutToken(layout))
            continue;

        const std::string variant = firstListEntry(xkbVariant);
        const std::string combined =
                isLayoutToken(variant) ? layout + '-' + variant : layout;
        return combined == defaultLayout() ? std::string() : combined;
    }
    return {};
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
    m_systemLayout = readSystemKeyboardLayout();
    m_layouts = m_settings.stringListValue("Keyboard/layouts");
    if (!validLayouts(m_layouts))
        m_layouts = {layout()};
    else if (m_layout.empty() || std::find(m_layouts.begin(), m_layouts.end(), m_layout) == m_layouts.end())
        m_layout = m_layouts.front();
    m_layoutSwitchShortcut = m_settings.stringValue("Keyboard/layoutSwitchShortcut");
    if (!isLayoutSwitchShortcut(m_layoutSwitchShortcut))
        m_layoutSwitchShortcut = defaultLayoutSwitchShortcut;
    if (m_settings.stringValue("Keyboard/shortcutConvention") == pcConvention)
        m_shortcutConvention = ShortcutConvention::Pc;
    m_numLock = m_settings.boolValue("Keyboard/numLock", false);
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
    object.addProperty("layouts", [this] { return layouts(); });
    object.addProperty("layoutSwitchShortcut", [this] { return layoutSwitchShortcut(); });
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
    object.addMethod("setLayouts", [this](const std::vector<std::string> &ids) { return setLayouts(ids); },
                     base::dbus::ArgumentNames{{"layouts"}, {"result"}});
    object.addMethod("setLayoutSwitchShortcut",
                     [this](const std::string &shortcut) { return setLayoutSwitchShortcut(shortcut); },
                     base::dbus::ArgumentNames{{"shortcut"}, {"result"}});
    object.addMethod("setShortcutConvention",
                     [this](const std::string &name) { return setShortcutConvention(name); },
                     base::dbus::ArgumentNames{{"name"}, {"result"}});
    for (const char *member : {"repeatEnabledChanged", "repeatDelayChanged",
                               "repeatIntervalChanged", "layoutChanged",
                               "layoutsChanged", "layoutSwitchShortcutChanged", "shortcutConventionChanged"})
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
    if (!applier) {
        m_applier = {};
        return;
    }
    setLayoutsApplier([apply = std::move(applier)](const auto &, const std::string &active) {
        return apply(active);
    });
}

void KeyboardSettings::setLayoutsApplier(LayoutsApplier applier)
{
    m_applier = std::move(applier);
    if (!m_applier || (m_layout.empty() && m_systemLayout.empty()))
        return;
    if (m_applier(m_layouts, layout()))
        return;
    const std::string previous = layout();
    if (m_layouts.size() > 1 && m_applier({m_layout}, m_layout)) {
        m_layouts = {m_layout};
    } else {
        const bool inherited = m_layout.empty();
        m_layout.clear();
        if (inherited || (!m_systemLayout.empty() && !m_applier({m_systemLayout}, m_systemLayout)))
            m_systemLayout.clear();
        m_layouts = {layout()};
    }
    saveLayouts();
    if (layout() != previous)
        notify(layoutChanged, "layoutChanged");
    notify(layoutsChanged, "layoutsChanged");
}

std::string KeyboardSettings::layout() const
{
    if (!m_layout.empty())
        return m_layout;
    return m_systemLayout.empty() ? defaultLayout() : m_systemLayout;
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
    if (name.empty())
        return applyLayouts({m_systemLayout.empty() ? defaultLayout() : m_systemLayout}, {});
    if (std::find(m_layouts.begin(), m_layouts.end(), name) != m_layouts.end())
        return applyLayouts(m_layouts, name);
    return applyLayouts({name}, name);
}

bool KeyboardSettings::setLayouts(const std::vector<std::string> &layouts)
{
    if (layouts.empty())
        return false;
    const std::string active = layout();
    return applyLayouts(layouts, std::find(layouts.begin(), layouts.end(), active) != layouts.end()
                                         ? active : layouts.front());
}

bool KeyboardSettings::applyLayouts(std::vector<std::string> layouts, std::string active)
{
    const bool listChanged = layouts != m_layouts;
    const bool activeChanged = active != m_layout;
    if (!listChanged && !activeChanged)
        return true;
    if (!m_applier || !validLayouts(layouts))
        return false;
    if (!m_applier(layouts, active.empty() ? layouts.front() : active)) {
        if (!active.empty() || m_systemLayout.empty() || !m_applier({defaultLayout()}, defaultLayout()))
            return false;
        m_systemLayout.clear();
        layouts = {defaultLayout()};
    }
    m_layouts = std::move(layouts);
    m_layout = std::move(active);
    saveLayouts();
    if (listChanged)
        notify(layoutsChanged, "layoutsChanged");
    if (activeChanged)
        notify(layoutChanged, "layoutChanged");
    return true;
}

void KeyboardSettings::saveLayouts()
{
    if (m_layouts.size() > 1)
        m_settings.setValue("Keyboard/layouts", m_layouts);
    else
        m_settings.remove("Keyboard/layouts");
    save("layout", m_layout.empty() ? std::nullopt : std::optional(m_layout));
}

bool KeyboardSettings::cycleLayout()
{
    if (m_layouts.size() < 2)
        return false;
    auto current = std::find(m_layouts.begin(), m_layouts.end(), m_layout);
    if (current == m_layouts.end() || ++current == m_layouts.end())
        current = m_layouts.begin();
    return setLayout(*current);
}

bool KeyboardSettings::setLayoutSwitchShortcut(const std::string &shortcut)
{
    if (!isLayoutSwitchShortcut(shortcut))
        return false;
    if (m_layoutSwitchShortcut == shortcut)
        return true;
    m_layoutSwitchShortcut = shortcut;
    save("layoutSwitchShortcut", shortcut == defaultLayoutSwitchShortcut ? std::nullopt : std::optional(shortcut));
    notify(layoutSwitchShortcutChanged, "layoutSwitchShortcutChanged");
    return true;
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

void KeyboardSettings::setNumLock(bool enabled)
{
    if (m_numLock == enabled)
        return;
    m_numLock = enabled;
    save("numLock", enabled ? std::optional(true) : std::nullopt);
}

} // namespace cutefish::input
