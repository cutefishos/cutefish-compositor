// Copyright 2014 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/ozone/platform/drm/gpu/
//               hardware_display_plane_manager_atomic.cc (Commit
//                   AddOutFencePtrProperties AddAllPendingCrtcProperties)
//               hardware_display_plane_manager.cc (UpdatePendingCrtcState)
//               hardware_display_plane_atomic.cc (AssignPlaneProps, SetPlaneProps)
//               drm_overlay_validator.cc (TestPageFlip)
//               drm_gpu_util.cc (CreateCTMBlob CreateLutBlob)
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "backend/drm/scanout_controller.h"

#include <drm_fourcc.h>
#include <drm_mode.h>
#include <xf86drmMode.h>

#include <algorithm>
#include <cmath>
#include <utility>

#include "backend/drm/drm_framebuffer.h"
#include "backend/drm/plane_assignment.h"
#include "core/logging.h"
#include "scene/surface_node.h"

namespace cutefish::backend {

namespace {

// SRC_* are 16.16 fixed point.
uint64_t fixed16(int value)
{
    return static_cast<uint64_t>(value) << 16;
}

// A CTM entry is S31.32 sign-magnitude; gains are never negative.
uint64_t ctmValue(float gain)
{
    return static_cast<uint64_t>(std::max(gain, 0.0f) * static_cast<float>(1ull << 32))
            & ~(1ull << 63);
}

uint16_t lutValue(double value)
{
    return static_cast<uint16_t>(std::lround(std::clamp(value, 0.0, 1.0) * 65535.0));
}

PlaneRole nativeRole(const DrmPlane &plane)
{
    switch (plane.type) {
    case DRM_PLANE_TYPE_PRIMARY: return PlaneRole::Primary;
    case DRM_PLANE_TYPE_OVERLAY: return PlaneRole::Overlay;
    case DRM_PLANE_TYPE_CURSOR: return PlaneRole::Cursor;
    default: return PlaneRole::Unspecified;
    }
}

bool knownPlaneProperties(const DrmPlane &plane)
{
    const auto &properties = plane.properties;
    static const auto required = DrmPlane::requiredProperties();
    return std::ranges::none_of(required, [&](const auto &name) {
               return !properties.id(name);
           }) && properties.value("type") == plane.type
            && (!properties.contains("rotation") || properties.id("rotation"))
            && (!properties.contains("alpha") || properties.id("alpha"));
}

bool knownCursorBlend(const DrmPlane &plane)
{
    // Drivers without a blend property expose their conventional cursor
    // alpha behavior. If programmable, use the driver's named enum rather
    // than assuming the numeric value or inheriting a former master's mode.
    return !plane.properties.contains("pixel blend mode")
            || (plane.properties.id("pixel blend mode")
                && plane.properties.enumValue("pixel blend mode", "Pre-multiplied").has_value());
}

} // namespace

std::vector<PlaneContent> PlaneSet::contents() const
{
    std::vector<PlaneContent> result;
    result.reserve(1 + overlays.size() + cursor.has_value());
    const auto append = [&](const PlaneContent &content, PlaneRole role) {
        result.push_back(content);
        result.back().role = role;
    };
    append(primary, PlaneRole::Primary);
    for (const auto &overlay : overlays)
        append(overlay, PlaneRole::Overlay);
    if (cursor)
        append(*cursor, PlaneRole::Cursor);
    return result;
}

ScanoutController::ScanoutController(DrmDeviceApi *device, Config config)
    : m_device(device)
    , m_config(std::move(config))
{
    // Ascending id: the assignment pass relies on it for z order.
    for (const DrmPlane &plane : m_config.planes) {
        if (!plane.canUseForCrtc(m_config.crtcIndex))
            continue;
        if (plane.type == DRM_PLANE_TYPE_PRIMARY && !m_primaryPlane)
            m_primaryPlane = &plane;
        else if (plane.type == DRM_PLANE_TYPE_OVERLAY)
            m_overlayPlanes.push_back(&plane);
        else if (plane.type == DRM_PLANE_TYPE_CURSOR)
            m_cursorPlanes.push_back(&plane);
    }
}

ScanoutController::~ScanoutController()
{
    destroyBlobs(m_color);
}

bool ScanoutController::vrrKmsCapable() const
{
    return m_config.connectorProperties.id("vrr_capable")
            && m_config.connectorProperties.value("vrr_capable") == 1
            && m_config.crtcProperties.id("VRR_ENABLED");
}

void ScanoutController::recordFixedRefresh()
{
    m_acceptedVrrHint = m_config.crtcProperties.id("VRR_ENABLED")
            ? std::optional<bool>(false) : std::nullopt;
    ++m_requestRevision;
}

void ScanoutController::setHardwareCursor(bool owned)
{
    if (m_hardwareCursor != owned) {
        m_hardwareCursor = owned;
        ++m_requestRevision;
    }
}

bool ScanoutController::supportsColorTransform() const
{
    const DrmPropertyMap &properties = m_config.crtcProperties;
    return !m_colorRejected
            && (properties.id("CTM")
                || (properties.id("GAMMA_LUT") && properties.value("GAMMA_LUT_SIZE") > 1));
}

bool ScanoutController::setColorTransform(const render::ColorTransform &transform)
{
    if (m_requestedColor != transform) {
        m_requestedColor = transform;
        ++m_requestRevision;
    }
    if (transform == m_color.transform || !supportsColorTransform())
        return false;

    ColorPipeline color {transform, 0, 0};
    if (!transform.isIdentity()) {
        const DrmPropertyMap &properties = m_config.crtcProperties;
        bool created = false;
        if (properties.id("CTM")) {
            drm_color_ctm ctm = {};
            ctm.matrix[0] = ctmValue(transform.red);
            ctm.matrix[4] = ctmValue(transform.green);
            ctm.matrix[8] = ctmValue(transform.blue);
            created = m_device->createPropertyBlob(&ctm, sizeof(ctm), &color.ctmBlob);
        } else {
            // The gains apply to encoded values, so each channel's curve is a
            // straight line.
            const size_t size = properties.value("GAMMA_LUT_SIZE");
            std::vector<drm_color_lut> lut(size);
            for (size_t i = 0; i < size; ++i) {
                const double x = double(i) / double(size - 1);
                lut[i].red = lutValue(x * transform.red);
                lut[i].green = lutValue(x * transform.green);
                lut[i].blue = lutValue(x * transform.blue);
            }
            created = m_device->createPropertyBlob(lut.data(), sizeof(drm_color_lut) * size,
                                                   &color.gammaBlob);
        }
        if (!created) {
            CF_WARNING(cfDrm).printf("Failed to create the colour transform blob for CRTC %u",
                                     m_config.crtcId);
            return false;
        }
    }

    // The kernel holds its own reference to a blob a CRTC uses.
    destroyBlobs(m_color);
    m_color = color;
    m_colorPending = true;
    ++m_requestRevision;
    return true;
}

void ScanoutController::destroyBlobs(const ColorPipeline &color)
{
    for (const uint32_t blob : {color.ctmBlob, color.gammaBlob}) {
        if (blob)
            m_device->destroyPropertyBlob(blob);
    }
}

const DrmPlane *ScanoutController::planeById(uint32_t id) const
{
    const auto plane = std::find_if(m_config.planes.begin(), m_config.planes.end(),
                                    [id](const DrmPlane &plane) {
                                        return plane.id == id;
                                    });
    return plane == m_config.planes.end() ? nullptr : &*plane;
}

uint32_t ScanoutController::framebufferFor(render::ScanoutBuffer &buffer, uint32_t *format,
                                           uint64_t *modifier)
{
    // An import failure is a property of the buffer, so it is not retried every
    // frame.
    if (buffer.scanoutImportFailed(m_device))
        return 0;

    auto *framebuffer = static_cast<DrmFramebuffer *>(buffer.scanoutImport(m_device));
    if (!framebuffer) {
        std::unique_ptr<DrmFramebuffer> imported =
                DrmFramebuffer::fromDmaBuf(m_device, buffer.scanoutAttributes());
        if (!imported)
            ++m_importFailures;
        framebuffer = static_cast<DrmFramebuffer *>(
                buffer.setScanoutImport(m_device, std::move(imported)));
        if (!framebuffer)
            return 0;
    }

    *format = framebuffer->format();
    *modifier = framebuffer->modifier();
    return framebuffer->id();
}

std::optional<PlaneContent> ScanoutController::resolveCandidate(
        const scene::OverlayCandidate &candidate, PlaneRole role)
{
    if (!candidate.buffer || !candidate.opaque || !candidate.nodeCurrent())
        return std::nullopt;
    // YUV and higher-depth formats need an explicit color-conversion contract.
    switch (candidate.buffer->scanoutAttributes().format) {
    case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_ABGR8888:
        break;
    default:
        return std::nullopt;
    }
    PlaneContent content;
    content.framebufferId = framebufferFor(*candidate.buffer, &content.format, &content.modifier);
    if (!content.framebufferId)
        return std::nullopt;
    content.displayRect = candidate.displayRect;
    content.sourceRect = candidate.sourceRect;
    if (candidate.acquireFence.isValid()) {
        content.acquireFence = std::make_shared<render::SyncFence>(candidate.acquireFence.duplicate());
        if (!content.acquireFence->isValid())
            return std::nullopt;
    }
    content.buffer = candidate.buffer;
    content.node = candidate.node;
    content.nodeWitness = candidate.nodeWitness;
    content.presentation = candidate.presentation;
    content.role = role;
    return candidate.nodeCurrent() ? std::optional<PlaneContent>(std::move(content)) : std::nullopt;
}

std::optional<PlaneContent> ScanoutController::preparePrimaryScanout(
        const scene::OverlayCandidate &candidate)
{
    const base::Rect whole(m_config.modeSize);
    if (!m_primaryPlane || candidate.displayRect != whole || candidate.sourceRect != whole)
        return std::nullopt;
    auto content = resolveCandidate(candidate, PlaneRole::Primary);
    if (!content)
        return std::nullopt;
    content->planeId = m_primaryPlane->id;
    return content;
}

std::vector<PlaneContent> ScanoutController::validate(const scene::OverlayPlan &plan,
                                                      const PlaneContent &composited,
                                                      uint32_t modeBlobId)
{
    std::vector<PlaneContent> fallback;
    if (composited.framebufferId) {
        fallback.push_back(composited);
        fallback.back().role = PlaneRole::Primary;
    }

    if (!m_primaryPlane || plan.isEmpty() || !plan.current())
        return fallback;

    std::vector<PlaneContent> contents;

    const auto resolve = [&](const scene::OverlayCandidate &candidate, PlaneRole role) {
        auto content = resolveCandidate(candidate, role);
        if (!content)
            return false;
        contents.push_back(std::move(*content));
        return true;
    };

    if (plan.hasDirectScanout()) {
        if (!resolve(plan.primary, PlaneRole::Primary))
            return fallback;
    } else {
        if (!composited.framebufferId)
            return fallback;
        contents.push_back(fallback.front());
    }

    for (const scene::OverlayCandidate &candidate : plan.overlays)
        resolve(candidate, PlaneRole::Overlay);

    if (!plan.current())
        return fallback;

    while (contents.size() > 1 || (contents.size() == 1 && contents.front().isDirectScanout())) {
        std::vector<PlaneRequest> requests;
        requests.reserve(contents.size());
        for (size_t i = 0; i < contents.size(); ++i)
            requests.push_back(PlaneRequest {contents[i].format, contents[i].modifier, i == 0});

        const std::vector<PlaneAssignment> assignments =
                assignPlanes(m_config.planes, m_config.crtcIndex, requests);
        if (!assignments.empty()) {
            for (const PlaneAssignment &assignment : assignments)
                contents[assignment.requestIndex].planeId = assignment.planeId;

            bool compatible = true;
            uint64_t previousZ = 0;
            for (size_t i = 0; i < contents.size(); ++i) {
                const auto *plane = planeById(contents[i].planeId);
                const auto &properties = plane->properties;
                // Explicit acquire fences cannot silently become implicit synchronization.
                if (contents[i].acquireFenceFd() >= 0 && !properties.id("IN_FENCE_FD"))
                    compatible = false;
                if (properties.value("rotation", DRM_MODE_ROTATE_0) != DRM_MODE_ROTATE_0
                    || properties.value("alpha", 0xffff) != 0xffff)
                    compatible = false;
                // Plane IDs do not establish stacking; require a known current z position.
                if (contents.size() > 1) {
                    const auto z = properties.find("zpos");
                    if (!z || (i && z->value <= previousZ))
                        compatible = false;
                    if (z)
                        previousZ = z->value;
                }
            }
            const AtomicRequest request = buildRequest(contents, false, modeBlobId, false);
            if (compatible && plan.current()) {
                const bool passed = m_device->atomicCommit(request, DRM_MODE_ATOMIC_TEST_ONLY, nullptr);
                // Do not drop only the dead candidate: a scene mutation can
                // also invalidate the stacking of the other proposed planes.
                if (!plan.current())
                    return fallback;
                if (passed)
                    return contents;
            }
            ++m_testFailures;
        }

        // The topmost plane goes first: dropping a lower one would leave
        // composited content under a plane.
        contents.pop_back();
    }

    return fallback;
}

std::optional<PlaneSet> ScanoutController::planeSet(const std::vector<PlaneContent> &planes) const
{
    PlaneSet set;
    std::vector<uint32_t> assigned;
    assigned.reserve(planes.size());
    for (auto content : planes) {
        const auto *plane = planeById(content.planeId);
        if (!plane || !plane->canUseForCrtc(m_config.crtcIndex)
            || std::ranges::find(assigned, plane->id) != assigned.end())
            return std::nullopt;
        const auto role = nativeRole(*plane);
        if (content.role != PlaneRole::Unspecified && content.role != role)
            return std::nullopt;
        assigned.push_back(plane->id);
        content.role = role;
        switch (role) {
        case PlaneRole::Primary:
            if (set.primary.planeId || plane != m_primaryPlane)
                return std::nullopt;
            set.primary = std::move(content);
            break;
        case PlaneRole::Overlay:
            set.overlays.push_back(std::move(content));
            break;
        case PlaneRole::Cursor:
            if (set.cursor)
                return std::nullopt;
            set.cursor = std::move(content);
            break;
        case PlaneRole::Unspecified:
            return std::nullopt;
        }
    }
    if (!set.primary.planeId)
        return std::nullopt;
    return set;
}

std::optional<uint32_t> ScanoutController::cursorPlane(uint32_t format, uint64_t modifier) const
{
    if (m_hardwareCursor || format != DRM_FORMAT_ARGB8888)
        return std::nullopt;
    for (const auto *plane : m_cursorPlanes)
        if (plane->supportsFormat(format, modifier) && knownPlaneProperties(*plane)
            && knownCursorBlend(*plane) && plane->properties.id("zpos"))
            return plane->id;
    return std::nullopt;
}

bool ScanoutController::validPlaneSet(const PlaneSet &set) const
{
    const auto count = 1 + set.overlays.size() + set.cursor.has_value();
    std::vector<uint32_t> used;
    used.reserve(count);
    uint64_t previousZ = 0;
    const auto valid = [&](const PlaneContent &content, PlaneRole role) {
        const auto *plane = planeById(content.planeId);
        if (!plane || !plane->canUseForCrtc(m_config.crtcIndex) || nativeRole(*plane) != role
            || (content.role != PlaneRole::Unspecified && content.role != role)
            || (role == PlaneRole::Primary && plane != m_primaryPlane)
            || std::ranges::find(used, content.planeId) != used.end() || !content.nodeCurrent())
            return false;
        const auto &properties = plane->properties;
        if (!content.framebufferId || content.sourceRect.isEmpty() || content.displayRect.isEmpty()
            || content.sourceRect.x() < 0 || content.sourceRect.y() < 0
            || content.sourceRect.size() != content.displayRect.size()
            || !plane->supportsFormat(content.format, content.modifier)
            || !knownPlaneProperties(*plane)
            || (content.acquireFence && (!content.acquireFence->isValid() || !properties.id("IN_FENCE_FD"))))
            return false;
        if (count > 1) {
            const auto z = properties.find("zpos");
            if (!z || !z->id || (!used.empty() && z->value <= previousZ))
                return false;
            previousZ = z->value;
        }
        used.push_back(content.planeId);
        if (role == PlaneRole::Cursor) {
            const auto &fb = content.cursorFramebuffer;
            if (m_hardwareCursor || !knownCursorBlend(*plane)
                || content.buffer || content.node || !fb || !fb->belongsTo(m_device)
                || fb->format() != DRM_FORMAT_ARGB8888 || fb->id() != content.framebufferId
                || fb->format() != content.format || fb->modifier() != content.modifier
                || !base::Rect(fb->size()).contains(content.sourceRect))
                return false;
        } else {
            if (content.cursorFramebuffer || (role == PlaneRole::Overlay && !content.buffer))
                return false;
            if (content.buffer) {
                const auto *fb = dynamic_cast<DrmFramebuffer *>(content.buffer->scanoutImport(m_device));
                if (!fb || !fb->belongsTo(m_device) || fb->id() != content.framebufferId
                    || fb->format() != content.format || fb->modifier() != content.modifier
                    || !base::Rect(fb->size()).contains(content.sourceRect))
                    return false;
                switch (content.format) {
                case DRM_FORMAT_XRGB8888: case DRM_FORMAT_ARGB8888:
                case DRM_FORMAT_XBGR8888: case DRM_FORMAT_ABGR8888:
                    break;
                default:
                    return false; // Still no client YUV/HDR plane colour contract.
                }
            }
        }
        return true;
    };
    return valid(set.primary, PlaneRole::Primary)
            && std::ranges::all_of(set.overlays, [&](const auto &overlay) {
                   return valid(overlay, PlaneRole::Overlay);
               }) && (!set.cursor || valid(*set.cursor, PlaneRole::Cursor));
}

void ScanoutController::addPlaneProperties(AtomicRequest &request, const DrmPlane &plane,
                                           const PlaneContent &content, bool off) const
{
    const DrmPropertyMap &properties = plane.properties;
    const uint32_t id = plane.id;

    request.add(id, properties.id("FB_ID"), off ? 0 : content.framebufferId);
    request.add(id, properties.id("CRTC_ID"), off ? 0 : m_config.crtcId);
    request.add(id, properties.id("SRC_X"), off ? 0 : fixed16(content.sourceRect.x()));
    request.add(id, properties.id("SRC_Y"), off ? 0 : fixed16(content.sourceRect.y()));
    request.add(id, properties.id("SRC_W"), off ? 0 : fixed16(content.sourceRect.width()));
    request.add(id, properties.id("SRC_H"), off ? 0 : fixed16(content.sourceRect.height()));
    request.add(id, properties.id("CRTC_X"), off ? 0 : content.displayRect.x());
    request.add(id, properties.id("CRTC_Y"), off ? 0 : content.displayRect.y());
    request.add(id, properties.id("CRTC_W"), off ? 0 : content.displayRect.width());
    request.add(id, properties.id("CRTC_H"), off ? 0 : content.displayRect.height());
    // A previous DRM master may have left the plane turned or mirrored.
    if (!off)
        request.add(id, properties.id("rotation"), DRM_MODE_ROTATE_0);

    // A complete typed plane set owns the global alpha too. Explicitly
    // establish full opacity; cursor translucency comes from its ARGB image.
    if (!off && content.role != PlaneRole::Unspecified)
        request.add(id, properties.id("alpha"), 0xffff);

    if (!off && plane.type == DRM_PLANE_TYPE_CURSOR && content.cursorFramebuffer)
        if (const auto blend = properties.enumValue("pixel blend mode", "Pre-multiplied"))
            request.add(id, properties.id("pixel blend mode"), *blend);

    // Validation rejects explicit-sync promotion without IN_FENCE_FD.
    if (!off && content.acquireFenceFd() >= 0)
        request.add(id, properties.id("IN_FENCE_FD"),
                    static_cast<uint64_t>(content.acquireFenceFd()));
}

std::vector<const DrmPlane *> ScanoutController::allPlanes() const
{
    std::vector<const DrmPlane *> planes;
    if (m_primaryPlane)
        planes.push_back(m_primaryPlane);
    planes.insert(planes.end(), m_overlayPlanes.begin(), m_overlayPlanes.end());
    return planes;
}

AtomicRequest ScanoutController::buildRequest(const std::vector<PlaneContent> &planes, bool modeset,
                                              uint32_t modeBlobId, bool off, bool secure,
                                              bool previousVrrHint,
                                              std::optional<bool> timingHint) const
{
    AtomicRequest request;

    if (modeset) {
        request.add(m_config.connectorId, m_config.connectorProperties.id("CRTC_ID"),
                    off ? 0 : m_config.crtcId);
        request.add(m_config.crtcId, m_config.crtcProperties.id("MODE_ID"), off ? 0 : modeBlobId);
        request.add(m_config.crtcId, m_config.crtcProperties.id("ACTIVE"), off ? 0 : 1);
        // A former DRM master may have enabled VRR. Our scheduler still uses
        // a fixed refresh grid, so every owned modeset establishes fixed
        // refresh. Only compensation can request the prior accepted hint.
        request.add(m_config.crtcId, m_config.crtcProperties.id("VRR_ENABLED"),
                    !off && previousVrrHint ? 1 : 0);
    } else if (timingHint) {
        request.add(m_config.crtcId, m_config.crtcProperties.id("VRR_ENABLED"), *timingHint);
    }
    // A modeset replaces the colour pipeline a previous DRM master left; a flip
    // carries ours only when it changed.
    if (!off && (modeset || m_colorPending)) {
        request.add(m_config.crtcId, m_config.crtcProperties.id("CTM"), m_color.ctmBlob);
        request.add(m_config.crtcId, m_config.crtcProperties.id("GAMMA_LUT"), m_color.gammaBlob);
    }
    if (modeset && !off)
        request.add(m_config.crtcId, m_config.crtcProperties.id("DEGAMMA_LUT"), 0);

    std::vector<uint32_t> used;
    for (const PlaneContent &content : planes) {
        const DrmPlane *plane = planeById(content.planeId);
        if (!plane)
            continue;
        addPlaneProperties(request, *plane, content, off);
        used.push_back(plane->id);
    }

    // A plane no longer in use must be switched off, or it keeps scanning out;
    // secure commits and modesets clear every plane not programmed.
    if (secure || (modeset && !off)) {
        std::vector<const DrmPlane *> planes = allPlanes();
        if (!m_hardwareCursor)
            planes.insert(planes.end(), m_cursorPlanes.begin(), m_cursorPlanes.end());
        for (const DrmPlane *plane : planes) {
            if (std::find(used.begin(), used.end(), plane->id) == used.end())
                addPlaneProperties(request, *plane, PlaneContent(), true);
        }
        return request;
    }

    for (uint32_t planeId : m_activePlanes) {
        if (std::find(used.begin(), used.end(), planeId) != used.end())
            continue;
        if (const DrmPlane *plane = planeById(planeId))
            addPlaneProperties(request, *plane, PlaneContent(), true);
    }

    return request;
}

bool ScanoutController::commit(const std::vector<PlaneContent> &planes, bool modeset,
                               void *userData, uint32_t modeBlobId, render::SyncFence *releaseFence,
                               bool secure, std::optional<bool> timingHint,
                               const std::function<bool()> &stillValid,
                               const std::function<void()> &aboutToCommit)
{
    if (m_inFrameCommit)
        return false;
    // Preserve the experimental single-compositor-image gate for the legacy
    // Stage 2 call site. Only an owner using the complete typed plan may
    // submit additional native roles under adaptive timing.
    if (timingHint) {
        const auto set = planeSet(planes);
        if (!set || set->primary.isDirectScanout() || !set->overlays.empty() || set->cursor)
            return false;
    }
    return commitPlanes(planes, modeset, userData, modeBlobId, releaseFence, secure,
                        timingHint, stillValid, aboutToCommit, false) == CommitResult::Accepted;
}

ScanoutController::CommitResult ScanoutController::commitFrame(
        const PlaneSet &set, bool modeset, void *userData, uint32_t modeBlobId,
        render::SyncFence *releaseFence, bool secure, std::optional<bool> timingHint,
        const std::function<bool()> &stillValid, const std::function<void()> &aboutToCommit)
{
    if (m_inFrameCommit)
        return CommitResult::Invalidated;
    if (!validPlaneSet(set) || (!modeset && !userData)
        || (secure && (set.primary.isDirectScanout() || !set.overlays.empty() || set.cursor)))
        return CommitResult::InvalidPlaneSet;
    if (!stillValid)
        return CommitResult::Invalidated;
    struct InFrameCommit {
        bool &busy;
        ~InFrameCommit() { busy = false; }
    } guard {m_inFrameCommit};
    m_inFrameCommit = true;
    return commitPlanes(set.contents(), modeset, userData, modeBlobId, releaseFence, secure,
                        timingHint, stillValid, aboutToCommit, true);
}

ScanoutController::CommitResult ScanoutController::commitPlanes(
        const std::vector<PlaneContent> &planes, bool modeset, void *userData, uint32_t modeBlobId,
        render::SyncFence *releaseFence, bool secure, std::optional<bool> timingHint,
        const std::function<bool()> &stillValid, const std::function<void()> &aboutToCommit,
        bool exact)
{
    const bool promoted = std::ranges::any_of(planes, [](const auto &content) {
        return content.buffer || content.cursorFramebuffer;
    });
    if (promoted && !supportsColorTransform() && !m_requestedColor.isIdentity())
        return CommitResult::ColorRepaintRequired;
    if (timingHint && (modeset || !userData || !m_config.crtcProperties.id("VRR_ENABLED")
                      || !m_acceptedVrrHint || *m_acceptedVrrHint == *timingHint
                      || (*timingHint && !vrrKmsCapable()) || !stillValid))
        return CommitResult::Invalidated;
    const uint32_t outFenceProperty =
            releaseFence ? m_config.crtcProperties.id("OUT_FENCE_PTR") : 0;

    uint32_t flags = 0;
    if (modeset) {
        flags = DRM_MODE_ATOMIC_ALLOW_MODESET | (userData ? DRM_MODE_PAGE_FLIP_EVENT : 0);
    } else {
        flags = DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK;
    }

    const uint32_t testFlags = DRM_MODE_ATOMIC_TEST_ONLY | (modeset ? DRM_MODE_ATOMIC_ALLOW_MODESET : 0);
    const AtomicRequest candidate = buildRequest(planes, modeset, modeBlobId, false, secure,
                                                 false, timingHint);
    const auto revision = m_requestRevision;
    const auto activePlanes = m_activePlanes;
    const auto acceptedHint = m_acceptedVrrHint;
    const auto colorPending = m_colorPending;
    const auto hardwareCursor = m_hardwareCursor;
    const auto snapshotMatches = [&] {
        // Catch changes to controller state during a reentrant request,
        // including the fields updated directly by the modeset coordinator.
        // Reuse the original request for the ioctl instead of rebuilding it.
        return revision == m_requestRevision
                && activePlanes == m_activePlanes && acceptedHint == m_acceptedVrrHint
                && colorPending == m_colorPending && hardwareCursor == m_hardwareCursor;
    };
    const auto sourceCurrent = [&] {
        return std::ranges::all_of(planes, [](const auto &plane) { return plane.nodeCurrent(); });
    };
    const auto valid = [&] {
        return snapshotMatches() && sourceCurrent() && (!stillValid || stillValid())
                && snapshotMatches() && sourceCurrent();
    };
    const auto test = [&](const AtomicRequest &request) {
        if (!valid())
            return CommitResult::Invalidated;
        const bool passed = m_device->atomicCommit(request, testFlags, nullptr);
        if (!passed)
            ++m_testFailures;
        if (!valid())
            return CommitResult::Invalidated;
        return passed ? CommitResult::Accepted : CommitResult::TestRejected;
    };
    const auto submit = [&](AtomicRequest request) {
        if (!valid())
            return CommitResult::Invalidated;
        // OUT_FENCE_PTR writes the fd straight into this variable during the
        // commit, so it has to outlive the ioctl.
        int outFenceFd = -1;
        if (outFenceProperty)
            request.add(m_config.crtcId, outFenceProperty,
                        reinterpret_cast<uint64_t>(&outFenceFd));
        if (aboutToCommit)
            aboutToCommit();
        if (!snapshotMatches() || !sourceCurrent())
            return CommitResult::Invalidated;
        if (!m_device->atomicCommit(request, flags, userData)) {
            const ScopedFd failedFence(outFenceFd);
            return valid() ? CommitResult::CommitRejected : CommitResult::Invalidated;
        }
        if (releaseFence && outFenceFd >= 0)
            *releaseFence = render::SyncFence(ScopedFd(outFenceFd));
        // The owner must keep this actual accepted candidate, even if the
        // ioctl ran a callback which invalidated the policy meanwhile.
        return CommitResult::Accepted;
    };
    CommitResult result = CommitResult::Accepted;
    if (exact || timingHint)
        result = test(candidate);
    if (result == CommitResult::Accepted)
        result = submit(candidate);

    bool usedIdentity = false;
    if (result == CommitResult::TestRejected || result == CommitResult::CommitRejected) {
        if ((!exact && timingHint) || !(modeset || m_colorPending) || m_color.transform.isIdentity())
            return result;
        if (!valid())
            return CommitResult::Invalidated;
        AtomicRequest identity = candidate;
        for (auto &property : identity.properties) {
            if (property.objectId == m_config.crtcId
                && (property.propertyId == m_config.crtcProperties.id("CTM")
                    || property.propertyId == m_config.crtcProperties.id("GAMMA_LUT")))
                property.value = 0;
        }
        if (exact || promoted) {
            // An untinted direct/hybrid image is *not* a fallback for the
            // same image with a colour transform. Only use identity TEST_ONLY
            // to prove the alternative, then request newly painted pixels.
            const auto alternative = test(identity);
            if (alternative == CommitResult::Invalidated)
                return alternative;
            if (alternative != CommitResult::Accepted)
                return result;
            const auto color = std::exchange(m_color, ColorPipeline());
            m_colorPending = true;
            m_colorRejected = true;
            ++m_requestRevision;
            destroyBlobs(color);
            // Even the old caller will now compose with shader tint on its
            // GPU fallback; it cannot silently submit these untinted planes.
            return CommitResult::ColorRepaintRequired;
        }
        // Preserve the established legacy composited-only fallback. The
        // typed path above never commits an alternate colour request here.
        result = submit(identity);
        if (result != CommitResult::Accepted)
            return result;
        usedIdentity = true;
        CF_WARNING(cfDrm).printf(
                "The driver refused the colour transform for CRTC %u; blending it instead",
                m_config.crtcId);
    }
    if (result != CommitResult::Accepted)
        return result;
    // A setter invoked inside the accepted ioctl can owe another colour
    // update. Do not erase that newer pending request.
    if (revision == m_requestRevision) {
        m_colorPending = false;
        if (usedIdentity) {
            const auto color = std::exchange(m_color, ColorPipeline());
            m_colorRejected = true;
            destroyBlobs(color);
        }
    }
    if (modeset)
        recordFixedRefresh();
    else if (timingHint)
        m_acceptedVrrHint = *timingHint;

    m_activePlanes.clear();
    for (const PlaneContent &content : planes) {
        if (content.planeId)
            m_activePlanes.push_back(content.planeId);
    }
    ++m_requestRevision;
    return CommitResult::Accepted;
}

bool ScanoutController::disable()
{
    if (m_inFrameCommit)
        return false;
    std::vector<PlaneContent> planes;
    if (m_primaryPlane) {
        PlaneContent content;
        content.planeId = m_primaryPlane->id;
        planes.push_back(std::move(content));
    }

    const AtomicRequest request = buildRequest(planes, true, 0, true);
    if (!m_device->atomicCommit(request, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr))
        return false;
    recordFixedRefresh();
    m_activePlanes.clear();
    return true;
}

} // namespace cutefish::backend
