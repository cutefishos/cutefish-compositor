// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/drm_custom_mode.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace cutefish::backend {
namespace {

// CVT reduced blanking: the sync pulse is 32 pixels wide, centred in the
// horizontal blanking, and the vertical front porch is three lines.
constexpr int kHorizontalSync = 32;
constexpr int kVerticalFrontPorch = 3;

bool sameTiming(const drmModeModeInfo &left, const drmModeModeInfo &right)
{
    return left.hdisplay == right.hdisplay && left.vdisplay == right.vdisplay
            && left.clock == right.clock && left.htotal == right.htotal
            && left.vtotal == right.vtotal && left.flags == right.flags;
}

} // namespace

std::optional<drmModeModeInfo> drmModeFromDisplayMode(const display::DisplayMode &mode)
{
    if (!display::isWellFormedCustomMode(mode))
        return std::nullopt;
    const int width = mode.pixelSize.width();
    const int height = mode.pixelSize.height();
    const int horizontalBlank = mode.horizontalTotal - width;

    drmModeModeInfo result = {};
    result.clock = mode.pixelClockKHz;
    result.hdisplay = uint16_t(width);
    result.hsync_end = uint16_t(width + horizontalBlank / 2);
    result.hsync_start = uint16_t(result.hsync_end - kHorizontalSync);
    result.htotal = uint16_t(mode.horizontalTotal);
    result.vdisplay = uint16_t(height);
    result.vsync_start = uint16_t(height + kVerticalFrontPorch);
    result.vsync_end = uint16_t(result.vsync_start + display::cvtVsyncWidth(width, height));
    result.vtotal = uint16_t(mode.verticalTotal);
    result.vrefresh = int(std::llround(display::derivedRefreshMilliHz(mode) / 1000.0));
    result.flags = mode.flags;
#ifdef DRM_MODE_TYPE_USERDEF
    result.type = DRM_MODE_TYPE_USERDEF;
#else
    result.type = 1 << 5;
#endif
    std::snprintf(result.name, sizeof(result.name), "%dx%d", width, height);
    if (result.hsync_start <= result.hdisplay || result.hsync_end >= result.htotal
        || result.vsync_start <= result.vdisplay || result.vsync_end >= result.vtotal)
        return std::nullopt;
    return result;
}

std::optional<drmModeModeInfo>
makeCustomDrmMode(int width, int height, int refreshMilliHz)
{
    const auto generated = display::makeCustomDisplayMode(width, height, refreshMilliHz);
    if (!generated)
        return std::nullopt;
    return drmModeFromDisplayMode(*generated);
}

void appendCustomModes(std::vector<drmModeModeInfo> &modes,
                       const std::vector<display::CustomModeSpec> &specs)
{
    for (const display::CustomModeSpec &spec : specs) {
        const auto generated = makeCustomDrmMode(spec.width, spec.height, spec.refreshMilliHz);
        if (!generated)
            continue;
        const bool present = std::any_of(modes.begin(), modes.end(),
                                         [&](const drmModeModeInfo &mode) {
                                             return sameTiming(mode, *generated);
                                         });
        if (!present)
            modes.push_back(*generated);
    }
}

} // namespace cutefish::backend
