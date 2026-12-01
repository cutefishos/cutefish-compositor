// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <array>
#include <cmath>
#include <string>
#include "base/json.h"

namespace cutefish::crystal {
using base::json::Value;
struct Parameter { const char *key; const char *label; int initial; };
inline constexpr std::array<Parameter, 12> parameters {{
    {"transparency", "Transparencia", 25}, {"blur", "Blur", 25},
    {"rounding", "Esquinas redondeadas", 45}, {"bevel", "Anchura del bisel", 55},
    {"depth", "Profundidad", 50}, {"refraction", "Refracción", 40},
    {"chroma", "Aberración cromática", 5}, {"reflections", "Reflejos", 15},
    {"edgeLight", "Iluminación de bordes", 75}, {"innerShadow", "Sombreado interior", 10},
    {"saturation", "Saturación", 100}, {"tint", "Tinte", 5}
}};
inline Value defaults() {
    auto v = Value::object({{"enabled", true}, {"material", true}, {"backgroundOnly", true},
                            {"excludedApplications", Value(Value::Array{})}});
    for (const auto &p : parameters) v.insert(p.key, p.initial);
    return v;
}
// Validate the complete candidate before accepting any part of an update.
inline bool valid(const Value &v) {
    if (!v.isObject()) return false;
    for (const auto &[key, value] : v.toObject()) {
        if (key == "enabled" || key == "material" || key == "backgroundOnly") { if (!value.isBool()) return false; }
        else if (key == "excludedApplications") {
            if (!value.isArray() || value.size() > 512) return false;
            for (const auto &id : value.toArray())
                if (!id.isString() || id.toString().empty() || id.toString().size() > 255) return false;
        } else {
            bool found = false;
            for (const auto &p : parameters) if (key == p.key) found = true;
            if (!found || !value.isNumber() || !std::isfinite(value.toDouble())
                || value.toDouble() < 0 || value.toDouble() > 100) return false;
        }
    }
    return true;
}
inline Value merged(Value v, const Value &update) {
    for (const auto &[key, value] : update.toObject()) v.insert(key, value);
    return v;
}
inline Value profile(const std::string &name) {
    auto v = defaults();
    if (name == "Soft") {
        v.insert("transparency", 15); v.insert("blur", 60); v.insert("refraction", 15);
        v.insert("chroma", 0); v.insert("edgeLight", 30);
    } else if (name == "Prism") {
        v.insert("transparency", 40); v.insert("blur", 15); v.insert("refraction", 70);
        v.insert("chroma", 20); v.insert("reflections", 40);
    }
    return v;
}
inline constexpr auto serviceName = "org.cutefish.CrystalGlass";
inline constexpr auto objectPath = "/org/cutefish/CrystalGlass";
}
