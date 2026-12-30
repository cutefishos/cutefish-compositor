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

#ifndef CUTEFISH_BACKEND_DRM_SCANOUT_CONTROLLER_H_
#define CUTEFISH_BACKEND_DRM_SCANOUT_CONTROLLER_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "backend/drm/drm_device_api.h"
#include "backend/drm/drm_plane.h"
#include "backend/drm/drm_properties.h"
#include "base/geometry.h"
#include "render/color_transform.h"
#include "render/scanout.h"
#include "render/sync_fence.h"
#include "scene/overlay_candidate.h"

namespace cutefish::backend {

class DrmFramebuffer;

enum class PlaneRole { Unspecified, Primary, Overlay, Cursor };

struct PlaneContent {
    uint32_t planeId = 0;
    uint32_t framebufferId = 0;
    uint32_t format = 0;
    uint64_t modifier = 0;
    base::Rect displayRect;
    base::Rect sourceRect;
    // Owned: a frame can be committed again after its plan is gone, and KMS
    // dups the fd on every commit.
    std::shared_ptr<render::SyncFence> acquireFence;
    // Held while KMS may read the buffer; null for the compositor's own
    // framebuffer.
    std::shared_ptr<render::ScanoutBuffer> buffer;
    base::WeakPtr<scene::SurfaceNode> node;
    // Unspecified is accepted by legacy callers; a typed set resolves the
    // native assignment and never infers the role from the number of planes.
    PlaneRole role = PlaneRole::Unspecified;
    // Trusted compositor cursor image, held independently of client buffers.
    std::shared_ptr<const DrmFramebuffer> cursorFramebuffer;
    scene::OverlayNodeWitness nodeWitness;
    std::shared_ptr<render::PresentationContent> presentation;

    bool nodeCurrent() const { return nodeWitness.current(node, buffer, presentation); }
    // Once accepted, native ownership and presentation tokens are separate
    // from the scene observation that originally authorized the selection.
    void clearNodeWitness()
    {
        node.reset();
        nodeWitness = {};
        presentation.reset();
    }

    bool isDirectScanout() const { return buffer != nullptr; }

    int acquireFenceFd() const { return acquireFence ? acquireFence->get() : -1; }
};

// Complete image state for one CRTC. Cursor-only updates copy the retained
// set and change cursor; they must never accidentally detach its content.
struct PlaneSet {
    PlaneContent primary;
    std::vector<PlaneContent> overlays;
    std::optional<PlaneContent> cursor;

    std::vector<PlaneContent> contents() const;
};

class ScanoutController
{
public:
    enum class CommitResult {
        Accepted, // Retain the submitted owner even if policy changed in the ioctl.
        InvalidPlaneSet,
        TestRejected,
        Invalidated,
        CommitRejected, // No native replacement took effect.
        ColorRepaintRequired, // Identity was tested, NOT submitted. Repaint first.
    };

    struct Config {
        uint32_t crtcId = 0;
        // Index into drmModeRes, which possible_crtcs bits refer to.
        int crtcIndex = -1;
        uint32_t connectorId = 0;
        DrmPropertyMap crtcProperties;
        DrmPropertyMap connectorProperties;
        std::vector<DrmPlane> planes;
        base::Size modeSize;
    };

    ScanoutController(DrmDeviceApi *device, Config config);
    ScanoutController(const ScanoutController &) = delete;
    ScanoutController &operator=(const ScanoutController &) = delete;
    ~ScanoutController();

    // Zero is a normal configuration, not a failure.
    size_t maxOverlays() const { return m_overlayPlanes.size(); }

    bool hasPrimaryPlane() const { return m_primaryPlane != nullptr; }

    // Drops the topmost overlay until TEST_ONLY passes; returns the planes
    // primary first, or just `composited`.
    std::vector<PlaneContent> validate(const scene::OverlayPlan &plan,
                                       const PlaneContent &composited, uint32_t modeBlobId);

    // Resolve a strictly fullscreen primary candidate without a preliminary
    // KMS test. The exact complete plane set (including cursor/timing) is
    // validated by commitFrame, not by a materially different request.
    std::optional<PlaneContent> preparePrimaryScanout(const scene::OverlayCandidate &candidate);

    // Resolve an existing vector by its real, assigned DRM plane identities.
    std::optional<PlaneSet> planeSet(const std::vector<PlaneContent> &planes) const;

    // A trusted cursor lease can only use an assigned native cursor plane.
    // The complete frame validation still checks its stacking and geometry.
    std::optional<uint32_t> cursorPlane(uint32_t format, uint64_t modifier) const;

