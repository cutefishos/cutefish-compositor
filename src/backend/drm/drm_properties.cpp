// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/drm_properties.h"

#include <xf86drmMode.h>

namespace cutefish::backend {

DrmPropertyMap DrmPropertyMap::fromObject(int fd, uint32_t objectId, uint32_t objectType)
{
    DrmPropertyMap map;

    drmModeObjectProperties* props = drmModeObjectGetProperties(fd, objectId, objectType);
    if (!props)
        return map;

    for (uint32_t i = 0; i < props->count_props; ++i) {
        drmModePropertyRes* prop = drmModeGetProperty(fd, props->props[i]);
        if (!prop)
            continue;
        map.insert(prop->name, prop->prop_id, props->prop_values[i]);
        if (prop->flags & DRM_MODE_PROP_ENUM) {
            for (int j = 0; j < prop->count_enums; ++j)
                map.insertEnum(prop->name, prop->enums[j].name, prop->enums[j].value);
        }
        drmModeFreeProperty(prop);
    }

    drmModeFreeObjectProperties(props);
    return map;
}

void DrmPropertyMap::insert(const std::string& name, uint32_t id, uint64_t value)
{
    if (const auto current = m_properties.find(name);
        current != m_properties.end() && current->second.id != id)
        m_enums.erase(name);
    m_properties.insert_or_assign(name, Property{id, value});
}

void DrmPropertyMap::insertEnum(const std::string &property, const std::string &label, uint64_t value)
{
    m_enums[property].insert_or_assign(label, value);
}

std::optional<uint64_t> DrmPropertyMap::enumValue(const std::string &property,
                                                   const std::string &label) const
{
    const auto map = m_enums.find(property);
    if (map == m_enums.end())
        return std::nullopt;
    const auto value = map->second.find(label);
    return value == map->second.end() ? std::nullopt : std::optional(value->second);
}

std::optional<DrmPropertyMap::Property> DrmPropertyMap::find(const std::string& name) const
{
    const auto it = m_properties.find(name);
    if (it == m_properties.end())
        return std::nullopt;
    return it->second;
}

uint32_t DrmPropertyMap::id(const std::string& name) const
{
    const auto it = m_properties.find(name);
    return it == m_properties.end() ? 0 : it->second.id;
}

uint64_t DrmPropertyMap::value(const std::string& name, uint64_t fallback) const
{
    const auto it = m_properties.find(name);
    return it == m_properties.end() ? fallback : it->second.value;
}

std::vector<std::string> DrmPropertyMap::missing(const std::vector<std::string>& required) const
{
    std::vector<std::string> result;
    for (const std::string& name : required) {
        if (!m_properties.contains(name))
            result.push_back(name);
    }
    return result;
}

} // namespace cutefish::backend
