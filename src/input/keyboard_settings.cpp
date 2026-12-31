// Copyright 2026 Reion Wong <reionwong@gmail.com>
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

// What xkbcommon compiles for empty rule names.
static std::string defaultLayout()
{
    return "us";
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

static std::string unquoteShellValue(std::string_view raw)
{
    raw = base::strings::trimmed(raw);
    const size_t hash = raw.find('#');
    if (hash != std::string_view::npos)
        raw = base::strings::trimmed(raw.substr(0, hash));
    if (raw.size() >= 2
        && ((raw.front() == '"' && raw.back() == '"')
            || (raw.front() == '\'' && raw.back() == '\''))) {
        return std::string(raw.substr(1, raw.size() - 2));
    }
    return std::string(raw);
}

void setSystemKeyboardFilesForTesting(std::optional<std::vector<std::string>> files)
{
    testSystemKeyboardFiles() = std::move(files);
}

static std::string readSystemKeyboard(std::string &options)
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
        std::string xkbOptions;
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
            else if (key == "XKBOPTIONS")
                xkbOptions = unquoteShellValue(line.substr(eq + 1));
        }

        const auto layouts = base::strings::splitViews(xkbLayout, ',');
        const auto variants = base::strings::splitViews(xkbVariant, ',');
        std::string combined;
        for (size_t i = 0; i < layouts.size(); ++i) {
            const auto layout = base::strings::trimmed(layouts[i]);
            if (!isLayoutToken(layout))
                continue;
            if (!combined.empty())
                combined += ',';
            combined += layout;
            if (i < variants.size()) {
                const auto variant = base::strings::trimmed(variants[i]);
                if (isLayoutToken(variant)) {
                    combined += '-';
                    combined += variant;
                }
            }
        }
        if (combined.empty() && (!xkbLayout.empty() || xkbOptions.empty()))
            continue;
        options = xkbOptions;
        return combined == defaultLayout() && options.empty() ? std::string() : combined;
    }
    return {};
}

