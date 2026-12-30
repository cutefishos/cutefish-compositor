// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_BACKEND_DRM_DRM_SELECTION_H_
#define CUTEFISH_BACKEND_DRM_DRM_SELECTION_H_

#include <xf86drmMode.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace cutefish::backend {

struct ConnectorInfo {
    uint32_t id = 0;
    uint32_t type = 0;
    uint32_t typeId = 0;
    uint32_t connection = 0;
    int modeCount = 0;
    // A head-mounted display, which a VR runtime leases instead.
    bool nonDesktop = false;
};

bool isDesktopOutput(const ConnectorInfo& connector);

std::optional<int> selectConnector(const std::vector<ConnectorInfo>& connectors);

// Preferred mode, else the largest progressive one by pixel area (highest
// refresh breaks ties), else the largest interlaced one, else nothing.
std::optional<drmModeModeInfo> selectMode(const drmModeModeInfo* modes, int count);

// Conservative alternative for an explicitly authorized, one-shot internal
// panel startup. Neither the original nor any enumerated entry is modified.
// A coarse-signature ambiguity would make configureExact select another mode.
std::optional<drmModeModeInfo> startupLowerRefreshMode(
        const std::vector<drmModeModeInfo> &modes, const drmModeModeInfo &original);

// Matching fields of DisplayRuntime's existing native mode lookup.
bool sameNativeLookupMode(const drmModeModeInfo &a, const drmModeModeInfo &b);
// Full timing and flags, including fields omitted by DisplayMode's stable key.
bool sameNativeTiming(const drmModeModeInfo &a, const drmModeModeInfo &b);

// Modes differing only in sync positions count as one; a preferred duplicate
// replaces the one kept.
std::vector<drmModeModeInfo> distinctModes(const drmModeModeInfo* modes, int count);

// `crtcIds` is in drmModeRes order; the connector's current CRTC wins when
// free, avoiding a modeset. 0 when none is available.
uint32_t selectCrtc(uint32_t possibleCrtcs,
                    const std::vector<uint32_t>& crtcIds,
                    uint32_t usedCrtcMask,
                    uint32_t currentCrtcId = 0);

struct DrmDeviceCandidate {
    std::string path;
    std::string driver;
    // /sys/.../device/boot_vga.
    bool bootVga = false;
};

// The boot display first, then the preferred drivers, then enumeration order.
std::vector<std::string> orderDisplayDevices(const std::vector<DrmDeviceCandidate>& candidates);

double refreshRate(const drmModeModeInfo& mode);

std::string connectorName(uint32_t type, uint32_t typeId);

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_DRM_SELECTION_H_
