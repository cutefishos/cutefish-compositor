// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/settings.h"
#include "base/signal.h"
#include "input/types.h"

namespace cutefish::input {

class DBusExport;

// Parses XKBLAYOUT / XKBVARIANT from /etc/default/keyboard or /etc/vconsole.conf
// as comma-separated layout[-variant] entries, empty for a plain US default.
std::string readSystemKeyboardLayout();
// std::nullopt restores /etc/default/keyboard and /etc/vconsole.conf;
// an empty vector disables reading system files.
void setSystemKeyboardFilesForTesting(std::optional<std::vector<std::string>> files);

class KeyboardSettings
{
public:
    static constexpr int kMinRepeatDelayMs = 150;
    static constexpr int kMaxRepeatDelayMs = 2000;
    static constexpr int kMinRepeatIntervalMs = 20;
    static constexpr int kMaxRepeatIntervalMs = 2000;

    // Compiles and installs a layout name; false when it cannot be used.
    using LayoutApplier = std::function<bool(const std::string &)>;

    explicit KeyboardSettings(const std::string &settingsFile = {});
    ~KeyboardSettings();
    bool registerService();

    // Installs the saved layout right away, falling back to the default if it no longer compiles.
    void setLayoutApplier(LayoutApplier applier);

    bool repeatEnabled() const { return m_repeatEnabled; }

    int repeatDelay() const { return m_repeatDelay; }

    int repeatInterval() const { return m_repeatInterval; }

    // Comma-separated layout[-variant] entries, in switching order.
    std::string layout() const;
    const std::string &xkbOptions() const { return m_xkbOptions; }
    // The user's explicit override, or empty when inheriting the default.
    const std::string &savedLayout() const { return m_layout; }

    ShortcutConvention shortcutConvention() const { return m_shortcutConvention; }

    // "pc" or "command".
    std::string shortcutConventionName() const;

    bool numLock() const { return m_numLock; }

    void setRepeatEnabled(bool enabled);
    void setRepeatDelay(int milliseconds);
    void setRepeatInterval(int milliseconds);
    // An empty name goes back to the default.
    bool setLayout(const std::string &name);
    std::string layoutSwitch() const;
    bool setLayouts(const std::string &layouts, const std::string &shortcut);
    // False for a name that is not a convention.
    bool setShortcutConvention(const std::string &name);
    void setNumLock(bool enabled);

    base::Signal<> repeatEnabledChanged;
    base::Signal<> repeatDelayChanged;
    base::Signal<> repeatIntervalChanged;
    base::Signal<> layoutChanged;
    base::Signal<> shortcutConventionChanged;

private:
    // No value removes the key.
    template<typename T>
    void save(const std::string &key, const std::optional<T> &value);
    void notify(const base::Signal<> &signal, const char *member);

    base::Settings m_settings;
    LayoutApplier m_applier;
    bool m_repeatEnabled = true;
    int m_repeatDelay = 0;
    int m_repeatInterval = 0;
    std::string m_layout;
    std::string m_systemLayout;
    std::string m_systemOptions;
    std::string m_xkbOptions;
    ShortcutConvention m_shortcutConvention = ShortcutConvention::Command;
    bool m_numLock = false;
    std::unique_ptr<DBusExport> m_object;
};

} // namespace cutefish::input
