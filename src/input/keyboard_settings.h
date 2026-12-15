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
// (first entry when comma-separated); empty when unconfigured or "us".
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

    // "layout" or "layout-variant", e.g. "de-neo"; the system layout or xkb
    // default when the user never picked one.
    std::string layout() const;
    // The user's explicit override, or empty when inheriting the default.
    const std::string &savedLayout() const { return m_layout; }

    ShortcutConvention shortcutConvention() const { return m_shortcutConvention; }

    // "pc" or "command".
    std::string shortcutConventionName() const;
    CommandKey commandKey() const { return m_commandKey; }
    // "auto", "alt", "meta" or "ctrl"; see CommandKey.
    std::string commandKeyName() const;

    void setRepeatEnabled(bool enabled);
    void setRepeatDelay(int milliseconds);
    void setRepeatInterval(int milliseconds);
    // An empty name goes back to the default.
    bool setLayout(const std::string &name);
    // False for a name that is not a convention.
    bool setShortcutConvention(const std::string &name);
    // False for a name that is not a key.
    bool setCommandKey(const std::string &name);

    base::Signal<> repeatEnabledChanged;
    base::Signal<> repeatDelayChanged;
    base::Signal<> repeatIntervalChanged;
    base::Signal<> layoutChanged;
    base::Signal<> shortcutConventionChanged;
    base::Signal<> commandKeyChanged;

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
    ShortcutConvention m_shortcutConvention = ShortcutConvention::Command;
    CommandKey m_commandKey = CommandKey::Auto;
    std::unique_ptr<DBusExport> m_object;
};

} // namespace cutefish::input
