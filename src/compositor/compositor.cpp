// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/display.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "compositor/compositor.h"

#include <algorithm>
#include <limits>
#include <new>

#include "compositor/commit_timing.h"
#include "compositor/dmabuf_buffer.h"
#include "compositor/shm_pool.h"
#include "compositor/surface.h"
#include "core/logging.h"
#include "scene/node.h"
#include "scene/surface_node.h"

namespace cutefish::compositor {

namespace {

// The centre of the last pixels inside: an even extent rounds toward the origin.
base::Point innerCenter(const base::Rect &rect)
{
    return {int((int64_t(rect.x()) * 2 + rect.width() - 1) / 2),
            int((int64_t(rect.y()) * 2 + rect.height() - 1) / 2)};
}

// Containment that is never true when either has neither width nor height.
bool containsNonNull(const base::Rect &outer, const base::Rect &inner)
{
    const auto null = [](const base::Rect &rect) {
        return rect.width() == 0 && rect.height() == 0;
    };
    return !null(outer) && !null(inner) && outer.contains(inner);
}

} // namespace

namespace {
constexpr int kCascadeStep = 40;
constexpr int kCascadeCount = 8;
} // namespace

Compositor::Compositor(scene::Node *surfaceContainer)
    : m_surfaceContainer(surfaceContainer)
{
}

Compositor::~Compositor() = default;

bool Compositor::initializeCommitTiming()
{
    if (m_commitTiming)
        return m_commitTiming->available();
    try {
        return initializeCommitTiming(std::make_unique<CommitTiming>(*this));
    } catch (const std::bad_alloc &) {
        return false;
    }
}

bool Compositor::initializeCommitTiming(std::unique_ptr<CommitTiming> timing)
{
    if (m_commitTiming)
        return m_commitTiming->available();
    if (!timing || !timing->initialize())
        return false;
    m_commitTiming = std::move(timing);
    return true;
}

bool Compositor::commitTimingAvailable() const
{
    return m_commitTiming && m_commitTiming->available();
}

void Compositor::reportCommitTimingFailure()
{
    commitTimingUnavailable();
    // The signal may cause resources to be destroyed, so use the existing
    // lifetime snapshot rather than retaining pointers or iterators.
    for (const auto &alive : snapshotSurfaces()) {
        if (*alive && (*alive)->hasCommitTimingConstraints())
            commitTimingFailed(*alive);
    }
}

std::unique_ptr<Surface> Compositor::createSurface()
{
    return std::make_unique<Surface>(this);
}

std::shared_ptr<ShmPool> Compositor::createShmPool(int fd, int32_t size)
{
    return ShmPool::create(fd, size);
}

std::shared_ptr<Buffer> Compositor::createDmaBufBuffer(render::DmaBufAttributes attributes)
{
    return DmaBufBuffer::create(m_dmaBufDevice, std::move(attributes));
}

scene::SurfaceNode *Compositor::createSurfaceNode(Surface *surface)
{
    m_surfaces.push_back(surface);
    CF_DEBUG(cfCompositor) << "Surface created; total" << m_surfaces.size();

    if (!m_surfaceContainer)
        return nullptr;

    const int step = (m_placementIndex++ % kCascadeCount) * kCascadeStep;
    auto *node = static_cast<scene::SurfaceNode *>(m_surfaceContainer->addChild(
            std::make_unique<scene::SurfaceNode>("surface")));
    node->setPosition(base::Point(step, step));
    surface->setPosition(base::Point(step, step));
    m_surfaceByNode.emplace(node, surface);
    return node;
}

Surface *Compositor::surfaceForNode(const scene::Node *node) const
{
    const auto found = m_surfaceByNode.find(node);
    return found == m_surfaceByNode.end() ? nullptr : found->second;
}

void Compositor::surfaceDestroyed(Surface *surface)
{
    m_fifoSurfaces.erase(surface);
    if (m_commitTiming)
        m_commitTiming->forget(*surface);
    m_surfaceByNode.erase(surface->node());
    m_surfaces.erase(std::remove(m_surfaces.begin(), m_surfaces.end(), surface), m_surfaces.end());
    CF_DEBUG(cfCompositor) << "Surface destroyed; total" << m_surfaces.size();
    scheduleRepaint();
}

void Compositor::updateTextures(render::Renderer &renderer)
{
    if (m_contentProducer)
        m_contentProducer->produceContent(renderer);
    for (Surface *surface : m_surfaces)
        surface->updateTexture(renderer);
}

bool Compositor::prepareScanoutMetadata()
{
    const auto producerIdle = [&] { return !m_contentProducer || m_contentProducer->canSkipProduction(); };
    if (!producerIdle())
        return false;
    const auto surfaces = snapshotSurfaces();
    for (const auto &alive : surfaces)
        if (*alive && !(*alive)->canPrepareScanoutMetadata())
            return false;
    for (const auto &alive : surfaces)
        if (*alive && !(*alive)->prepareScanoutMetadata())
            return false;
    // No hidden SHM copy, shell production, or newer dirty attachment may
    // silently become part of the frame selected from these metadata.
    return producerIdle() && std::none_of(m_surfaces.begin(), m_surfaces.end(), [](const Surface *surface) {
        return surface->m_node && surface->m_textureDirty;
    });
}

void Compositor::frameSubmitted(uint64_t generation)
{
    for (Surface *surface : m_surfaces)
        surface->frameSubmitted(generation);
}

void Compositor::frameSubmittedForOutput(const base::Rect &viewport, uint64_t generation)
{
    for (Surface *surface : m_surfaces) {
        const auto *node = surface->node();
        if (node && node->absoluteGeometry().intersects(viewport))
            surface->frameSubmitted(generation);
    }
}

void Compositor::abandonUnsubmittedPresentation(const base::Rect &viewport,
                                                const render::PresentationSubmission &submission)
{
    // Discarding runs client callbacks, which may destroy any surface.
    for (const auto &token : snapshotSurfaces()) {
        Surface *surface = *token;
        const scene::Node *node = surface ? surface->node() : nullptr;
        if (!node)
            continue;
        const base::Rect bounds = node->absoluteGeometry();
        const bool elsewhere = std::any_of(
                m_outputViews.begin(), m_outputViews.end(), [&](const OutputView &output) {
                    return output.bounds.intersects(bounds);
                });
        if (node->isEffectivelyVisible() && !containsNonNull(viewport, bounds) && elsewhere)
            continue;
        surface->abandonUnsubmittedPresentation(submission);
    }
}

std::vector<std::shared_ptr<Surface *>> Compositor::snapshotSurfaces() const
{
    std::vector<std::shared_ptr<Surface *>> snapshot;
    snapshot.reserve(m_surfaces.size());
    for (Surface *surface : m_surfaces)
        snapshot.push_back(surface->lifetimeToken());
    return snapshot;
}

void Compositor::frameDiscarded(uint64_t generation)
{
    const auto snapshot = snapshotSurfaces();
    outputDiscarded(generation);
    for (const auto &token : snapshot)
        if (*token)
            (*token)->frameDiscarded(generation);
}

void Compositor::frameDrawn(uint32_t timeMs, uint64_t generation)
{
    // Completion may destroy any surface or construct a replacement at its address.
    for (const auto &token : snapshotSurfaces())
        if (*token)
            (*token)->frameDrawn(timeMs, generation);
}

void Compositor::setOutputScale(OutputScale scale)
{
    if (scale == m_outputScale)
        return;
    m_outputScale = scale;
    outputScaleChanged();
    refreshOutputScales();
    scheduleRepaint();
}

void Compositor::setOutputViews(std::vector<OutputView> outputs)
{
    if (m_outputViews == outputs)
        return;
    m_outputViews = std::move(outputs);
    outputViewsChanged();
    refreshOutputScales();
    scheduleRepaint();
}

void Compositor::refreshOutputScales()
{
    for (const auto &token : snapshotSurfaces()) {
        if (*token)
            (*token)->notifyOutputScaleChanged();
    }
}

std::vector<std::shared_ptr<Surface *>> Compositor::takeMovedSurfaces()
{
    std::vector<std::shared_ptr<Surface *>> moved;
    for (Surface *surface : m_surfaces) {
        if (surface->updatePlacement())
            moved.push_back(surface->lifetimeToken());
    }
    return moved;
}

void Compositor::setFifoBarrierActive(Surface *surface, bool active)
{
    if (active)
        m_fifoSurfaces.insert(surface);
    else
        m_fifoSurfaces.erase(surface);
}

std::vector<std::shared_ptr<Surface *>> Compositor::snapshotFifoSurfaces() const
{
    std::vector<std::shared_ptr<Surface *>> snapshot;
    snapshot.reserve(m_fifoSurfaces.size());
    for (Surface *surface : m_fifoSurfaces)
        snapshot.push_back(surface->lifetimeToken());
    return snapshot;
}

void Compositor::setFifoPacingOutputs(std::vector<FifoPacingOutput> outputs)
{
    m_fifoPacingOutputs = std::move(outputs);
    m_fifoPacingPaused = false;
    // The production bridge publishes only destinations with a confirmed
    // fixed native clock. Never infer support from global geometry or a timer.
    if (!m_fifoPacingProven
        && std::any_of(m_fifoPacingOutputs.begin(), m_fifoPacingOutputs.end(), [](const auto &out) {
               return out.active && !out.id.empty() && !out.bounds.isEmpty();
           })) {
        m_fifoPacingProven = true;
        fifoPacingProven();
    }
    for (const auto &token : snapshotFifoSurfaces())
        if (*token)
            (*token)->reconcileFifoPacer();
}

std::optional<std::string> Compositor::fifoPacerFor(const Surface *surface) const
{
    if (m_fifoPacingPaused)
        return std::nullopt;
    const auto *node = surface ? surface->node() : nullptr;
    if (!node || !m_surfaceContainer || !surface->isMapped() || !node->isEffectivelyVisible())
        return std::nullopt;
    // A bare wl_surface, detached input-method popup or cursor is not on the
    // scene just because its node's private geometry happens to intersect it.
    const auto rootOf = [](const scene::Node *item) {
        while (item->parent())
            item = item->parent();
        return item;
    };
    if (rootOf(node) != rootOf(m_surfaceContainer))
        return std::nullopt;
    // A failed upload is explicitly exempt as content that will not be
    // updated. Do not treat an old texture or consumed failed storage as the
    // selected image of the current commit. A pending upload must first draw.
    if (!surface->m_textureDirty && (!surface->m_hasPreparedAttachment || !node->texture()))
        return std::nullopt;
    const base::Rect bounds = node->absoluteGeometry();
    std::optional<std::string> selected;
    int64_t area = 0;
    for (const auto &output : m_fifoPacingOutputs) {
        if (!output.active || output.id.empty())
            continue;
        const base::Rect part = bounds.intersected(output.bounds);
        const int64_t overlap = int64_t(part.width()) * part.height();
        if (part.isEmpty() || overlap <= 0)
            continue;
        if (!selected || overlap > area || (overlap == area && output.id < *selected)) {
            selected = output.id;
            area = overlap;
        }
    }
    return selected;
}

bool Compositor::needsFifoOpportunity(const std::string &output) const
{
    return !m_fifoPacingPaused && std::any_of(m_fifoSurfaces.begin(), m_fifoSurfaces.end(), [&](const Surface *surface) {
        return surface->m_fifoBarrier.needsOpportunity(output)
                && fifoPacerFor(surface) == output;
    });
}

Compositor::FifoOpportunity Compositor::captureFifoOpportunity(const std::string &output,
                                                               uint64_t generation,
                                                               FifoOpportunityKind kind)
{
    FifoOpportunity opportunity;
    opportunity.output = output;
    opportunity.generation = generation;
    if (m_fifoPacingPaused)
        return opportunity;
    for (const auto &alive : snapshotFifoSurfaces()) {
        if (!*alive)
            continue;
        auto *surface = *alive;
        surface->reconcileFifoPacer();
        // An image latch needs preparation to have consumed the attachment.
        // An idle latch cannot stand in for an upload or pending presentation.
        // The display adapter must additionally reject idle during capture,
        // forced modesets or scene damage and certify the actual deadline.
        if (surface->m_textureDirty
            || (kind == FifoOpportunityKind::Idle
                && surface->frameDemand() == render::FrameDemand::Draw))
            continue;
        if (auto ticket = surface->m_fifoBarrier.capture(output, generation))
            opportunity.participants.push_back({alive, std::move(*ticket)});
    }
    return opportunity;
}

void Compositor::completeFifoOpportunity(FifoOpportunity &opportunity,
                                         const std::string &output, uint64_t generation,
                                         bool latched)
{
    if (opportunity.settled || opportunity.output != output || opportunity.generation != generation)
        return;
    opportunity.settled = true;
    // A discarded generation is terminal, even if a stale success arrives.
    auto participants = std::exchange(opportunity.participants, {});
    if (!latched || m_fifoPacingPaused)
        return;
    for (const auto &participant : participants) {
        if (auto *surface = *participant.surface) {
            surface->reconcileFifoPacer();
            surface->completeFifoLatch(participant.ticket, output, generation);
        }
    }
}

render::FrameDemand Compositor::frameDemand(const base::Rect &viewport) const
{
    if (m_contentProducer && m_contentProducer->hasPendingContent(viewport))
        return render::FrameDemand::Draw;
    auto demand = render::FrameDemand::None;
    for (const Surface *surface : m_surfaces) {
        const auto *node = surface->node();
        if (!node || !node->absoluteGeometry().intersects(viewport))
            continue;
        switch (surface->frameDemand()) {
        case render::FrameDemand::Draw:
        case render::FrameDemand::CursorOnly:
        case render::FrameDemand::CursorOnlyWithCallbacks:
            // Cursor-only is an output plan, never a Surface's demand.
            return render::FrameDemand::Draw;
        case render::FrameDemand::CallbacksOnly:
            demand = render::FrameDemand::CallbacksOnly;
            break;
        case render::FrameDemand::None:
            break;
        }
    }
    return demand;
}

void Compositor::finishIdleFrameCallbacks(const base::Rect &viewport, uint32_t timeMs, uint64_t token)
{
    // Freeze this slot's batches before invoking anything: a callback may
    // commit again, destroy a neighbour, or create one at its old address.
    std::vector<std::shared_ptr<Surface *>> eligible;
    for (Surface *surface : m_surfaces) {
        const auto *node = surface->node();
        if (node && node->absoluteGeometry().intersects(viewport)
            && surface->frameDemand() == render::FrameDemand::CallbacksOnly) {
            eligible.push_back(surface->lifetimeToken());
            surface->frameSubmitted(token);
        }
    }
    for (const auto &alive : eligible)
        if (*alive)
            (*alive)->frameDrawn(timeMs, token);
}

uint32_t Compositor::preferredScaleFor(const Surface *surface) const
{
    if (!surface || m_outputViews.empty() || !surface->node())
        return m_outputScale.numerator();
    uint32_t result = 0;
    const base::Rect geometry = surface->node()->absoluteGeometry();
    for (const OutputView &output : m_outputViews) {
        if (geometry.intersects(output.bounds))
            result = std::max(result, output.scale.numerator());
    }
    if (result)
        return result;
    // Unmapped and displaced surfaces still need a current output density.
    const OutputView *nearest = nullptr;
    int64_t distance = std::numeric_limits<int64_t>::max();
    const base::Point position = innerCenter(geometry);
    for (const OutputView &output : m_outputViews) {
        if (output.bounds.isEmpty())
            continue;
        const int64_t dx = int64_t(position.x())
                - std::clamp(position.x(), output.bounds.left(), output.bounds.right() - 1);
        const int64_t dy = int64_t(position.y())
                - std::clamp(position.y(), output.bounds.top(), output.bounds.bottom() - 1);
        const int64_t candidate = std::abs(dx) + std::abs(dy);
        if (candidate < distance) {
            distance = candidate;
            nearest = &output;
        }
    }
    return nearest ? nearest->scale.numerator() : m_outputScale.numerator();
}

void Compositor::scheduleRepaint(bool decoration)
{
    repaintNeeded(decoration);
}

} // namespace cutefish::compositor
