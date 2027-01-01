// Copyright 2014 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/ozone/platform/drm/gpu/
//               hardware_display_plane_manager_legacy.cc (Commit)
// Revision: dbf5557e425bbe1d22e0ed627d260b6bea2fbcd0

#include "backend/drm/legacy_modeset.h"

#include <xf86drm.h>

#include <cerrno>
#include <cstring>
#include <utility>

#include "core/logging.h"

namespace cutefish::backend {

namespace {

// The kernel counts its object ids up from 1 and never gets here.
enum LegacyProperty : uint32_t {
    kConnectorCrtc = 0xffff0000,
    kCrtcMode,
    kCrtcActive,
    kPlaneFramebuffer,
    kPlaneCrtc,
    kPlaneSourceX,
    kPlaneSourceY,
    kPlaneSourceWidth,
    kPlaneSourceHeight,
    kPlaneCrtcX,
    kPlaneCrtcY,
    kPlaneCrtcWidth,
    kPlaneCrtcHeight,
};

struct PlaneState {
    uint32_t framebufferId = 0;
    uint32_t crtcId = 0;
    base::Point offset;
};

struct CrtcState {
    bool active = false;
    uint32_t modeBlob = 0;
};

} // namespace

LegacyModeset::LegacyModeset(LegacyKms *kms)
    : m_kms(kms)
{
}

DrmPropertyMap LegacyModeset::properties(DrmPropertyMap kernel, uint32_t objectType)
{
    switch (objectType) {
    case DRM_MODE_OBJECT_CONNECTOR:
        kernel.insert("CRTC_ID", kConnectorCrtc, 0);
        break;
    case DRM_MODE_OBJECT_CRTC:
        kernel = DrmPropertyMap();
        kernel.insert("MODE_ID", kCrtcMode, 0);
        kernel.insert("ACTIVE", kCrtcActive, 0);
        break;
    case DRM_MODE_OBJECT_PLANE:
        kernel.insert("FB_ID", kPlaneFramebuffer, 0);
        kernel.insert("CRTC_ID", kPlaneCrtc, 0);
        kernel.insert("SRC_X", kPlaneSourceX, 0);
        kernel.insert("SRC_Y", kPlaneSourceY, 0);
        kernel.insert("SRC_W", kPlaneSourceWidth, 0);
        kernel.insert("SRC_H", kPlaneSourceHeight, 0);
        kernel.insert("CRTC_X", kPlaneCrtcX, 0);
        kernel.insert("CRTC_Y", kPlaneCrtcY, 0);
        kernel.insert("CRTC_W", kPlaneCrtcWidth, 0);
        kernel.insert("CRTC_H", kPlaneCrtcHeight, 0);
        break;
    default:
        break;
    }
    return kernel;
}

bool LegacyModeset::commit(const AtomicRequest &request, uint32_t flags, void *userData)
{
    const bool allowModeset = flags & DRM_MODE_ATOMIC_ALLOW_MODESET;
    const bool testOnly = flags & DRM_MODE_ATOMIC_TEST_ONLY;
    if (testOnly && !allowModeset) {
        errno = EINVAL;
        return false;
    }

    std::map<uint32_t, uint32_t> connectors;
    std::map<uint32_t, CrtcState> states;
    std::map<uint32_t, PlaneState> planes;
    for (const AtomicProperty &property : request.properties) {
        const auto value = static_cast<uint32_t>(property.value);
        switch (property.propertyId) {
        case kConnectorCrtc:
            connectors[property.objectId] = value;
            break;
        case kCrtcMode:
            states[property.objectId].modeBlob = value;
            break;
        case kCrtcActive:
            states[property.objectId].active = value;
            break;
        case kPlaneFramebuffer:
            planes[property.objectId].framebufferId = value;
            break;
        case kPlaneCrtc:
            planes[property.objectId].crtcId = value;
            break;
        case kPlaneSourceX:
            planes[property.objectId].offset.setX(static_cast<int>(value >> 16));
            break;
        case kPlaneSourceY:
            planes[property.objectId].offset.setY(static_cast<int>(value >> 16));
            break;
        default:
            break;
        }
    }

    std::map<uint32_t, PlaneState> shown;
    for (const auto &[planeId, plane] : planes) {
        if (plane.framebufferId && !shown.emplace(plane.crtcId, plane).second) {
            errno = EINVAL;
            return false;
        }
    }

    if (!allowModeset) {
        // Nothing would send the event the caller waits for.
        if (shown.empty()) {
            errno = EINVAL;
            return false;
        }
        for (const auto &[crtcId, plane] : shown) {
            if (!flip(crtcId, plane.framebufferId, userData))
                return false;
            m_crtcs[crtcId].framebufferId = plane.framebufferId;
            m_crtcs[crtcId].offset = plane.offset;
        }
        return true;
    }

    std::map<uint32_t, Crtc> crtcs;
    for (const auto &[crtcId, state] : states) {
        Crtc &crtc = crtcs[crtcId];
        if (!state.active)
            continue;
        for (const auto &[connectorId, target] : connectors) {
            if (target == crtcId)
                crtc.connectors.push_back(connectorId);
        }
        const auto plane = shown.find(crtcId);
        if (plane == shown.end() || crtc.connectors.empty()
            || !m_kms->readMode(state.modeBlob, &crtc.mode)) {
            errno = EINVAL;
            return false;
        }
        crtc.framebufferId = plane->second.framebufferId;
        crtc.offset = plane->second.offset;
    }
    if (testOnly) {
        errno = EINVAL;
        return !m_refused.contains(signature(crtcs));
    }
    if (!modeset(crtcs))
        return false;

    if (!(flags & DRM_MODE_PAGE_FLIP_EVENT))
        return true;
    // SETCRTC sends no event, so a flip to the same framebuffer stands in for
    // it. The mode is set either way: without the event the output's flip
    // timeout takes over.
    for (const auto &[crtcId, crtc] : crtcs) {
        if (crtc.framebufferId && !flip(crtcId, crtc.framebufferId, userData)) {
            CF_WARNING(cfDrm).printf("No page flip after setting the mode on CRTC %u: %s", crtcId,
                                     strerror(errno));
        }
    }
    return true;
}

std::string LegacyModeset::signature(const std::map<uint32_t, Crtc> &crtcs)
{
    std::string result;
    const auto append = [&result](const auto &value) {
        result.append(reinterpret_cast<const char *>(&value), sizeof(value));
    };
    for (const auto &[crtcId, crtc] : crtcs) {
        if (!crtc.framebufferId)
            continue;
        append(crtcId);
        append(crtc.connectors.size());
        for (const uint32_t connector : crtc.connectors)
            append(connector);
        append(crtc.mode);
    }
    return result;
}

bool LegacyModeset::flip(uint32_t crtcId, uint32_t framebufferId, void *userData)
{
    if (!m_kms->pageFlip(crtcId, framebufferId, userData))
        return false;
    m_flipping.insert(crtcId);
    return true;
}

bool LegacyModeset::apply(uint32_t crtcId, const Crtc &crtc)
{
    return m_kms->setCrtc(crtcId, crtc.framebufferId, crtc.offset, crtc.connectors,
                          crtc.framebufferId ? &crtc.mode : nullptr);
}

bool LegacyModeset::modeset(const std::map<uint32_t, Crtc> &crtcs)
{
    // CRTCs go off first: one that comes on may need their connector or clock.
    std::vector<uint32_t> order;
    for (const bool on : {false, true}) {
        for (const auto &[crtcId, crtc] : crtcs) {
            if ((crtc.framebufferId != 0) == on)
                order.push_back(crtcId);
        }
    }

    // Unlike an atomic commit, SETCRTC does not wait for a flip in progress.
    for (const uint32_t crtcId : order) {
        while (m_flipping.contains(crtcId) && m_kms->waitForFlip()) { }
        if (m_flipping.erase(crtcId))
            CF_WARNING(cfDrm).printf("Setting the mode on CRTC %u during a page flip", crtcId);
    }

    for (size_t i = 0; i < order.size(); ++i) {
        if (apply(order[i], crtcs.at(order[i])))
            continue;
        // An atomic commit that fails changes nothing, which callers rely on. A
        // CRTC never set before stays on: there is nothing to go back to.
        const int error = errno;
        if (error != EACCES && !m_accepted.contains(signature(crtcs)))
            m_refused.insert(signature(crtcs));
        for (const bool on : {false, true}) {
            for (size_t j = 0; j < i; ++j) {
                const auto previous = m_crtcs.find(order[j]);
                if (previous == m_crtcs.end() || (previous->second.framebufferId != 0) != on)
                    continue;
                if (!apply(order[j], previous->second)) {
                    CF_WARNING(cfDrm).printf("Could not restore CRTC %u: %s", order[j],
                                             strerror(errno));
                }
            }
        }
        errno = error;
        return false;
    }

    for (const auto &[crtcId, crtc] : crtcs)
        m_crtcs[crtcId] = crtc;
    m_accepted.insert(signature(crtcs));
    return true;
}

} // namespace cutefish::backend
