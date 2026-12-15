// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "wm/effect_preferences.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>

#include "base/settings.h"
#include "core/preferences.h"

namespace cutefish::wm {

const EffectPreferences &effectPreferences()
{
    static EffectPreferences preferences;
    static std::optional<std::filesystem::file_time_type> loaded;
    const std::string path = preferencesFile("compositor");
    std::error_code error;
    const auto modified = std::filesystem::last_write_time(path, error);
    const std::optional<std::filesystem::file_time_type> current =
            error ? std::nullopt : std::optional(modified);
    if (loaded.has_value() && loaded == current)
        return preferences;
    loaded = current ? current : std::optional(std::filesystem::file_time_type::min());
    const base::Settings settings(path);
    preferences.genieDurationMs =
            double(std::clamp<int64_t>(settings.intValue("Effects/GenieDuration", 490), 50, 5000));
    preferences.genieGridResolution =
            double(std::clamp<int64_t>(settings.intValue("Effects/GenieGridResolution", 30), 4, 200));
    return preferences;
}

} // namespace cutefish::wm
