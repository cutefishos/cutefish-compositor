// Copyright 2014 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/ozone/platform/drm/gpu/drm_overlay_plane.cc
//           chromium/src/components/viz/service/display/
//               overlay_strategy_fullscreen.cc
//               overlay_strategy_single_on_top.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "scene/overlay_candidate.h"

#include <algorithm>
#include <cmath>
#include <optional>

#include "render/damage.h"
#include "scene/node.h"
#include "scene/surface_node.h"
#include "scene/window_animation.h"
#include "base/region.h"
#include "ui/geometry_conversions.h"

namespace cutefish::scene {

namespace {

uint64_t sceneRootId(const SurfaceNode &surface)
{
    const Node *root = &surface;
    while (root->parent())
        root = root->parent();
    return root->damageId();
}

} // namespace

OverlayNodeWitness OverlayNodeWitness::capture(const SurfaceNode &surface)
{
    return {surface.damageId(), surface.revision(), surface.contentRevision(),
            surface.scanoutRevision(), surface.parent() ? surface.parent()->damageId() : 0,
            sceneRootId(surface), surface.absoluteGeometry()};
}

void OverlayCandidate::captureNode(SurfaceNode &surface)
{
    node = surface.weakPtr();
    nodeWitness = OverlayNodeWitness::capture(surface);
    presentation = surface.presentationContent();
}

bool OverlayNodeWitness::current(const base::WeakPtr<SurfaceNode> &node,
                                  const std::shared_ptr<render::ScanoutBuffer> &buffer,
                                  const std::shared_ptr<render::PresentationContent> &presentation) const
{
    if (!nodeId)
        return !node; // Deliberately node-less (e.g. compositor/test-owned image).
    const auto *surface = node.get();
    return surface && surface->damageId() == nodeId && surface->revision() == revision
            && surface->contentRevision() == contentRevision && surface->scanoutRevision() == scanoutRevision
            && surface->scanoutBuffer() == buffer && surface->presentationContent() == presentation
            && surface->isEffectivelyVisible() && surface->absoluteGeometry() == absoluteGeometry
            && (surface->parent() ? surface->parent()->damageId() : 0) == parentId
            && sceneRootId(*surface) == rootId;
}

FullscreenTimingWitness::FullscreenTimingWitness(SurfaceNode &surface)
    : m_node(surface.weakPtr())
    , m_witness(OverlayNodeWitness::capture(surface))
    , m_buffer(surface.scanoutBuffer())
    , m_presentation(surface.presentationContent())
    , m_hadPresentation(bool(surface.presentationContent()))
{
}

bool FullscreenTimingWitness::current() const
{
    const auto buffer = m_buffer.lock();
    const auto presentation = m_presentation.lock();
    return buffer && (!m_hadPresentation || presentation)
            && m_witness.current(m_node, buffer, presentation);
}

bool OverlayPlan::current() const
{
    return (!sceneMutation || *sceneMutation == Node::mutations())
            && (!primary.isValid() || primary.nodeCurrent())
            && (!scaledFullscreen || scaledFullscreen->current())
            && std::ranges::all_of(overlays, [](const auto &candidate) { return candidate.nodeCurrent(); });
}

namespace {

// Animations advance and retire only in the render path. Promoting the other
// output is not enough to guarantee progress: the animation's output may be
// blanked or entirely occluded, or the animation may no longer have an output.
// Keep the conservative scene-wide guard until animations own their clock.
bool hasAnimation(const Node &node)
{
    if (!node.isVisible() && !node.paintsWhenHidden())
        return false;
    if (const auto *animation = dynamic_cast<const WindowAnimation *>(&node);
        animation && animation->paintsSubtree())
        return true;
    return std::any_of(node.children().begin(), node.children().end(), [](const Node *child) {
        return hasAnimation(*child);
    });
}

// A blur reads the buffers under its capture coverage, so no overlay inside it may leave composition.
void collectBlurSamples(const Node &node, const base::Rect &outputRect,
                        std::vector<base::Rect> &samples)
{
    if (!node.isVisible())
        return;
    if (const auto *surface = dynamic_cast<const SurfaceNode *>(&node)) {
        const base::Rect absolute = node.absoluteGeometry();
        const base::Point position = node.absolutePosition();
        const auto add = [&](const base::Rect &rect) {
            const base::Rect visible = rect.intersected(absolute).intersected(outputRect);
            if (visible.isEmpty())
                return;
            // Match BackdropFilter::draw's edge-clamped capture coverage.
            constexpr int halo = render::kBackdropBlurSupport + 2;
            base::Rect coverage = visible.adjusted(-halo, -halo, halo, halo);
            coverage.moveLeft(std::clamp(coverage.left(), outputRect.left(),
                                         std::max(outputRect.left(),
                                                  outputRect.right() - coverage.width())));
            coverage.moveTop(std::clamp(coverage.top(), outputRect.top(),
                                        std::max(outputRect.top(),
                                                 outputRect.bottom() - coverage.height())));
            samples.push_back(coverage.intersected(outputRect));
        };
        if (surface->readsBackgroundBlur()) {
            add(surface->backgroundBlurRect().translated(position).united(
                    ui::toBase(surface->backgroundBlurShape().boundingRect())
                            .translated(position)
                            .toEnclosingRect()));
        }
        if (surface->readsSubsurfaceBlur())
            add(surface->subsurfaceBlurRect().translated(position));
        if (surface->readsContentGlass())
            add(surface->contentGlassRect().translated(position));
    }
    for (const Node *child : node.children())
        collectBlurSamples(*child, outputRect, samples);
}

struct SceneItem {
    base::Rect bounds;
    bool opaque = false;
    // Non-null when the item is one client buffer a plane could show directly.
    SurfaceNode *surface = nullptr;
    std::shared_ptr<render::PresentationContent> presentation;
};

void flatten(Node &node, const base::Rect &outputRect, std::vector<SceneItem> &items,
             uint64_t nativeCursorNode)
{
    if (node.isNativeCursorExcluded(nativeCursorNode)
        || (!node.isVisible() && !node.paintsWhenHidden()))
        return;

    const base::Rect bounds = node.absolutePaintBounds().intersected(outputRect);

    if (node.paintsSubtree()) {
        if (!bounds.isEmpty())
            items.push_back(SceneItem {bounds, false, nullptr});
        return;
    }

    const auto appendSelf = [&] {
        const Node::Content content = node.content();
        if (content == Node::Content::None || bounds.isEmpty())
            return;
        SceneItem item;
        item.bounds = bounds;
        item.opaque = content == Node::Content::Opaque;
        if (auto *surface = dynamic_cast<SurfaceNode *>(&node))
            item.presentation = surface->presentationContent();
        if (bounds == node.absoluteGeometry())
            item.surface = dynamic_cast<SurfaceNode *>(&node);
        if (item.surface && !item.surface->scanoutBuffer())
            item.surface = nullptr;
        items.push_back(std::move(item));
    };

    // Must match Node::render: the children below the parent, the parent, then the rest.
    const auto &children = node.children();
    const size_t split = std::min(node.childrenBelowParent(), children.size());

    for (size_t i = 0; i < split; ++i)
        flatten(*children[i], outputRect, items, nativeCursorNode);
    appendSelf();
    for (size_t i = split; i < children.size(); ++i)
        flatten(*children[i], outputRect, items, nativeCursorNode);
}

bool canPresentWholeBuffer(const SurfaceNode &surface)
{
    // Both fullscreen timing and plane promotion require the unmodified
    // client image, not effects the compositor must draw over or around it.
    // A fullscreen primary bypasses blur-sample collection. Use presence,
    // not reads*Blur(): an opaque replacement (e.g. power saver) is still
    // compositor work, and a configured visible content-glass lens may
    // need to be rendered when the backdrop policy changes.
    if (surface.hasBackgroundBlur() || surface.hasSubsurfaceBlur()
        || !surface.contentGlassRect().isEmpty())
        return false;
    const render::ScanoutBuffer *buffer = surface.scanoutBuffer().get();
    return buffer && !surface.hasContentShape() && surface.alpha() == 1.0f
            && surface.textureMapping().isIdentity() && !buffer->scanoutAttributes().yInvert
            && !buffer->scanoutAttributes().size.isEmpty();
}

bool canScanoutUnscaled(const SurfaceNode &surface, const base::Size &pixels)
{
    return canPresentWholeBuffer(surface) && surface.scanoutBuffer()->scanoutAttributes().size == pixels;
}

// Plane rectangles are in the output's own pixels, so scene coordinates are
// taken from the output's origin first.
base::Rect outputLocal(const base::Rect &logicalBounds, const base::Point &origin)
{
    return base::Rect(logicalBounds.topLeft() - origin, logicalBounds.size());
}

std::optional<base::Rect> overlayDisplayRect(const base::Rect &logicalBounds,
                                             const base::Size &outputPixels, double outputScale,
                                             const base::Point &origin)
{
    base::Rect displayRect = outputLocal(logicalBounds, origin);
    if (outputScale != 1.0) {
        const int left = int(std::lround(displayRect.left() * outputScale));
        const int top = int(std::lround(displayRect.top() * outputScale));
        const int width = int(std::lround(displayRect.width() * outputScale));
        const int height = int(std::lround(displayRect.height() * outputScale));
        displayRect = base::Rect(base::Point(left, top), base::Size(width, height));
    }
    if (displayRect.isEmpty() || !base::Rect(base::Point(), outputPixels).contains(displayRect))
        return std::nullopt;
    return displayRect;
}

// Composition draws content either over every device pixel its edges touch
// (Renderer::pixelsAround) or at native density from a rounded origin and a
// rounded size (EglRenderer::alignTextureDraw), so content above an overlay
// can reach into its edge pixels either way.
base::Rect devicePixelsAround(const base::Rect &logicalBounds, double outputScale,
                              const base::Point &origin)
{
    constexpr double kEpsilon = 0.01;
    const base::Rect local = outputLocal(logicalBounds, origin);
    const auto farEdge = [&](int start, int extent) {
        return std::max(int(std::ceil((start + extent) * outputScale - kEpsilon)),
                        int(std::lround(start * outputScale) + std::lround(extent * outputScale)));
    };
    return base::Rect::fromEdges(int(std::floor(local.left() * outputScale + kEpsilon)),
                                 int(std::floor(local.top() * outputScale + kEpsilon)),
                                 farEdge(local.left(), local.width()),
                                 farEdge(local.top(), local.height()));
}

OverlayCandidate makeCandidate(SurfaceNode &surface, const base::Rect &bounds, bool opaque, int zOrder)
{
    OverlayCandidate candidate;
    candidate.buffer = surface.scanoutBuffer();
    candidate.acquireFence = surface.acquireFence().duplicate();
    if (surface.acquireFence().isValid() && !candidate.acquireFence.isValid())
        return {};
    candidate.displayRect = bounds;
    candidate.sourceRect = base::Rect(base::Point(0, 0), candidate.buffer->scanoutAttributes().size);
    candidate.opaque = opaque;
    candidate.zOrder = zOrder;
    candidate.captureNode(surface);
    return candidate;
}

// `outputRect` is in logical coordinates and `outputPixels` is the mode.
bool proposeFullscreen(std::vector<SceneItem> &items, const base::Rect &outputRect,
                       const base::Size &outputPixels, OverlayPlan &plan)
{
    if (items.empty())
        return false;

    SceneItem &top = items.back();
    if (!top.surface || !top.opaque || top.bounds != outputRect)
        return false;
    if (!canPresentWholeBuffer(*top.surface))
        return false;
    if (top.surface->scanoutBuffer()->scanoutAttributes().size != outputPixels) {
        plan.scaledFullscreen.emplace(*top.surface);
        return false;
    }

    plan.primary = makeCandidate(*top.surface, base::Rect(base::Point(), outputPixels), true, 0);
    return plan.primary.isValid();
}

void proposeSingleOnTop(std::vector<SceneItem> &items, const std::vector<base::Rect> &blurSamples,
                        const base::Size &outputPixels, double outputScale, size_t maxOverlays,
                        const base::Point &origin, OverlayPlan &plan)
{
    if (maxOverlays == 0)
        return;

    struct PromotedItem {
        size_t sceneIndex;
        OverlayCandidate candidate;
    };
    std::vector<PromotedItem> promoted;
    // Only the selection priority changes with a content type hint. In
    // each pass, a candidate must still be topmost at every pixel it covers.
    // Avoid sorting or importing all surfaces when there are few planes.
    for (const bool media : {true, false}) {
        for (size_t i = items.size(); i-- > 0 && promoted.size() < maxOverlays;) {
            SceneItem &item = items[i];
            if (!item.surface || !item.opaque || item.surface->prefersMediaOverlay() != media)
                continue;
            const auto displayRect = overlayDisplayRect(item.bounds, outputPixels, outputScale, origin);
            if (!displayRect || !canScanoutUnscaled(*item.surface, displayRect->size()))
                continue;

            bool occluded = false;
            for (size_t above = i + 1; above < items.size() && !occluded; ++above)
                occluded = devicePixelsAround(items[above].bounds, outputScale, origin)
                                   .intersects(*displayRect);
            for (const base::Rect &sample : blurSamples)
                occluded = occluded || sample.intersects(item.bounds);
            if (occluded)
                continue;

            auto candidate = makeCandidate(*item.surface, *displayRect, item.opaque, 0);
            if (candidate.isValid())
                promoted.push_back({i, std::move(candidate)});
        }
    }

    // A preference never changes stacking: restore the paint order for KMS.
    std::sort(promoted.begin(), promoted.end(), [](const auto &a, const auto &b) {
        return a.sceneIndex < b.sceneIndex;
    });
    int zOrder = 1;
    for (auto &entry : promoted) {
        entry.candidate.zOrder = zOrder++;
        plan.overlays.push_back(std::move(entry.candidate));
    }
}

} // namespace

void removeOccludedPresentation(Node &root, const base::Rect &viewport,
                                render::PresentationSubmission &submission,
                                uint64_t nativeCursorNode)
{
    std::vector<SceneItem> items;
    flatten(root, viewport, items, nativeCursorNode);
    base::Region covered;
    for (auto it = items.rbegin(); it != items.rend(); ++it) {
        if ((base::Region(it->bounds) - covered).isEmpty())
            submission.remove(it->presentation);
        if (it->opaque)
            covered += it->bounds;
    }
}

OverlayPlan proposeOverlays(Node &root, const base::Size &outputSize, size_t maxOverlays,
                            double outputScale, const base::Rect &outputBounds,
                            uint64_t nativeCursorNode)
{
    OverlayPlan plan;
    plan.sceneMutation = Node::mutations();
    if (outputSize.isEmpty() || outputScale <= 0)
        return plan;

    // Without bounds of its own the output is the whole scene, as its size at
    // this scale describes it.
    const base::Rect outputRect = outputBounds.isEmpty()
            ? base::Rect(base::Point(0, 0),
                         base::Size(int(std::ceil(outputSize.width() / outputScale)),
                                    int(std::ceil(outputSize.height() / outputScale))))
            : outputBounds;
    if (outputRect.isEmpty() || hasAnimation(root))
        return plan;

    std::vector<SceneItem> items;
    flatten(root, outputRect, items, nativeCursorNode);

    if (proposeFullscreen(items, outputRect, outputSize, plan))
        return plan;

    std::vector<base::Rect> blurSamples;
    collectBlurSamples(root, outputRect, blurSamples);
    proposeSingleOnTop(items, blurSamples, outputSize, outputScale, maxOverlays,
                       outputRect.topLeft(), plan);
    return plan;
}

} // namespace cutefish::scene
