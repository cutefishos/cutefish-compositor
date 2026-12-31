// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "input/keyboard_settings.h"
#include "core/logging.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <string_view>

#include <xkbcommon/xkbregistry.h>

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

// xkbcommon accepts unknown models by matching wildcard rules. Check the
// registry before storing a model the user would not be able to select.
static bool knownModel(const std::string &model)
{
    if (model.empty())
        return true;
    std::unique_ptr<rxkb_context, decltype(&rxkb_context_unref)> context(
            rxkb_context_new(RXKB_CONTEXT_NO_FLAGS), rxkb_context_unref);
    if (!context || !rxkb_context_parse(context.get(), "evdev"))
        return false;
    for (auto *item = rxkb_model_first(context.get()); item; item = rxkb_model_next(item)) {
        if (model == rxkb_model_get_name(item))
            return true;
    }
    return false;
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
    m_model = m_settings.stringValue("Keyboard/model");
    if (!knownModel(m_model))
        m_model.clear();
    // Older versions only saved the active layout. Keep that key as the
    // authority for both old clients and the login screen.
    if (!m_layout.empty()) {
        for (const auto &name : m_settings.stringListValue("Keyboard/layouts")) {
            if (isLayoutToken(name) && std::find(m_layouts.begin(), m_layouts.end(), name) == m_layouts.end())
                m_layouts.push_back(name);
        }
    }
    if (std::find(m_layouts.begin(), m_layouts.end(), layout()) == m_layouts.end())
        m_layouts.push_back(layout());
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
    object.addProperty("layouts", [this] { return m_layouts; });
    object.addProperty("model", [this] { return m_model; });
    object.addMethod("setModel", [this](const std::string &name) { return setModel(name); },
                     base::dbus::ArgumentNames{{"name"}, {"result"}});
    object.addMethod("addLayout", [this](const std::string &name) { return addLayout(name); },
                     base::dbus::ArgumentNames{{"name"}, {"result"}});
    object.addMethod("removeLayout", [this](const std::string &name) { return removeLayout(name); },
                     base::dbus::ArgumentNames{{"name"}, {"result"}});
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
                               "repeatIntervalChanged", "layoutChanged", "layoutsChanged", "modelChanged",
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

    const std::string active = m_layout.empty() ? m_systemLayout : m_layout;
    if (active.empty() && m_model.empty())
        return;
    if (m_applier(active, m_model))
        return;

    if (!m_model.empty()) {
        m_model.clear();
        notify(modelChanged, "modelChanged");
        if (m_applier(active, m_model))
            return;
    }
    CF_WARNING(cfInput).printf("Cannot use keyboard layout \"%s\"", active.c_str());
    std::erase(m_layouts, active);
    m_layout.clear();
    for (const auto &name : m_layouts) {
        if (m_applier(name, m_model)) {
            m_layout = name;
            break;
        }
    }
    if (m_layout.empty()) {
        if (active == m_systemLayout || (!m_systemLayout.empty() && !m_applier(m_systemLayout, m_model)))
            m_systemLayout.clear();
        m_layouts = {layout()};
    }
    notify(layoutsChanged, "layoutsChanged");
    notify(layoutChanged, "layoutChanged");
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

bool KeyboardSettings::setModel(const std::string &model)
{
    if (model == m_model)
        return true;
    if (!m_applier || !knownModel(model) || !m_applier(m_layout.empty() ? m_systemLayout : m_layout, model))
        return false;
    m_model = model;
    save("model", model.empty() ? std::nullopt : std::optional(model));
    notify(modelChanged, "modelChanged");
    return true;
}

bool KeyboardSettings::applyLayouts(std::vector<std::string> layouts, std::string active)
{
    const bool changed = active != m_layout;
    const bool listChanged = layouts != m_layouts;
    if (!changed && !listChanged)
        return true;
    if (changed) {
        if (!m_applier)
            return false;
        if (!m_applier(active.empty() ? m_systemLayout : active, m_model)) {
            if (!active.empty() || m_systemLayout.empty() || !m_applier({}, m_model))
                return false;
            m_systemLayout.clear();
            layouts = {defaultLayout()};
        }
    }
    m_layout = std::move(active);
    m_layouts = std::move(layouts);
    // Commit both keys in the same sync, after the new map compiled.
    if (m_layouts.size() > 1)
        m_settings.setValue("Keyboard/layouts", m_layouts);
    else
        m_settings.remove("Keyboard/layouts");
    save("layout", m_layout.empty() ? std::nullopt : std::optional(m_layout));
    if (listChanged)
        notify(layoutsChanged, "layoutsChanged");
    if (changed)
        notify(layoutChanged, "layoutChanged");
    return true;
}

bool KeyboardSettings::setLayout(const std::string &name)
{
    if (name.empty())
        return applyLayouts({m_systemLayout.empty() ? defaultLayout() : m_systemLayout}, {});
    if (!isLayoutToken(name))
        return false;
    if (std::find(m_layouts.begin(), m_layouts.end(), name) != m_layouts.end())
        return applyLayouts(m_layouts, name);
    // Preserve the single-layout setter used by earlier Settings versions.
    return m_layouts.size() == 1 ? applyLayouts({name}, name) : addLayout(name);
}

bool KeyboardSettings::addLayout(const std::string &name)
{
    if (!isLayoutToken(name) || std::find(m_layouts.begin(), m_layouts.end(), name) != m_layouts.end())
        return false;
    auto layouts = m_layouts;
    layouts.push_back(name);
    return applyLayouts(std::move(layouts), name);
}

bool KeyboardSettings::removeLayout(const std::string &name)
{
    auto layouts = m_layouts;
    if (layouts.size() < 2 || !std::erase(layouts, name))
        return false;
    const std::string active = name == layout() ? layouts.front() : m_layout;
    return applyLayouts(std::move(layouts), active);
}

bool KeyboardSettings::nextLayout()
{
    const auto current = std::find(m_layouts.begin(), m_layouts.end(), layout());
    const size_t index = size_t(current - m_layouts.begin());
    // An unavailable variant must not block the rest of the cycle.
    for (size_t step = 1; step < m_layouts.size(); ++step) {
        if (setLayout(m_layouts[(index + step) % m_layouts.size()]))
            return true;
    }
    return false;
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
