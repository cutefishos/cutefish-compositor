// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/drm_selection.h"

#include <algorithm>
#include <limits>
#include <tuple>
#include <utility>

#include <xf86drm.h>

namespace cutefish::backend {

bool isDesktopOutput(const ConnectorInfo& connector)
{
    return connector.connection == DRM_MODE_CONNECTED && connector.modeCount > 0
        && !connector.nonDesktop;
}

std::optional<int> selectConnector(const std::vector<ConnectorInfo>& connectors)
{
    for (size_t i = 0; i < connectors.size(); ++i) {
        if (isDesktopOutput(connectors[i]))
            return int(i);
    }
    return std::nullopt;
}

std::vector<std::string> orderDisplayDevices(const std::vector<DrmDeviceCandidate>& candidates)
{
    static const std::vector<std::string> preferred = {"i915", "amdgpu", "virtio_gpu"};
    const auto rank = [](const DrmDeviceCandidate& candidate) {
        const auto index =
            std::find(preferred.begin(), preferred.end(), candidate.driver) - preferred.begin();
        return std::pair(candidate.bootVga ? 0 : 1, index);
    };
    std::vector<DrmDeviceCandidate> ordered = candidates;
    std::stable_sort(ordered.begin(), ordered.end(),
                     [&](const DrmDeviceCandidate& a, const DrmDeviceCandidate& b) {
                         return rank(a) < rank(b);
                     });
    std::vector<std::string> paths;
    for (const DrmDeviceCandidate& candidate : ordered)
        paths.push_back(candidate.path);
    return paths;
}

std::optional<drmModeModeInfo> selectMode(const drmModeModeInfo* modes, int count)
{
    if (!modes || count <= 0)
        return std::nullopt;

    const auto interlaced = [](const drmModeModeInfo& mode) {
        return (mode.flags & DRM_MODE_FLAG_INTERLACE) != 0;
    };
    const drmModeModeInfo* best = nullptr;
    for (int i = 0; i < count; ++i) {
        const drmModeModeInfo& mode = modes[i];
        if (mode.type & DRM_MODE_TYPE_PREFERRED)
            return mode;

        if (!best) {
            best = &mode;
            continue;
        }
        // Interlaced scanout flickers on text and is only a last resort.
        if (interlaced(mode) != interlaced(*best)) {
            if (!interlaced(mode))
                best = &mode;
            continue;
        }

        const long bestArea = static_cast<long>(best->hdisplay) * best->vdisplay;
        const long area = static_cast<long>(mode.hdisplay) * mode.vdisplay;
        if (area > bestArea || (area == bestArea && refreshRate(mode) > refreshRate(*best)))
            best = &mode;
    }

    return *best;
}

bool sameNativeLookupMode(const drmModeModeInfo &a, const drmModeModeInfo &b)
{
    return std::tie(a.hdisplay, a.vdisplay, a.clock, a.htotal, a.vtotal, a.flags)
            == std::tie(b.hdisplay, b.vdisplay, b.clock, b.htotal, b.vtotal, b.flags);
}

bool sameNativeTiming(const drmModeModeInfo &a, const drmModeModeInfo &b)
{
    return sameNativeLookupMode(a, b)
            && std::tie(a.hsync_start, a.hsync_end, a.hskew, a.vsync_start, a.vsync_end, a.vscan)
            == std::tie(b.hsync_start, b.hsync_end, b.hskew, b.vsync_start, b.vsync_end, b.vscan);
}

std::optional<drmModeModeInfo> startupLowerRefreshMode(
        const std::vector<drmModeModeInfo> &modes, const drmModeModeInfo &original)
{
    // Compare exact rational clock-derived mHz: the rounded public mode rate
    // must not accidentally admit a mode just below the lower bound.
    const auto total = [](const auto &mode) {
        return uint64_t(mode.htotal) * mode.vtotal;
    };
    const auto ordinary = [&](const auto &mode) {
        // vscan zero and one are the kernel's ordinary unmultiplied modes.
        // Special clock/scanning/3D timings cannot use this refresh formula.
        constexpr uint32_t excluded = DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN
                | DRM_MODE_FLAG_DBLCLK | DRM_MODE_FLAG_CLKDIV2 | DRM_MODE_FLAG_3D_MASK;
        return mode.clock > 0 && mode.hdisplay > 0 && mode.vdisplay > 0
                && mode.hdisplay <= mode.hsync_start && mode.hsync_start < mode.hsync_end
                && mode.hsync_end <= mode.htotal && mode.vdisplay <= mode.vsync_start
                && mode.vsync_start < mode.vsync_end && mode.vsync_end <= mode.vtotal
                && mode.vscan <= 1 && !(mode.flags & excluded)
                && uint64_t(mode.clock) * 1000000 <=
                        uint64_t(std::numeric_limits<int>::max()) * total(mode);
    };
    const auto unique = [&](const auto &mode) {
        return std::count_if(modes.begin(), modes.end(), [&](const auto &other) {
            return sameNativeLookupMode(mode, other);
        }) == 1;
    };
    if (!ordinary(original) || !unique(original)
        || !std::any_of(modes.begin(), modes.end(), [&](const auto &mode) {
            return sameNativeTiming(mode, original);
        }) || uint64_t(original.clock) * 1000000 <= 60000ull * total(original))
        return std::nullopt;

    const drmModeModeInfo *best = nullptr;
    // All operands are uint32_t pixel clocks or products of two uint16_t
    // totals; the rational cross products fit in uint64_t.
    for (const auto &mode : modes) {
        if (!ordinary(mode) || !unique(mode)
            || mode.hdisplay != original.hdisplay || mode.vdisplay != original.vdisplay
            || mode.flags != original.flags || mode.hskew != original.hskew
            || uint64_t(mode.clock) * 1000000 < 59900ull * total(mode)
            || uint64_t(mode.clock) * total(original) >= uint64_t(original.clock) * total(mode))
            continue;
        const uint64_t left = best ? uint64_t(mode.clock) * total(*best) : 0;
        const uint64_t right = best ? uint64_t(best->clock) * total(mode) : 0;
        if (!best || left < right || (left == right
                && std::tie(mode.clock, mode.htotal, mode.vtotal, mode.vscan)
                   < std::tie(best->clock, best->htotal, best->vtotal, best->vscan)))
            best = &mode;
    }
    return best ? std::optional(*best) : std::nullopt;
}

std::vector<drmModeModeInfo> distinctModes(const drmModeModeInfo* modes, int count)
{
    std::vector<drmModeModeInfo> result;
    for (int i = 0; modes && i < count; ++i) {
        const drmModeModeInfo& mode = modes[i];
        const auto kept = std::find_if(result.begin(), result.end(),
                                       [&mode](const drmModeModeInfo& other) {
                                           return other.hdisplay == mode.hdisplay
                                               && other.vdisplay == mode.vdisplay
                                               && other.clock == mode.clock
                                               && other.htotal == mode.htotal
                                               && other.vtotal == mode.vtotal
                                               && other.vscan == mode.vscan
                                               && other.flags == mode.flags;
                                       });
        if (kept == result.end())
            result.push_back(mode);
        else if ((mode.type & DRM_MODE_TYPE_PREFERRED) && !(kept->type & DRM_MODE_TYPE_PREFERRED))
            *kept = mode;
    }

    return result;
}

uint32_t selectCrtc(uint32_t possibleCrtcs,
                    const std::vector<uint32_t>& crtcIds,
                    uint32_t usedCrtcMask,
                    uint32_t currentCrtcId)
{
    uint32_t first = 0;
    for (size_t i = 0; i < crtcIds.size(); ++i) {
        const uint32_t bit = 1u << i;
        if (!(possibleCrtcs & bit) || (usedCrtcMask & bit))
            continue;
        if (crtcIds[i] == currentCrtcId && currentCrtcId != 0)
            return currentCrtcId;
        if (!first)
            first = crtcIds[i];
    }
    return first;
}

double refreshRate(const drmModeModeInfo& mode)
{
    if (mode.htotal == 0 || mode.vtotal == 0)
        return 0.0;

    double total = static_cast<double>(mode.htotal) * mode.vtotal;
    if (mode.flags & DRM_MODE_FLAG_INTERLACE)
        total /= 2.0;
    if (mode.flags & DRM_MODE_FLAG_DBLSCAN)
        total *= 2.0;
    if (mode.vscan > 1)
        total *= mode.vscan;

    return mode.clock * 1000.0 / total;
}

std::string connectorName(uint32_t type, uint32_t typeId)
{
    const char* name = drmModeGetConnectorTypeName(type);
    return std::string(name ? name : "Unknown") + '-' + std::to_string(typeId);
}

} // namespace cutefish::backend