std::string readSystemKeyboardLayout()
{
    std::string options;
    return readSystemKeyboard(options);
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

static std::string withLayoutSwitch(const std::string &options, const std::string &shortcut)
{
    std::vector<std::string> result;
    for (auto option : base::strings::splitViews(options, ',')) {
        option = base::strings::trimmed(option);
        if (!option.empty() && !option.starts_with("grp:"))
            result.emplace_back(option);
    }
    if (!shortcut.empty())
        result.push_back(shortcut);
    return base::strings::join(result, ",");
}

std::string KeyboardSettings::layoutSwitch() const
{
    std::vector<std::string_view> groups;
    for (auto option : base::strings::splitViews(m_xkbOptions, ',')) {
        option = base::strings::trimmed(option);
        if (option.starts_with("grp:"))
            groups.push_back(option);
    }
    return base::strings::join(groups, ",");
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
    m_systemLayout = readSystemKeyboard(m_systemOptions);
    m_xkbOptions = m_systemOptions;
    m_layout = m_settings.stringValue("Keyboard/layouts");
    if (!m_layout.empty())
        m_xkbOptions = withLayoutSwitch(m_systemOptions, m_settings.stringValue("Keyboard/layoutSwitch"));
    // A legacy single-layout preference must not hide the system groups.
    else if (m_systemLayout.find(',') == std::string::npos)
        m_layout = m_settings.stringValue("Keyboard/layout");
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
    object.addProperty("layoutSwitch", [this] { return layoutSwitch(); });
    object.addMethod("setLayouts", [this](const std::string &layouts, const std::string &shortcut) {
        return setLayouts(layouts, shortcut);
    }, base::dbus::ArgumentNames{{"layouts", "shortcut"}, {"result"}});
    object.addProperty("layout", [this] { return layout(); });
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
    object.addMethod("setShortcutConvention",
                     [this](const std::string &name) { return setShortcutConvention(name); },
                     base::dbus::ArgumentNames{{"name"}, {"result"}});
    for (const char *member : {"repeatEnabledChanged", "repeatDelayChanged",
                               "repeatIntervalChanged", "layoutChanged",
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
    if (!m_applier)
        return;
    if (!m_layout.empty()) {
        if (m_applier(m_layout))
            return;
        CF_WARNING(cfInput).printf("Cannot use the saved keyboard layout \"%s\"", m_layout.c_str());
        m_layout.clear();
        m_xkbOptions = m_systemOptions;
        if ((!m_systemLayout.empty() || !m_xkbOptions.empty()) && !m_applier(m_systemLayout)) {
            CF_WARNING(cfInput).printf("Cannot use the system keyboard layout \"%s\"",
                                       m_systemLayout.c_str());
            m_systemLayout.clear();
        }
        notify(layoutChanged, "layoutChanged");
        return;
    }
    if ((!m_systemLayout.empty() || !m_xkbOptions.empty()) && !m_applier(m_systemLayout)) {
        CF_WARNING(cfInput).printf("Cannot use the system keyboard layout \"%s\"",
                                   m_systemLayout.c_str());
        m_systemLayout.clear();
        notify(layoutChanged, "layoutChanged");
    }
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

bool KeyboardSettings::setLayouts(const std::string &layouts, const std::string &shortcut)
{
    // The Wayland V1 keymap format supports four XKB groups.
    const auto ids = base::strings::splitViews(layouts, ',');
    if (!m_applier || layouts.empty() || ids.size() > 4)
        return false;
    for (auto it = ids.begin(); it != ids.end(); ++it) {
        if (!isLayoutToken(*it) || std::find(ids.begin(), it, *it) != it)
            return false;
    }
    // Preserve unlisted system shortcuts when only the layout list changes.
    static constexpr std::string_view choices[] = {
        "", "grp:lctrl_lshift_toggle", "grp:rctrl_rshift_toggle", "grp:ctrl_shift_toggle",
        "grp:lalt_lshift_toggle", "grp:alt_shift_toggle", "grp:win_space_toggle",
        "grp:ctrl_space_toggle", "grp:caps_toggle"
    };
    if (shortcut != layoutSwitch() && std::find(std::begin(choices), std::end(choices), shortcut) == std::end(choices))
        return false;

    const auto previous = m_xkbOptions;
    m_xkbOptions = withLayoutSwitch(m_systemOptions, shortcut);
    if (!m_applier(layouts)) {
        m_xkbOptions = previous;
        return false;
    }
    m_layout = layouts;
    m_settings.setValue("Keyboard/layouts", layouts);
    m_settings.setValue("Keyboard/layoutSwitch", shortcut);
    m_settings.remove("Keyboard/layout");
    if (!m_settings.sync())
        CF_WARNING(cfInput) << "Cannot persist keyboard settings to" << m_settings.path();
    notify(layoutChanged, "layoutChanged");
    return true;
}

bool KeyboardSettings::setLayout(const std::string &name)
{
    if (name == m_layout)
        return true;
    if (!m_applier)
        return false;
    if (!name.empty() && m_settings.contains("Keyboard/layouts"))
        return setLayouts(name, layoutSwitch());
    if (name.empty()) {
        m_xkbOptions = m_systemOptions;
        if (!m_systemLayout.empty()) {
            if (!m_applier(m_systemLayout)) {
                CF_WARNING(cfInput).printf("Cannot use the system keyboard layout \"%s\"",
                                           m_systemLayout.c_str());
                m_systemLayout.clear();
                if (!m_applier(std::string()))
                    return false;
            }
        } else if (!m_applier(std::string())) {
            return false;
        }
    } else if (!m_applier(name)) {
        return false;
    }
    m_layout = name;
    m_settings.remove("Keyboard/layouts");
    m_settings.remove("Keyboard/layoutSwitch");
    save("layout", name.empty() ? std::nullopt : std::optional(name));
    notify(layoutChanged, "layoutChanged");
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
