// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "accelerators/custom_shortcuts.h"

#include <algorithm>
#include <cstdlib>

#include "base/json.h"
#include "core/logging.h"
#include "core/preferences.h"

namespace cutefish::accelerators {

namespace {

constexpr auto kListKey = "CustomShortcuts/list";
constexpr auto kIdPrefix = "custom-";

int idNumber(const std::string &id)
{
    if (!CustomShortcuts::isCustomId(id))
        return 0;
    return std::atoi(id.c_str() + std::char_traits<char>::length(kIdPrefix));
}

} // namespace

CustomShortcuts::CustomShortcuts(const std::string &settingsFile)
    : m_settings(settingsFile.empty() ? preferencesFile("compositor") : settingsFile)
{
    load();
}

CustomShortcuts::~CustomShortcuts() = default;

bool CustomShortcuts::isCustomId(const std::string &id)
{
    return id.starts_with(kIdPrefix) && id.size() > std::char_traits<char>::length(kIdPrefix);
}

const CustomShortcut *CustomShortcuts::shortcut(const std::string &id) const
{
    for (const CustomShortcut &candidate : m_shortcuts) {
        if (candidate.id == id)
            return &candidate;
    }
    return nullptr;
}

CustomShortcut *CustomShortcuts::mutableShortcut(const std::string &id)
{
    return const_cast<CustomShortcut *>(shortcut(id));
}

const CustomShortcut *CustomShortcuts::find(const Accelerator &accelerator) const
{
    const std::string *id = m_lookup.find(accelerator);
    return id ? shortcut(*id) : nullptr;
}

std::vector<Accelerator> CustomShortcuts::allAccelerators() const
{
    std::vector<Accelerator> accelerators;
    for (const CustomShortcut &candidate : m_shortcuts) {
        if (candidate.accelerator)
            accelerators.push_back(*candidate.accelerator);
    }
    return accelerators;
}

std::string CustomShortcuts::add(const std::string &name, const std::string &command)
{
    CustomShortcut created;
    created.id = kIdPrefix + std::to_string(m_nextId++);
    created.name = name;
    created.command = command;
    m_shortcuts.push_back(created);
    save();
    changed();
    return created.id;
}

bool CustomShortcuts::update(const std::string &id, const std::string &name,
                             const std::string &command)
{
    CustomShortcut *found = mutableShortcut(id);
    if (!found)
        return false;
    if (found->name == name && found->command == command)
        return true;
    found->name = name;
    found->command = command;
    save();
    changed();
    return true;
}

bool CustomShortcuts::setAccelerator(const std::string &id,
                                     const std::optional<Accelerator> &accelerator)
{
    CustomShortcut *found = mutableShortcut(id);
    if (!found)
        return false;
    std::optional<Accelerator> stored;
    if (accelerator) {
        stored = m_lookup.remapForLookup(*accelerator);
        const std::string *holder = m_lookup.find(*stored);
        if (holder && *holder != id)
            return false;
    }
    found->accelerator = stored;
    rebuildLookup();
    save();
    changed();
    return true;
}

bool CustomShortcuts::remove(const std::string &id)
{
    const auto it = std::find_if(m_shortcuts.begin(), m_shortcuts.end(),
                                 [&id](const CustomShortcut &candidate) {
                                     return candidate.id == id;
                                 });
    if (it == m_shortcuts.end())
        return false;
    m_shortcuts.erase(it);
    rebuildLookup();
    save();
    changed();
    return true;
}

void CustomShortcuts::load()
{
    m_shortcuts.clear();
    m_settings.sync();
    const auto document = base::json::Value::parse(m_settings.stringValue(kListKey));
    if (document && document->isArray()) {
        for (const base::json::Value &entry : document->toArray()) {
            CustomShortcut loaded;
            loaded.id = entry["id"].toString();
            loaded.name = entry["name"].toString();
            loaded.command = entry["command"].toString();
            if (!isCustomId(loaded.id) || shortcut(loaded.id)) {
                CF_WARNING(cfInput) << "Dropping a custom shortcut with a bad id" << loaded.id;
                continue;
            }
            if (entry["key"].isString()) {
                const uint32_t keysym = keysymFromName(entry["key"].toString());
                if (keysym != 0)
                    loaded.accelerator = Accelerator(keysym, uint32_t(entry["modifiers"].toInt()));
            }
            m_nextId = std::max(m_nextId, idNumber(loaded.id) + 1);
            m_shortcuts.push_back(std::move(loaded));
        }
    }
    rebuildLookup();
}

// The members in sorted order, as the compositor's other JSON values have them.
void CustomShortcuts::save()
{
    base::json::Value::Array list;
    for (const CustomShortcut &entry : m_shortcuts) {
        base::json::Value object = base::json::Value::object();
        object.insert("command", entry.command);
        object.insert("id", entry.id);
        if (entry.accelerator) {
            object.insert("key", keysymName(entry.accelerator->keysym()));
            object.insert("modifiers", int64_t(entry.accelerator->modifiers()));
        }
        object.insert("name", entry.name);
        list.push_back(std::move(object));
    }
    if (list.empty())
        m_settings.remove(kListKey);
    else
        m_settings.setValue(kListKey, base::json::Value(std::move(list)).serialize());
    if (!m_settings.sync())
        CF_WARNING(cfInput) << "Cannot persist custom shortcuts to" << m_settings.path();
}

void CustomShortcuts::rebuildLookup()
{
    m_lookup.clear();
    for (CustomShortcut &entry : m_shortcuts) {
        if (!entry.accelerator)
            continue;
        // A key two entries in the file share stays with the first.
        if (!m_lookup.insertNew(*entry.accelerator, entry.id))
            entry.accelerator.reset();
    }
}

} // namespace cutefish::accelerators
