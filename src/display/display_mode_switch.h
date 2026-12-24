// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "display/display_types.h"

namespace cutefish::display {

// Quick multi-display layouts matching Windows (Win+P) and macOS display switching.
enum class ExternalDisplayMode : uint32_t {
    InternalOnly = 0,
    Mirror = 1,
    Extend = 2,
    ExternalOnly = 3,
};

const char *externalDisplayModeName(ExternalDisplayMode mode);
std::optional<ExternalDisplayMode> externalDisplayModeFromName(std::string_view name);
ExternalDisplayMode nextExternalDisplayMode(ExternalDisplayMode current);

// True when both an internal panel and at least one external display are attached.
bool hasInternalAndExternalDisplays(const HardwareSnapshot &hardware);

// Returns the active quick mode, or std::nullopt if the topology has no
// internal+external pair or uses a custom arrangement (e.g. partial mirror).
std::optional<ExternalDisplayMode>
currentExternalDisplayMode(const HardwareSnapshot &hardware, const AppliedConfiguration &applied);

// Builds and validates a DisplayConfiguration for `mode` preserving existing
// resolutions, refresh rates, scales, rotations, and (when possible) placements.
std::optional<DisplayConfiguration>
buildExternalDisplayConfiguration(const HardwareSnapshot &hardware,
                                  const AppliedConfiguration &applied,
                                  ExternalDisplayMode mode);

} // namespace cutefish::display
