// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_BACKEND_DRM_DRM_CUSTOM_MODE_H_
#define CUTEFISH_BACKEND_DRM_DRM_CUSTOM_MODE_H_

#include <xf86drmMode.h>

#include <optional>
#include <vector>

#include "display/custom_mode.h"

namespace cutefish::backend {

// The sync pulses a DisplayMode does not store, rebuilt from its totals:
// horizontal sync centred in the blanking at the CVT reduced-blanking width
// of 32 pixels, vertical sync after a three-line front porch. Nullopt for a
// mode isWellFormedCustomMode rejects, which is also the gate for letting a
// client-requested mode that no connector advertised reach KMS at all.
std::optional<drmModeModeInfo> drmModeFromDisplayMode(const display::DisplayMode &mode);

std::optional<drmModeModeInfo> makeCustomDrmMode(int width, int height,
                                                 int refreshMilliHz = 60000);

// Appends a generated mode for every spec whose timing (size, clock and
// totals) is not already listed, as distinctModes compares them.
void appendCustomModes(std::vector<drmModeModeInfo> &modes,
                       const std::vector<display::CustomModeSpec> &specs);

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_DRM_CUSTOM_MODE_H_
