// Copyright 2014 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/ozone/platform/drm/gpu/drm_overlay_plane.h
//           chromium/src/components/viz/service/display/
//               overlay_strategy_fullscreen.cc
//               overlay_strategy_single_on_top.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#ifndef CUTEFISH_SCENE_OVERLAY_CANDIDATE_H_
#define CUTEFISH_SCENE_OVERLAY_CANDIDATE_H_

#include <memory>
#include <optional>
#include <vector>


#include "render/presentation.h"
#include "render/scanout.h"
#include "render/sync_fence.h"
#include "base/geometry.h"
#include "base/weak_ptr.h"

namespace cutefish::scene {

class Node;
void removeOccludedPresentation(Node& root, const base::Rect& viewport,
                                render::PresentationSubmission& submission,
                                uint64_t nativeCursorNode = 0);

class SurfaceNode;

// Selection-time identity, deliberately not a native buffer owner. A live
// object can change its attachment, presentation, geometry or membership;
// a destroyed one must not look like an intentionally node-less candidate.
struct OverlayNodeWitness {
    uint64_t nodeId = 0;
    uint64_t revision = 0;
    uint64_t contentRevision = 0;
    uint64_t scanoutRevision = 0;
    uint64_t parentId = 0;
    uint64_t rootId = 0;
    base::Rect absoluteGeometry;

    static OverlayNodeWitness capture(const SurfaceNode &surface);

    bool current(const base::WeakPtr<SurfaceNode> &node,
                 const std::shared_ptr<render::ScanoutBuffer> &buffer,
                 const std::shared_ptr<render::PresentationContent> &presentation) const;
};

struct OverlayCandidate {
    OverlayCandidate() = default;
    OverlayCandidate(OverlayCandidate&&) noexcept = default;
    OverlayCandidate& operator=(OverlayCandidate&&) noexcept = default;

    bool isValid() const { return buffer != nullptr; }

    // Holding it keeps the wl_buffer alive while the plane references it.
    std::shared_ptr<render::ScanoutBuffer> buffer;

    // Handed to KMS as the plane's IN_FENCE_FD rather than waited on.
    render::SyncFence acquireFence;

    // Where the content lands on the output, in output pixels.
    base::Rect displayRect;

    // In buffer pixels; must match displayRect's size, as planes are never scaled.
    base::Rect sourceRect;

    // No blending needed. Only opaque content may take the primary plane.
    bool opaque = false;

    // 0 is the primary plane; overlays are above it in ascending order.
    int zOrder = 0;

    // A transient promotion may survive a reentrant test/paint callback,
    // but the scene node itself need not survive it.
    base::WeakPtr<SurfaceNode> node;
    OverlayNodeWitness nodeWitness;
    std::shared_ptr<render::PresentationContent> presentation;

    void captureNode(SurfaceNode &surface);
    bool nodeCurrent() const { return nodeWitness.current(node, buffer, presentation); }
};

// A timing-only selection observes the same live scene attachment as a
// candidate, but does not own a client buffer, fence, or plane lease.
class FullscreenTimingWitness {
public:
    explicit FullscreenTimingWitness(SurfaceNode &surface);
    bool current() const;

private:
    base::WeakPtr<SurfaceNode> m_node;
    OverlayNodeWitness m_witness;
    std::weak_ptr<render::ScanoutBuffer> m_buffer;
    std::weak_ptr<render::PresentationContent> m_presentation;
    bool m_hadPresentation;
};

struct OverlayPlan {
    OverlayPlan() = default;
    OverlayPlan(OverlayPlan&&) noexcept = default;
    OverlayPlan& operator=(OverlayPlan&&) noexcept = default;

    // Invalid when the scene is composited as usual, which is never an error.
    OverlayCandidate primary;

    // Z ascending, all above the primary plane.
    std::vector<OverlayCandidate> overlays;

    // Pure planner observation. No use after the owning render selection
    // starts its deliberate promotion mutations.
    std::optional<uint64_t> sceneMutation;
    bool current() const;

    // A scaled fullscreen buffer can drive adaptive timing after GPU
    // composition. It never grants permission to put that buffer on a plane.
    std::optional<FullscreenTimingWitness> scaledFullscreen;
    bool qualifiesForVrr() const
    {
        return overlays.empty() && (hasDirectScanout() || scaledFullscreen) && current();
    }

    bool hasDirectScanout() const { return primary.isValid(); }
    bool isEmpty() const { return !primary.isValid() && overlays.empty(); }
};

// Decides only what the scene permits; the display controller may still reject it.
// `outputBounds` is the output's own logical rectangle in scene coordinates, so
// that an output beside another one is planned for itself; empty means the
// whole scene, as `outputSize` at `outputScale` describes it. A nonzero
// `nativeCursorNode` is the exact system-cursor leaf included in the same
// output's native plane plan; rejected cursor plans must replan with zero.
OverlayPlan proposeOverlays(Node& root, const base::Size& outputSize, size_t maxOverlays,
                            double outputScale = 1, const base::Rect& outputBounds = {},
                            uint64_t nativeCursorNode = 0);

} // namespace cutefish::scene

#endif // CUTEFISH_SCENE_OVERLAY_CANDIDATE_H_
