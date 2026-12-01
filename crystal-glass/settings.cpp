// SPDX-License-Identifier: BSD-3-Clause
#include "settings.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <fcntl.h>
#include <unistd.h>
#include <cstdio>

namespace cutefish::crystal {
Settings &Settings::instance() { static Settings settings; return settings; }
Settings::Settings() {
    const char *config = std::getenv("XDG_CONFIG_HOME");
    const char *home = std::getenv("HOME");
    const std::string dir = config && *config ? config : std::string(home ? home : ".") + "/.config";
    m_path = dir + "/cutefish/crystal-glass.json";
    std::ifstream input(m_path);
    if (input) {
        // Bound parsing costs for a corrupt configuration.
        std::string text(1024 * 1024 + 1, '\0');
        input.read(text.data(), text.size()); text.resize(input.gcount());
        auto v = text.size() <= 1024 * 1024 ? Value::parse(text) : std::nullopt;
        // Ignore the retired YouTube switch when loading a .5/.6 profile.
        // Keep every visual value; D-Bus updates still reject unknown keys.
        if (v && v->isObject()) {
            auto restored = Value::object({});
            for (const auto &[key, value] : v->toObject())
                if (key != "chromiumIntegration") restored.insert(key, value);
            *v = std::move(restored);
        }
        if (v && valid(*v)) m_values = merged(defaults(), *v);
        else std::fprintf(stderr, "Crystal Glass: invalid configuration; using defaults\n");
    }
}
bool Settings::commit(Value value) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(m_path).parent_path(), ec);
    if (ec) return false;
    // Atomic replacement: no partial file, private mode, unique temporary name.
    std::string tmp = m_path + ".XXXXXX";
    int fd = mkstemp(tmp.data());
    if (fd < 0) return false;
    const std::string data = value.serialize(false) + "\n";
    size_t offset = 0;
    while (offset < data.size()) {
        auto n = write(fd, data.data() + offset, data.size() - offset);
        if (n <= 0) { close(fd); unlink(tmp.c_str()); return false; }
        offset += size_t(n);
    }
    const bool synced = fsync(fd) == 0;
    const bool closed = close(fd) == 0;
    if (!synced || !closed || rename(tmp.c_str(), m_path.c_str()) != 0) {
        unlink(tmp.c_str()); return false;
    }
    m_values = std::move(value);
    changed();
    return true;
}
bool Settings::update(const std::string &json) {
    if (json.size() > 1024 * 1024) return false;
    auto v = Value::parse(json);
    return v && valid(*v) && commit(merged(m_values, *v));
}
bool Settings::reset() { return commit(defaults()); }
bool Settings::eligible(const std::string &id) const {
    if (!m_values["enabled"].toBool()) return false;
    for (const auto &item : m_values["excludedApplications"].toArray())
        if (item.toString() == id) return false;
    return true;
}
float Settings::fraction(const char *key) const { return float(m_values[key].toDouble() / 100.0); }
float Settings::opacity() const { return 1.0f - fraction("transparency"); }
int Settings::radius() const { return int(std::lround(fraction("rounding") * 40)); }
render::GlassParams Settings::glass() const {
    render::GlassParams g;
    g.enabled = m_values["material"].toBool();
    g.blurSigma = fraction("blur") * 12;
    g.plainSigma = fraction("blur") * 40;
    g.bevel = fraction("bevel") * 40;
    g.depth = fraction("depth") * 32;
    g.ior = 1 + fraction("refraction") * 1.5f;
    g.displacement = fraction("refraction") * 60;
    g.chroma = fraction("chroma");
    g.specularIntensity = fraction("reflections");
    g.sheen = fraction("edgeLight");
    g.ambientOcclusion = fraction("innerShadow");
    g.saturation = fraction("saturation");
    g.tintAlpha = fraction("tint");
    g.ignoresOpaqueBackdrop = true;
    return g;
}
Service::Service() = default;
Service::~Service() { if (m_named) m_bus->releaseName(serviceName); }
bool Service::publish() {
    m_bus = base::dbus::Connection::session();
    if (!m_bus) return false;
    m_object = std::make_unique<base::dbus::Object>(m_bus, objectPath, serviceName);
    auto &s = Settings::instance();
    m_object->addMethod("GetSettings", [&s] { return s.values().serialize(); });
    m_object->addMethod("UpdateSettings", [&s](const std::string &json) { return s.update(json); });
    m_object->addMethod("Reset", [&s] { return s.reset(); });
    m_object->addSignal("SettingsChanged", "");
    if (!m_object->publish()) return false;
    m_named = m_bus->requestName(serviceName);
    if (!m_named) return false;
    m_changed = s.changed.connect([this] { m_object->emitSignal("SettingsChanged"); });
    return true;
}
}
