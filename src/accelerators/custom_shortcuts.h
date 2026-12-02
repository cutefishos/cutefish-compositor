// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "accelerators/accelerator.h"
#include "accelerators/accelerator_map.h"
#include "base/settings.h"
#include "base/signal.h"

namespace cutefish::accelerators {

// A shortcut the user made: a name, a shell command line, and the key that runs it.
struct CustomShortcut {
    // "custom-<n>", never reused while the shortcut exists.
    std::string id;
    std::string name;
    std::string command;
    std::optional<Accelerator> accelerator;
};

// The user's own shortcuts, beside the actions the compositor performs. Saved in
// the compositor's settings file as one ordered list.
class CustomShortcuts
{
public:
    // `settingsFile` overrides the compositor's settings file.
    explicit CustomShortcuts(const std::string &settingsFile = {});
    ~CustomShortcuts();

    const std::vector<CustomShortcut> &shortcuts() const { return m_shortcuts; }

    const CustomShortcut *shortcut(const std::string &id) const;
    const CustomShortcut *find(const Accelerator &accelerator) const;
    std::vector<Accelerator> allAccelerators() const;

    static bool isCustomId(const std::string &id);

    // Returns the new shortcut's id.
    std::string add(const std::string &name, const std::string &command);
    bool update(const std::string &id, const std::string &name, const std::string &command);
    // No accelerator leaves the shortcut without a key. False for an unknown id,
    // or a key another shortcut here has.
    bool setAccelerator(const std::string &id, const std::optional<Accelerator> &accelerator);
    bool remove(const std::string &id);

    void setUsePositionalLookup(bool use) { m_lookup.setUsePositionalLookup(use); }

    base::Signal<> changed;

private:
    CustomShortcut *mutableShortcut(const std::string &id);
    void load();
    void save();
    void rebuildLookup();

    base::Settings m_settings;
    std::vector<CustomShortcut> m_shortcuts;
    AcceleratorMap<std::string> m_lookup;
    int m_nextId = 1;
};

} // namespace cutefish::accelerators
