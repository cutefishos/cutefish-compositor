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
        std::unordered_map<std::string, uint64_t> enums;
        if ((prop->flags & DRM_MODE_PROP_ENUM) && prop->enums) {
            for (int e = 0; e < prop->count_enums; ++e)
                enums.emplace(prop->enums[e].name, prop->enums[e].value);
        }
        map.insert(prop->name, prop->prop_id, props->prop_values[i], std::move(enums));
        drmModeFreeProperty(prop);
    }

    drmModeFreeObjectProperties(props);
    return map;
}

void DrmPropertyMap::insert(const std::string& name, uint32_t id, uint64_t value,
                            std::unordered_map<std::string, uint64_t> enums)
{
    m_properties.insert_or_assign(name, Property{id, value, std::move(enums)});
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

std::optional<uint64_t> DrmPropertyMap::enumValue(const std::string& name,
                                                  const std::string& enumName) const
{
    const auto it = m_properties.find(name);
    if (it == m_properties.end())
        return std::nullopt;
    const auto enumIt = it->second.enums.find(enumName);
    if (enumIt == it->second.enums.end())
        return std::nullopt;
    return enumIt->second;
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