    // Same complete request is TEST_ONLY validated and then committed, except
    // for the event token and output-fence pointer. No alternative pixels or
    // colour pipeline are committed on rejection. stillValid must identify
    // the exact owner and route; aboutToCommit only samples the ioctl start.
    CommitResult commitFrame(const PlaneSet &set, bool modeset, void *userData,
                             uint32_t modeBlobId, render::SyncFence *releaseFence,
                             bool secure = false, std::optional<bool> timingHint = std::nullopt,
                             const std::function<bool()> &stillValid = {},
                             const std::function<void()> &aboutToCommit = {});

    // A modeset commits blocking without an event, since drivers reject
    // ALLOW_MODESET with a non-blocking flip; `releaseFence` may be null;
    // `secure` turns off every plane not in `planes`; aboutToCommit
    // runs just before each real ioctl, including a colour fallback, never
    // for TEST_ONLY validation.
    bool commit(const std::vector<PlaneContent> &planes, bool modeset, void *userData,
                uint32_t modeBlobId, render::SyncFence *releaseFence, bool secure = false,
                std::optional<bool> timingHint = std::nullopt,
                const std::function<bool()> &stillValid = {},
                const std::function<void()> &aboutToCommit = {});

    bool disable();

    // Native KMS property availability, not a selectable adaptive refresh
    // mode or proof of what the panel actually does.
    bool vrrKmsCapable() const;
    std::optional<bool> acceptedVrrHint() const { return m_acceptedVrrHint; }

    // Our hardware cursor uses the legacy cursor calls, so a modeset leaves
    // that plane alone.
    void setHardwareCursor(bool owned);

    // Through its CTM, or a gamma LUT where it has no CTM; cursor plane
    // included.
    bool supportsColorTransform() const;

    // Returns whether the next commit changes; a CRTC that cannot take it stays
    // untinted.
    bool setColorTransform(const render::ColorTransform &transform);

    // Cached on the buffer; zero when this device cannot scan it out.
    uint32_t framebufferFor(render::ScanoutBuffer &buffer, uint32_t *format, uint64_t *modifier);

    uint64_t testFailures() const { return m_testFailures; }

    uint64_t importFailures() const { return m_importFailures; }

private:
    friend class DrmOutput;

    // Zero unsets a property, as the identity does.
    struct ColorPipeline {
        render::ColorTransform transform;
        uint32_t ctmBlob = 0;
        uint32_t gammaBlob = 0;
    };

    AtomicRequest buildRequest(const std::vector<PlaneContent> &planes, bool modeset,
                               uint32_t modeBlobId, bool off, bool secure = false,
                               bool previousVrrHint = false,
                               std::optional<bool> timingHint = std::nullopt) const;
    // Blocking modesets establish fixed refresh. Remember the hint for
    // compensation of an already-owned route, never a probed former master.
    void recordFixedRefresh();
    void destroyBlobs(const ColorPipeline &color);
    std::vector<const DrmPlane *> allPlanes() const;
    void addPlaneProperties(AtomicRequest &request, const DrmPlane &plane,
                            const PlaneContent &content, bool off) const;
    const DrmPlane *planeById(uint32_t id) const;
    bool validPlaneSet(const PlaneSet &set) const;
    std::optional<PlaneContent> resolveCandidate(const scene::OverlayCandidate &candidate, PlaneRole role);

    CommitResult commitPlanes(const std::vector<PlaneContent> &planes, bool modeset,
                              void *userData, uint32_t modeBlobId, render::SyncFence *releaseFence,
                              bool secure, std::optional<bool> timingHint,
                              const std::function<bool()> &stillValid,
                              const std::function<void()> &aboutToCommit, bool exact);

    DrmDeviceApi *m_device = nullptr;
    Config m_config;
    const DrmPlane *m_primaryPlane = nullptr;
    std::vector<const DrmPlane *> m_overlayPlanes;
    std::vector<const DrmPlane *> m_cursorPlanes;
    bool m_hardwareCursor = false;
    // Planes left out of the next commit are disabled explicitly.
    std::vector<uint32_t> m_activePlanes;
    ColorPipeline m_color;
    render::ColorTransform m_requestedColor;
    bool m_colorPending = false;
    bool m_colorRejected = false;
    std::optional<bool> m_acceptedVrrHint;
    uint64_t m_requestRevision = 0; // Invalidates a reentrant TEST_ONLY snapshot.
    bool m_inFrameCommit = false;
    uint64_t m_testFailures = 0;
    uint64_t m_importFailures = 0;
};

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_SCANOUT_CONTROLLER_H_
