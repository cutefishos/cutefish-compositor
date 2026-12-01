// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <memory>
#include "schema.h"
#include "base/dbus.h"
#include "base/signal.h"
#include "render/glass.h"

namespace cutefish::crystal {
class Settings {
public:
    static Settings &instance();
    const Value &values() const { return m_values; }
    bool update(const std::string &json);
    bool reset();
    bool eligible(const std::string &id) const;
    float opacity() const;
    int radius() const;
    render::GlassParams glass() const;
    base::Signal<> changed;
private:
    Settings();
    bool commit(Value value);
    float fraction(const char *key) const;
    Value m_values = defaults();
    std::string m_path;
};
// Owned by the shell: unexport before the session's event loop is destroyed.
class Service {
public:
    Service();
    ~Service();
    bool publish();
private:
    base::dbus::Connection *m_bus = nullptr;
    std::unique_ptr<base::dbus::Object> m_object;
    base::Subscription m_changed;
    bool m_named = false;
};
}
