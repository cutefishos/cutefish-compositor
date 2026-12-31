// Copyright 2014 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/ozone/platform/drm/gpu/
//               hardware_display_plane_manager_legacy.cc
// Revision: dbf5557e425bbe1d22e0ed627d260b6bea2fbcd0

#ifndef CUTEFISH_BACKEND_DRM_LEGACY_MODESET_H_
#define CUTEFISH_BACKEND_DRM_LEGACY_MODESET_H_

#include <xf86drmMode.h>

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "backend/drm/drm_device_api.h"
#include "backend/drm/drm_properties.h"

namespace cutefish::backend {

// The ioctls a driver without atomic modesetting takes. Each sets errno when it
// fails.
class LegacyKms
{
public:
    virtual ~LegacyKms() = default;

    // Turns the CRTC off when `framebufferId` is 0; `mode` is null then.
    virtual bool setCrtc(uint32_t crtcId, uint32_t framebufferId, const base::Point &offset,
                         std::vector<uint32_t> connectors, const drmModeModeInfo *mode) = 0;
    // Always asks for a page-flip event carrying `userData`.
    virtual bool pageFlip(uint32_t crtcId, uint32_t framebufferId, void *userData) = 0;
    virtual bool readMode(uint32_t blobId, drmModeModeInfo *mode) = 0;
    // Blocks for the next page-flip events and passes each to flipDone(). False
    // when none came in time.
    virtual bool waitForFlip() = 0;
};

// Carries out atomic requests with the legacy ioctls: one primary plane per
// CRTC, covering the whole mode.
class LegacyModeset
{
public:
    explicit LegacyModeset(LegacyKms *kms);

    // The kernel hides atomic properties from such a driver's clients, so the
    // ones a request needs get ids of our own. A CRTC keeps nothing else: its
    // colour properties cannot be set through a request here.
    static DrmPropertyMap properties(DrmPropertyMap kernel, uint32_t objectType);

    // Takes what DrmDeviceApi::atomicCommit() takes. These drivers cannot test:
    // a modeset passes when it is well formed and the driver has not refused it
    // before, and a plane test always fails, which keeps every frame composited.
    bool commit(const AtomicRequest &request, uint32_t flags, void *userData);

    // Must be called for every page-flip event.
    void flipDone(uint32_t crtcId) { m_flipping.erase(crtcId); }
    // For when the displays may have changed, which can lift a refusal.
    void forgetRefusals()
    {
        m_accepted.clear();
        m_refused.clear();
    }

private:
    struct Crtc {
        uint32_t framebufferId = 0;
        base::Point offset;
        std::vector<uint32_t> connectors;
        drmModeModeInfo mode = {};
    };

    static std::string signature(const std::map<uint32_t, Crtc> &crtcs);
    bool flip(uint32_t crtcId, uint32_t framebufferId, void *userData);
    bool apply(uint32_t crtcId, const Crtc &crtc);
    bool modeset(const std::map<uint32_t, Crtc> &crtcs);

    LegacyKms *m_kms;
    // What each CRTC was last given; one without a framebuffer is off.
    std::map<uint32_t, Crtc> m_crtcs;
    std::set<uint32_t> m_flipping;
    // Modesets by signature(). One the driver took before is worth trying again,
    // so its failure is not kept as a refusal.
    std::set<std::string> m_accepted;
    std::set<std::string> m_refused;
};

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_LEGACY_MODESET_H_
