// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/surface.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "compositor/surface.h"

#include <poll.h>
#include <sys/epoll.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>

#include "base/event_loop.h"
#include "compositor/compositor.h"
#include "compositor/sub_surface.h"
#include "compositor/surface_observer.h"
#include "core/client_work.h"
#include "core/logging.h"
#include "core/main_loop.h"
#include "core/scoped_fd.h"
#include "render/drm_syncobj.h"
#include "render/renderer.h"
#include "scene/surface_node.h"

namespace cutefish::compositor {

namespace {

bool transformSwapsAxes(Transform transform)
{
    switch (transform) {
    case Transform::Rotate90:
    case Transform::Rotate270:
    case Transform::FlippedRotate90:
    case Transform::FlippedRotate270:
        return true;
    default:
        return false;
    }
}

// SkRegion cannot represent an extent reaching INT32_MAX, which clients send to
// mean "all of it".
base::Rect clampDamage(const base::Rect &rect)
{
    constexpr int kMax = 0x7FFFFFFE;
    base::Rect result = rect;
    if (result.width() == 0x7FFFFFFF)
        result.setWidth(kMax);
    if (result.height() == 0x7FFFFFFF)
        result.setHeight(kMax);
    return result.intersected(base::Rect(-kMax / 2, -kMax / 2, kMax, kMax));
}

// The size of a surface without a buffer.
constexpr base::Size kNoSize(-1, -1);

// So that the common case never walks a tree.
size_t s_heldCommits = 0;
size_t s_timedHeldCommits = 0;
uint64_t s_commitSequence = 0;

// The watch may remove itself from its own callback, so the id is shared with
// it.
class FenceWatch
{
public:
    FenceWatch() = default;
    FenceWatch(FenceWatch &&) = default;
    FenceWatch &operator=(FenceWatch &&) = default;
    ~FenceWatch() { stop(); }

    void start(int fd, std::function<void()> ready)
    {
        stop();
        base::EventLoop *loop = core::mainLoop();
        m_id = std::make_shared<int>(0);
        *m_id = loop->watch(fd, EPOLLIN, [loop, id = m_id, ready = std::move(ready)](uint32_t) {
            // Level-triggered: a signalled fence behind an older commit would
            // fire on every iteration.
            loop->unwatch(std::exchange(*id, 0));
            core::ClientWorkScope clientWork;
            ready();
        });
    }

    void stop()
    {
        if (m_id && *m_id)
            core::mainLoop()->unwatch(std::exchange(*m_id, 0));
    }

private:
    std::shared_ptr<int> m_id;
};

// Edges inclusive, and never true when either rectangle has no width or no
// height.
bool rectFContains(const base::Rect &outer, const ui::RectF &inner)
{
    if (outer.width() == 0 || outer.height() == 0 || inner.width == 0 || inner.height == 0)
        return false;
    return inner.x >= outer.x() && inner.right() <= outer.right() && inner.y >= outer.y()
            && inner.bottom() <= outer.bottom();
}

} // namespace

// Taken out of pending state when the client sends it, so later requests cannot
// leak into a commit that waits.
struct Surface::CommitRequest {
    struct Fence {
        // Readable once signalled: a sync_file or a syncobj eventfd.
        ScopedFd fd;
        FenceWatch watch;
    };

    CommitRequest() = default;
    CommitRequest(const CommitRequest &) = delete;
    CommitRequest &operator=(const CommitRequest &) = delete;

    // What a dropped commit still owes the client.
    ~CommitRequest()
    {
        for (const FrameCallback &callback : state.frameCallbacks)
            callback(std::nullopt);
        if (state.release)
            state.release->signal(render::SyncFence());
        if (buffer)
            buffer->onDetach(true);
    }

    void addFence(ScopedFd fd)
    {
        if (fd.isValid())
            fences.push_back(Fence {std::move(fd), {}});
    }

    bool isReady()
    {
        std::erase_if(fences, [](const Fence &fence) {
            // An error or a hangup never turns into a signal; waiting on would
            // hold the surface for good.
            pollfd readable = {fence.fd.get(), POLLIN, 0};
            return ::poll(&readable, 1, 0) > 0;
        });
        return fences.empty();
    }

    uint64_t sequence = 0;
    ExtendedState state;
    // Keeps the contents alive if the client destroys its wl_buffer while the
    // commit waits.
    std::shared_ptr<Buffer> buffer;
    bool attachedBuffer = false;
    bool explicitSyncBuffer = false;
    std::shared_ptr<render::PresentationContent> presentation;
    SubSurfaceList subSurfaces;
    std::vector<std::pair<SurfaceObserver *, std::function<void()>>> roleState;
    std::vector<Fence> fences;
    bool held = false;
    // wl_subsurface.set_sync or set_desync, which changes the mode rather
    // than commits.
    std::optional<bool> commitBehavior;
};

uint32_t Surface::preferredScale() const
{
    return m_compositor ? m_compositor->preferredScaleFor(this) : 120;
}

void Surface::notifyOutputScaleChanged()
{
    const auto observers = m_observers;
    const auto alive = lifetimeToken();
    for (auto *observer : observers) {
        if (!*alive)
            return;
        if (hasSurfaceObserver(observer))
            observer->onScaleFactorChanged(this);
    }
}

Surface::Surface(Compositor *compositor)
    : m_compositor(compositor)
{
    m_pendingSubSurfaces.push_back({this, {}});
    m_cachedSubSurfaces = m_subSurfaces = m_pendingSubSurfaces;
    if (m_compositor)
        m_node = m_compositor->createSurfaceNode(this);
}

Surface::~Surface()
{
    *m_lifetime = nullptr;
    // Out of the compositor's list before anything is notified: an observer may
    // enumerate surfaces.
    if (m_compositor)
        m_compositor->surfaceDestroyed(this);

    // Observers hold raw pointers to this surface and may destroy each other,
    // so membership is re-checked on every step.
    for (SurfaceObserver *observer : std::vector<SurfaceObserver *>(m_observers)) {
        if (hasSurfaceObserver(observer))
            observer->onSurfaceDestroying(this);
    }

    if (m_subSurface)
        m_subSurface->onSurfaceDestroying(this);
    // Children own their protocol objects and survive destruction of the parent.
    while (m_pendingSubSurfaces.size() > 1) {
        auto it = std::find_if(m_pendingSubSurfaces.begin(), m_pendingSubSurfaces.end(),
                               [this](const auto &e) {
                                   return e.surface != this;
                               });
        it->surface->m_subSurface->onSurfaceDestroying(this);
    }
    s_heldCommits -= m_heldCommits.size();
    s_timedHeldCommits -= m_timedHeldCommits;
    m_heldCommits.clear();
    if (auto buffer = std::move(m_cachedBuffer))
        buffer->onDetach(true);
    auto presentations = std::move(m_presentations);
    for (auto &weak : presentations) {
        if (auto content = weak.lock())
            content->complete({});
    }
    for (auto *list : {&m_pending.frameCallbacks, &m_cached.frameCallbacks, &m_state.frameCallbacks,
                       &m_inFlightFrameCallbacks}) {
        for (const FrameCallback &callback : *list)
            callback(std::nullopt);
        list->clear();
    }

    if (m_state.buffer) {
        if (std::shared_ptr<Buffer> buffer = m_state.buffer->buffer.lock())
            buffer->onDetach();
    }

    // Releases that never reached a buffer are signalled, or the client would
    // wait forever.
    for (auto *state : {&m_pending, &m_cached, &m_state}) {
        if (state->release)
            state->release->signal(render::SyncFence());
        state->release.reset();
    }

    if (m_node && m_node->parent())
        m_node->parent()->removeChild(m_node);
}

void Surface::attach(const std::shared_ptr<Buffer> &buffer, const base::Point &offset)
{
    m_pending.buffer = BufferAttachment {buffer, buffer ? buffer->size() : kNoSize};
    m_pending.basicState.offset = offset;
}

bool Surface::hasPendingAttachedBuffer() const
{
    return m_pending.buffer.has_value() && !m_pending.buffer->buffer.expired();
}

void Surface::setAcquireFence(render::SyncFence fence)
{
    m_pending.acquireFence = std::move(fence);
}

void Surface::setAcquirePoint(std::shared_ptr<render::DrmSyncobj> timeline, uint64_t point)
{
    m_pending.acquireTimeline = std::move(timeline);
    m_pending.acquirePoint = point;
}

void Surface::setBufferRelease(std::shared_ptr<BufferRelease> release)
{
    // A replaced release is still owed: the client is waiting on that timeline
    // point.
    if (m_pending.release && m_pending.release != release)
        m_pending.release->signal(render::SyncFence());
    m_pending.release = std::move(release);
}

void Surface::damage(const base::Rect &rect)
{
    m_pending.damage += clampDamage(rect);
}

void Surface::damageBuffer(const base::Rect &rect)
{
    m_pending.bufferDamage += clampDamage(rect);
}

void Surface::requestFrameCallback(FrameCallback callback)
{
    m_pending.frameCallbacks.push_back(std::move(callback));
}

void Surface::setBackgroundBlur(const base::Rect &rect, int radius)
{
    m_pending.basicState.blurRect = rect;
    m_pending.basicState.blurRadius = radius;
    m_pending.basicState.blurRegion.reset();
    m_pending.basicState.blurItems.clear();
}

void Surface::setBackgroundBlurRegion(const base::Region &region)
{
    setBackgroundBlur(region.boundingRect(), 0);
    m_pending.basicState.blurShape = {};
    m_pending.basicState.blurRegion = region;
}

void Surface::setBackgroundBlurItems(const std::vector<render::BackdropItem> &items, const base::RectF &room)
{
    m_pending.basicState.blurItems = items;
    m_pending.basicState.blurRadius = 0;
    m_pending.basicState.blurShape = {};
    m_pending.basicState.blurRegion.reset();
    base::RectF bounds = room;
    for (const render::BackdropItem &item : items) {
        if (item.opacity <= 0.001f || item.rect.isEmpty())
            continue;
        const base::RectF visible = item.clip.isEmpty() ? item.rect : item.rect.intersected(item.clip);
        if (visible.isEmpty())
            continue;
        bounds = bounds.isEmpty() ? visible : bounds.united(visible);
    }
    const double spread = std::max(0.0, double(m_pending.basicState.glass.auraSpread));
    if (!bounds.isEmpty() && spread > 0)
        bounds = bounds.adjusted(-spread, -spread, spread, spread);
    m_pending.basicState.blurRect = bounds.isEmpty() ? base::Rect() : bounds.toEnclosingRect();
}

void Surface::applyBackgroundBlurRegion()
{
    // A region of more rectangles than this blurs behind its bounds.
    constexpr size_t kMaxShapeRects = 256;
    State &state = m_state.basicState;
    const base::Region region = state.blurRegion->intersected(base::Region(base::Rect(contentSize())));
    state.blurRect = region.boundingRect();
    ui::Path shape;
    if (region.rectCount() > 1 && region.rectCount() <= kMaxShapeRects) {
        shape.setFillRule(ui::Path::FillRule::Winding);
        for (const base::Rect &rect : region)
            shape.addRect(ui::RectF(rect.x(), rect.y(), rect.width(), rect.height()));
    }
    state.blurShape = shape;
}

ui::Path Surface::backgroundBlurShape() const
{
    const base::Rect rect = backgroundBlurRect();
    const ui::Path &shape = m_state.basicState.blurShape;
    if (rect.isEmpty() || shape.isEmpty())
        return {};
    // Glass keeps its lens on the rectangle, so the shape may reach past it.
    if (glass().enabled)
        return shape;
    if (rectFContains(rect, shape.controlPointRect()))
        return shape;
    ui::Path bounds;
    bounds.addRect(ui::RectF {double(rect.x()), double(rect.y()), double(rect.width()),
                              double(rect.height())});
    return shape.intersected(bounds);
}

ui::Path Surface::subsurfaceBlurShape() const
{
    const base::Rect rect = subsurfaceBlurRect();
    const ui::Path &shape = m_state.basicState.subsurfaceBlurShape;
    if (rect.isEmpty() || shape.isEmpty())
        return {};
    if (rectFContains(rect, shape.controlPointRect()))
        return shape;
    ui::Path bounds;
    bounds.addRect(ui::RectF {double(rect.x()), double(rect.y()), double(rect.width()), double(rect.height())});
    return shape.intersected(bounds);
}

void Surface::setOpaqueRegion(const base::Region &region)
{
    m_pending.basicState.opaqueRegion = region;
}

void Surface::setInputRegion(const base::Region &region)
{
    m_pending.basicState.inputRegion = region;
}

void Surface::resetInputRegion()
{
    m_pending.basicState.inputRegion.reset();
}

void Surface::setBufferScale(int scale)
{
    m_pending.basicState.bufferScale = scale;
}

void Surface::setClientScale(double scale)
{
    m_pending.basicState.clientScale = scale > 0 ? scale : 1;
}

void Surface::setBufferTransform(Transform transform)
{
    m_pending.basicState.bufferTransform = transform;
}

void Surface::requestPresentationCallback(render::PresentationContent::Callback callback)
{
    if (!m_pendingPresentation) {
        m_pendingPresentation = std::make_shared<render::PresentationContent>();
        std::erase_if(m_presentations, [](const auto &item) {
            return item.expired();
        });
        m_presentations.push_back(m_pendingPresentation);
    }
    m_pendingPresentation->add(std::move(callback));
}

void Surface::abandonUnsubmittedPresentation(const render::PresentationSubmission &submission)
{
    if (m_node && !submission.contains(m_node->presentationContent()))
        m_node->setPresentationContent(nullptr);
}

Surface::TimestampResult Surface::requestCommitTimestamp(CommitTimestamp timestamp)
{
    if (!timestamp.valid())
        return TimestampResult::Invalid;
    if (m_pending.timestamp)
        return TimestampResult::Exists;
    if (!m_compositor || !m_compositor->commitTimingAvailable())
        return TimestampResult::Unavailable;
    m_pending.timestamp = timestamp;
    return TimestampResult::Accepted;
}

bool Surface::commit()
{
    const auto alive = m_lifetime;
    reconcileFifoPacer();
    auto request = std::make_unique<CommitRequest>();
    request->sequence = ++s_commitSequence;
    request->state = std::move(m_pending);
    m_pending = ExtendedState();
    m_pending.basicState = request->state.basicState;
    m_pending.basicState.offset = {};
    request->presentation = std::move(m_pendingPresentation);
    request->subSurfaces = m_pendingSubSurfaces;

    ExtendedState &state = request->state;
    request->buffer = state.buffer ? state.buffer->buffer.lock() : nullptr;
    // Cached attachments also hold client storage until applied or replaced.
    if (request->buffer)
        request->buffer->onAttach(true);
    request->attachedBuffer = request->buffer != nullptr;
    request->explicitSyncBuffer = request->buffer && request->buffer->supportsExplicitSync();
    m_lastCommitAttachedBuffer = request->attachedBuffer;
    m_lastCommitBufferSupportsExplicitSync = request->explicitSyncBuffer;

    if (request->buffer) {
        if (state.acquireTimeline) {
            ScopedFd signalled = state.acquireTimeline->signalEventFd(state.acquirePoint);
            // The kernel cannot wait for a point it has no fence for yet.
            if (!signalled.isValid())
                state.acquireFence = state.acquireTimeline->exportFence(state.acquirePoint);
            request->addFence(std::move(signalled));
        }
        if (state.acquireFence.isValid()) {
            request->addFence(ScopedFd(state.acquireFence.duplicate().release()));
        } else if (!state.acquireTimeline) {
            for (render::SyncFence &fence : request->buffer->implicitFences())
                request->addFence(ScopedFd(fence.release()));
        }
    }
    state.acquireTimeline.reset();

    for (SurfaceObserver *observer : std::vector<SurfaceObserver *>(m_observers)) {
        if (!hasSurfaceObserver(observer))
            continue;
        if (auto install = observer->onSurfaceCommitRequested(this))
            request->roleState.emplace_back(observer, std::move(install));
        if (!*alive)
            return true;
    }

    if ((s_heldCommits == 0 || !rootSurface()->oldestHeldCommit()) && commitReady(*request)) {
        applyCommit(*request);
        return true;
    }
    if (!canHoldCommit(request->state.timestamp.has_value()))
        return false;
    holdCommit(std::move(request));
    return true;
}

void Surface::applyCommit(CommitRequest &request)
{
    if (request.commitBehavior) {
        if (m_subSurface)
            m_subSurface->applyCommitBehavior(*request.commitBehavior);
        return;
    }

    const auto alive = m_lifetime;
    ExtendedState &incoming = request.state;
    auto replacedApplied = m_node ? m_node->presentationContent() : nullptr;
    auto replacedPresentation =
            std::exchange(m_cachedPresentation, std::move(request.presentation));
    m_needsCommitSurface = true;
    // Cached buffer damage cannot be reinterpreted through a later mapping.
    m_cached.fullDamage |= m_cached.basicState.crop != incoming.basicState.crop
            || m_cached.basicState.viewport != incoming.basicState.viewport
            || m_cached.basicState.bufferScale != incoming.basicState.bufferScale
            || m_cached.basicState.clientScale != incoming.basicState.clientScale
            || m_cached.basicState.bufferTransform != incoming.basicState.bufferTransform
            || (m_cached.buffer && incoming.buffer
                && m_cached.buffer->size != incoming.buffer->size);
    // Synchronized commits accumulate offsets before the parent applies them.
    const base::Point offset = m_cached.basicState.offset + incoming.basicState.offset;
    m_cached.basicState = incoming.basicState;
    m_cached.basicState.offset = offset;
    m_lastCommitAttachedBuffer = request.attachedBuffer;
    m_lastCommitBufferSupportsExplicitSync = request.explicitSyncBuffer;
    if (incoming.buffer) {
        // The incoming buffer took its cached claim when the commit was sent.
        if (auto outgoing = std::move(m_cachedBuffer))
            outgoing->onDetach(true);
        if (!*alive)
            return;
        // Keep committed storage while a synchronized parent still owes us
        // its commit. The attachment's weak reference alone is not enough
        // after the client destroys wl_buffer.
        m_cachedBuffer = std::move(request.buffer);
        m_cached.buffer = std::move(incoming.buffer);
        if (m_cached.release && m_cached.release != incoming.release)
            m_cached.release->signal(render::SyncFence());
        m_cached.acquireFence = std::move(incoming.acquireFence);
        m_cached.release = std::move(incoming.release);
    }
    incoming.acquireFence.reset();
    // A release committed without a buffer has already raised no_buffer; signal
    // it rather than strand it.
    if (incoming.release) {
        incoming.release->signal(render::SyncFence());
        incoming.release.reset();
    }
    // Synchronized commits can merge in the cache; a set remains owed
    // until that state becomes active. Wait was checked before caching.
    m_cached.fifo.set |= incoming.fifo.set;
    m_cached.damage += incoming.damage;
    m_cached.bufferDamage += incoming.bufferDamage;
    m_cached.frameCallbacks.insert(m_cached.frameCallbacks.end(),
                                   std::make_move_iterator(incoming.frameCallbacks.begin()),
                                   std::make_move_iterator(incoming.frameCallbacks.end()));
    incoming.frameCallbacks.clear();
    if (request.held) {
        // Children added or removed while the commit waited are already in the
        // live lists.
        const auto isIn = [](const SubSurfaceList &list, Surface *surface) {
            return std::any_of(list.begin(), list.end(), [surface](const auto &e) {
                return e.surface == surface;
            });
        };
        request.subSurfaces.remove_if([&](const auto &e) {
            return !isIn(m_pendingSubSurfaces, e.surface);
        });
        for (const auto &entry : m_pendingSubSurfaces) {
            if (!isIn(request.subSurfaces, entry.surface))
                request.subSurfaces.push_back(entry);
        }
    }
    m_cachedSubSurfaces = std::move(request.subSurfaces);

    if (!isSynchronized())
        commitDesynchronized();

    // Notified after the hierarchy commit, so a role owner sees committed
    // state; handlers may destroy other observers.
    for (SurfaceObserver *observer : std::vector<SurfaceObserver *>(m_observers)) {
        if (!*alive)
            return;
        if (!hasSurfaceObserver(observer))
            continue;
        for (auto &[owner, install] : request.roleState) {
            if (owner == observer && install)
                std::exchange(install, nullptr)();
        }
        observer->onSurfaceCommit(this);
    }
}

void Surface::holdCommit(std::unique_ptr<CommitRequest> request)
{
    request->held = true;
    for (CommitRequest::Fence &fence : request->fences) {
        fence.watch.start(fence.fd.get(), [alive = m_lifetime] {
            if (*alive)
                (*alive)->applyReadyCommits();
        });
    }
    const bool timed = request->state.timestamp.has_value();
    m_heldCommits.push_back(std::move(request));
    ++s_heldCommits;
    s_timedHeldCommits += timed;
    m_timedHeldCommits += timed;
    // The deadline or a fence can have become ready between the original
    // admission test and queue insertion. Recheck now that a wake is owned.
    if (timed && rootSurface()->oldestHeldCommit() == this
        && m_heldCommits.front()->state.timestamp
        && commitReady(*m_heldCommits.front()))
        postReadyDrain();
}

void Surface::applyReadyCommits()
{
    const auto alive = m_lifetime;
    while (*alive) {
        Surface *surface = rootSurface()->oldestHeldCommit();
        if (!surface)
            return;
        surface->reconcileFifoPacer();
        if (!surface->commitReady(*surface->m_heldCommits.front()))
            return;
        std::unique_ptr<CommitRequest> request = std::move(surface->m_heldCommits.front());
        surface->m_heldCommits.pop_front();
        --s_heldCommits;
        s_timedHeldCommits -= request->state.timestamp.has_value();
        surface->m_timedHeldCommits -= request->state.timestamp.has_value();
        surface->applyCommit(*request);
    }
}

Surface::HeldBehavior Surface::holdCommitBehavior(bool synchronized)
{
    if (s_heldCommits == 0 || !rootSurface()->oldestHeldCommit())
        return HeldBehavior::Immediate;
    if (!canHoldCommit())
        return HeldBehavior::Exhausted;
    auto request = std::make_unique<CommitRequest>();
    request->sequence = ++s_commitSequence;
    request->commitBehavior = synchronized;
    holdCommit(std::move(request));
    return HeldBehavior::Deferred;
}

bool Surface::fifoBlocks(const CommitRequest &request) const
{
    return request.state.fifo.wait && m_fifoBarrier.active()
            && m_fifoBarrier.blocks(request.state.fifo, isSynchronized(),
                                   m_compositor && m_compositor->fifoPacingPaused());
}

size_t Surface::heldCountInTree(size_t limit) const
{
    size_t count = std::min(limit, m_heldCommits.size());
    for (const auto &entry : m_pendingSubSurfaces) {
        if (entry.surface != this && count < limit)
            count += entry.surface->heldCountInTree(limit - count);
    }
    return count;
}

bool Surface::hasTimedHeldInTree() const
{
    if (!s_timedHeldCommits)
        return false;
    if (m_timedHeldCommits)
        return true;
    for (const auto &entry : m_pendingSubSurfaces)
        if (entry.surface != this && entry.surface->hasTimedHeldInTree())
            return true;
    return false;
}

bool Surface::hasCommitTimingConstraints() const
{
    return m_pending.timestamp || m_timedHeldCommits;
}

bool Surface::canMergeTimedQueues(Surface *other)
{
    if (!s_timedHeldCommits)
        return true;
    auto *first = rootSurface();
    auto *second = other->rootSurface();
    return first == second || (!first->hasTimedHeldInTree() && !second->hasTimedHeldInTree())
            || (first->heldCountInTree(kMaxTimedHeldCommits + 1)
                + second->heldCountInTree(kMaxTimedHeldCommits + 1) <= kMaxTimedHeldCommits);
}

bool Surface::canHoldCommit(bool timed)
{
    if (s_heldCommits == 0)
        return true;
    Surface *root = rootSurface();
    if (timed || root->hasTimedHeldInTree())
        return root->heldCountInTree(kMaxTimedHeldCommits) < kMaxTimedHeldCommits;
    Surface *oldest = root->oldestHeldCommit();
    // Preserve existing fence-only queue behavior. The finite budget is for
    // a root hierarchy stalled by a FIFO wait, including subsequent role
    // changes and commits from other subsurfaces.
    return !oldest || !oldest->fifoBlocks(*oldest->m_heldCommits.front())
            || root->heldCountInTree(kMaxFifoHeldCommits) < kMaxFifoHeldCommits;
}

bool Surface::commitReady(CommitRequest &request)
{
    if (fifoBlocks(request) || !request.isReady()) {
        if (request.held && request.state.timestamp && m_compositor
            && m_compositor->m_commitTiming)
            m_compositor->m_commitTiming->forget(*this);
        return false;
    }
    return !request.state.timestamp || (m_compositor && m_compositor->m_commitTiming
            && m_compositor->m_commitTiming->eligible(*this, request.sequence,
                                                     *request.state.timestamp, request.held));
}

void Surface::cancelTimingInTree()
{
    if (m_compositor && m_compositor->m_commitTiming)
        m_compositor->m_commitTiming->forget(*this);
    for (const auto &entry : m_pendingSubSurfaces)
        if (entry.surface != this)
            entry.surface->cancelTimingInTree();
}

void Surface::commitTimingDue(uint64_t sequence)
{
    if (!m_heldCommits.empty() && m_heldCommits.front()->sequence == sequence)
        applyReadyCommits(); // Re-selects the current root's actual oldest.
}

void Surface::postReadyDrain()
{
    core::mainLoop()->post([alive = m_lifetime] {
        if (*alive) {
            core::ClientWorkScope work;
            (*alive)->applyReadyCommits();
        }
    });
}

void Surface::reconcileFifoPacer()
{
    if (!m_fifoBarrier.active() || (m_compositor && m_compositor->fifoPacingPaused()))
        return;
    const auto output = m_compositor ? m_compositor->fifoPacerFor(this) : std::nullopt;
    switch (m_fifoBarrier.select(output)) {
    case FifoBarrier::Selection::PacerChanged:
        postFifoWork(false);
        break;
    case FifoBarrier::Selection::Cleared:
        if (m_compositor)
            m_compositor->setFifoBarrierActive(this, false);
        postFifoWork(true);
        break;
    case FifoBarrier::Selection::Unchanged:
        break;
    }
}

void Surface::completeFifoLatch(const FifoBarrier::Ticket &ticket, const std::string &output,
                                uint64_t generation)
{
    if (m_fifoBarrier.complete(ticket, output, generation)) {
        if (m_compositor)
            m_compositor->setFifoBarrierActive(this, false);
        postFifoWork(true);
    }
}

void Surface::postFifoWork(bool drain)
{
    m_fifoDrainRequested |= drain;
    if (m_fifoWorkPosted)
        return;
    m_fifoWorkPosted = true;
    // Never run role callbacks while a frame is being submitted, discarded,
    // or destroyed. The existing root-ordered drain will check every fence
    // and barrier again on the next event-loop turn.
    core::mainLoop()->post([alive = m_lifetime] {
        if (!*alive)
            return;
        Surface *surface = *alive;
        surface->m_fifoWorkPosted = false;
        if (std::exchange(surface->m_fifoDrainRequested, false) && s_heldCommits)
            surface->applyReadyCommits();
        if (*alive && !surface->m_fifoWorkPosted && surface->m_fifoBarrier.active()
            && surface->m_compositor) {
            surface->reconcileFifoPacer();
            if (const auto owner = surface->m_compositor->fifoPacerFor(surface);
                owner && !surface->m_fifoWorkPosted
                && surface->m_fifoBarrier.needsOpportunity(*owner))
                surface->m_compositor->fifoOpportunityNeeded(*owner);
        }
    });
}

Surface *Surface::rootSurface()
{
    Surface *root = this;
    while (Surface *parent = root->parentSurface())
        root = parent;
    return root;
}

Surface *Surface::oldestHeldCommit()
{
    Surface *oldest = m_heldCommits.empty() ? nullptr : this;
    for (const auto &entry : m_pendingSubSurfaces) {
        if (entry.surface == this)
            continue;
        Surface *candidate = entry.surface->oldestHeldCommit();
        if (candidate
            && (!oldest
                || candidate->m_heldCommits.front()->sequence
                        < oldest->m_heldCommits.front()->sequence))
            oldest = candidate;
    }
    return oldest;
}

void Surface::applyCachedState()
{
    auto replaced = m_node ? m_node->presentationContent() : nullptr;
    if (m_node)
        m_node->setPresentationContent(std::move(m_cachedPresentation));
    else
        m_cachedPresentation.reset();
    m_state.damage = damageRegion();
    m_state.bufferDamage = {};
    const base::Size oldSize = contentSize();
    const bool mappingChanged = m_state.basicState.crop != m_cached.basicState.crop
            || m_state.basicState.viewport != m_cached.basicState.viewport
            || m_state.basicState.bufferScale != m_cached.basicState.bufferScale
            || m_state.basicState.clientScale != m_cached.basicState.clientScale
            || m_state.basicState.bufferTransform != m_cached.basicState.bufferTransform;
    const base::Point offset = m_state.basicState.offset + m_cached.basicState.offset;
    m_state.basicState = m_cached.basicState;
    m_state.basicState.offset = offset;
    m_cached.basicState.offset = {};
    bool replacesScanout = false;
    if (m_cached.buffer) {
        auto incoming = m_cachedBuffer;
        // Attach before detach, so a prior upload by another surface cannot
        // release our cached pixels.
        if (incoming)
            incoming->onAttach();
        if (auto outgoing = m_state.buffer ? m_state.buffer->buffer.lock() : nullptr) {
            replacesScanout = outgoing->heldForScanout();
            outgoing->onDetach();
        }
        if (incoming)
            incoming->onDetach(true);
        if (incoming) {
            incoming->setAcquireFence(std::move(m_cached.acquireFence));
            incoming->addRelease(std::move(m_cached.release));
        } else if (m_cached.release) {
            m_cached.release->signal(render::SyncFence());
        }
        m_cached.acquireFence.reset();
        m_cached.release.reset();
        // Transfer the cached attachment's reference without releasing it.
        m_state.buffer = std::move(m_cached.buffer);
        m_cached.buffer.reset();
        m_cachedBuffer.reset();
        m_uploadBuffer = std::move(incoming);
        m_textureDirty = true;
        m_hasPreparedAttachment = false;
        m_movedAheadOfContent = false;
    }
    // A new attachment is required before uploading released storage again.
    if (mappingChanged || m_cached.fullDamage) {
        m_uploadAll = true;
    } else {
        m_uploadDamage += m_cached.bufferDamage;
        for (const base::Rect &rect : m_cached.damage)
            m_uploadDamage += surfaceRectToBuffer(rect);
    }
    // Only this applied commit invalidates scene content. Keep accumulated
    // surface damage in m_state, in coordinates under its original
    // mapping, without reporting that old damage to the node again.
    base::Region commitDamage = m_cached.damage;
    for (const base::Rect &rect : m_cached.bufferDamage)
        commitDamage += bufferRectToSurface(rect);
    m_cached.damage = {};
    m_cached.bufferDamage = {};
    m_state.frameCallbacks.insert(m_state.frameCallbacks.end(),
                                  std::make_move_iterator(m_cached.frameCallbacks.begin()),
                                  std::make_move_iterator(m_cached.frameCallbacks.end()));
    m_cached.frameCallbacks.clear();
    if ((mappingChanged || m_cached.fullDamage)
        && (!oldSize.isEmpty() || m_state.basicState.crop || m_state.basicState.viewport)) {
        commitDamage += base::Rect(base::Point(), oldSize);
        commitDamage += base::Rect(base::Point(), contentSize());
    }
    m_cached.fullDamage = false;
    m_state.damage += commitDamage;
    if (m_node)
        m_node->setTextureMapping(textureMapping());
    for (const SubSurfaceEntry &entry : m_cachedSubSurfaces) {
        if (entry.surface == this || entry.surface->isSynchronized())
            continue;
        const auto old = std::find_if(m_subSurfaces.begin(), m_subSurfaces.end(),
                                      [&entry](const SubSurfaceEntry &current) {
                                          return current.surface == entry.surface;
                                      });
        if (old != m_subSurfaces.end() && old->position != entry.position)
            entry.surface->m_movedAheadOfContent = true;
    }
    m_subSurfaces = m_cachedSubSurfaces;
    updateSubSurfaceStacking();
    if (m_state.basicState.blurRegion)
        applyBackgroundBlurRegion();
    if (m_node) {
        m_node->setGeometry(base::Rect(m_position, contentSize()));
        // The opaque region can change without the buffer, so it is applied
        // here rather than at upload.
        m_node->setOpaque(isFullyOpaque());
        m_node->setPrefersMediaOverlay(contentType() == ContentType::Video
                                      || contentType() == ContentType::Game);
        m_node->setBackgroundBlur(backgroundBlurRect(), backgroundBlurRadius(), glass(),
                                  backgroundBlurShape(), backgroundBlurItems());
        m_node->setSubsurfaceBlur(subsurfaceBlurRect().intersected(base::Rect(contentSize())),
                                  subsurfaceBlurRadius(), subsurfaceBlurShape(), subsurfaceBlurFill());
        m_node->setContentGlass(contentGlassItems(), contentGlass());
    }
    // A set is also meaningful for a commit with no damage, new buffer, or
    // frame callback. Reconcile after updateMapping sees the applied state.
    if (m_cached.fifo.set) {
        m_fifoBarrier.set();
        if (m_compositor)
            m_compositor->setFifoBarrierActive(this, true);
    }
    m_cached.fifo = {};
    if (m_node) {
        // Texture preparation is shared by all outputs. An upload on A must
        // not consume B's only reason to replace an old plane (or acquire the
        // same buffer again). Each output tracks this node revision itself.
        // Use this commit's damage, not stale accumulated damage from an
        // earlier commit that those outputs may already have drawn.
        if (replacesScanout
            && commitDamage.intersected(base::Region(base::Rect(contentSize()))).isEmpty())
            m_node->notifyChanged();
        else
            m_node->notifyDamage(commitDamage);
    }
    // Geometry, mapping and effect changes invalidate their own scene nodes.
    if (m_compositor && m_node && m_node->isEffectivelyVisible()
        && (!commitDamage.isEmpty() || frameDemand() != render::FrameDemand::None))
        m_compositor->scheduleRepaint();
}

void Surface::addSurfaceObserver(SurfaceObserver *observer)
{
    if (!hasSurfaceObserver(observer))
        m_observers.push_back(observer);
}

void Surface::removeSurfaceObserver(SurfaceObserver *observer)
{
    m_observers.erase(std::remove(m_observers.begin(), m_observers.end(), observer),
                      m_observers.end());
    for (const auto &request : m_heldCommits) {
        std::erase_if(request->roleState, [observer](const auto &entry) {
            return entry.first == observer;
        });
    }
}

bool Surface::hasSurfaceObserver(const SurfaceObserver *observer) const
{
    return std::find(m_observers.begin(), m_observers.end(), observer) != m_observers.end();
}

// The full region unions in every subsurface, which a parent's hit test needs
// before descending.
void Surface::setExternalInputRegion(std::optional<base::Region> region)
{
    m_externalInputRegion = std::move(region);
    updateHitTestRegion();
}

void Surface::updateHitTestRegion()
{
    m_subSurfaceStack.clear();
    m_subSurfaceStack.reserve(m_subSurfaces.size());
    for (const auto &entry : m_subSurfaces)
        m_subSurfaceStack.emplace_back(entry.surface, entry.position);

    const base::Rect content(base::Point(0, 0), contentSize());
    const std::optional<base::Region> &inputRegion = m_state.basicState.inputRegion;
    m_localHitTestRegion =
            inputRegion ? (*inputRegion & base::Region(content)) : base::Region(content);

    if (m_externalInputRegion)
        m_localHitTestRegion &= *m_externalInputRegion;
    m_hitTestRegion = m_localHitTestRegion;
    for (const auto &entry : m_subSurfaces) {
        if (entry.surface == this)
            continue;
        m_hitTestRegion += entry.surface->m_hitTestRegion.translated(entry.position);
    }
}

void Surface::commitSurfaceHierarchy(bool synchronized)
{
    const auto alive = m_lifetime;
    if (m_needsCommitSurface && (synchronized || !isSynchronized())) {
        for (SurfaceObserver *observer : std::vector<SurfaceObserver *>(m_observers)) {
            if (hasSurfaceObserver(observer) && !observer->onSurfaceStateApplying(this))
                return;
        }
        m_needsCommitSurface = false;
        synchronized = true;
        applyCachedState();
        if (!*alive)
            return;
    }
    std::vector<std::shared_ptr<Surface *>> children;
    for (const auto &entry : m_subSurfaces)
        if (entry.surface != this)
            children.push_back(entry.surface->lifetimeToken());
    for (const auto &child : children) {
        if (*child)
            (*child)->commitSurfaceHierarchy(synchronized);
        if (!*alive)
            return;
    }
    updateHitTestRegion();
    // Descendant state is applied before its parent's node is remapped.
    // Reconcile FIFO only once the root has propagated final visibility.
    updateMapping(!parentSurface());
}

void Surface::commitDesynchronized()
{
    rootSurface()->commitSurfaceHierarchy(false);
}

bool Surface::isSynchronized() const
{
    return m_subSurface && m_subSurface->isSurfaceSynchronized();
}

Surface *Surface::parentSurface() const
{
    return m_subSurface ? m_subSurface->parent() : nullptr;
}

bool Surface::isMapped() const
{
    if (!hasContents())
        return false;
    if (!m_hadSubSurfaceRole)
        return true;
    return parentSurface() && parentSurface()->isMapped();
}

void Surface::updateMapping(bool reconcileFifo)
{
    const auto alive = m_lifetime;
    auto replaced = m_node ? m_node->presentationContent() : nullptr;
    if (m_node) {
        m_node->setVisible(isMapped() && !m_hidden);
        m_node->setHiddenWithWindow(isMapped() && m_hidden);
        if (!m_node->isEffectivelyVisible())
            m_node->setPresentationContent(nullptr);
    }
    if (reconcileFifo)
        reconcileFifoPacer();
    std::vector<std::shared_ptr<Surface *>> children;
    for (const auto &entry : m_pendingSubSurfaces)
        if (entry.surface != this)
            children.push_back(entry.surface->lifetimeToken());
    for (const auto &child : children) {
        if (*child)
            (*child)->updateMapping(reconcileFifo);
        if (!*alive)
            return;
    }
}

void Surface::addSubSurface(Surface *child)
{
    child->m_hadSubSurfaceRole = true;
    child->setPosition({});
    if (m_node && child->m_node) {
        auto node = child->m_node->parent() ? child->m_node->parent()->removeChild(child->m_node)
                                            : std::move(child->m_detachedNode);
        m_node->addChild(std::move(node));
    }
    for (auto *list : {&m_pendingSubSurfaces, &m_cachedSubSurfaces, &m_subSurfaces})
        list->push_back({child, {}});
    // Joining two roots can replace either head. Withdraw old registrations
    // before the event-loop turn that selects the merged root's actual head.
    if (s_timedHeldCommits && rootSurface()->hasTimedHeldInTree()) {
        rootSurface()->cancelTimingInTree();
        postReadyDrain();
    }
    child->updateMapping();
}

void Surface::removeSubSurface(Surface *child)
{
    for (auto *list : {&m_pendingSubSurfaces, &m_cachedSubSurfaces, &m_subSurfaces})
        list->remove_if([child](const auto &e) {
            return e.surface == child;
        });
    if (child->m_node && child->m_node->parent()) {
        child->m_detachedNode = child->m_node->parent()->removeChild(child->m_node);
        child->m_node->setVisible(false);
    }
    updateSubSurfaceStacking();
    // The hit-test stack holds raw pointers to the child, which may be freed
    // before the next commit.
    updateHitTestRegion();
    if (m_compositor)
        m_compositor->scheduleRepaint();
    // A detached child is still linked to its former parent by the role
    // object until this call returns. Cancel both trees by their membership.
    if (s_timedHeldCommits
        && (rootSurface()->hasTimedHeldInTree() || child->hasTimedHeldInTree())) {
        rootSurface()->cancelTimingInTree();
        child->cancelTimingInTree();
    }
    // Not from here: this runs inside protocol requests and surface
    // destruction.
    if (s_heldCommits) {
        for (Surface *surface : {this, child}) {
            core::mainLoop()->post([alive = surface->lifetimeToken()] {
                if (*alive)
                    (*alive)->applyReadyCommits();
            });
        }
    }
}

void Surface::setSubSurfacePosition(Surface *child, const base::Point &position)
{
    for (auto &entry : m_pendingSubSurfaces)
        if (entry.surface == child)
            entry.position = position;
}

bool Surface::placeSubSurface(Surface *child, Surface *reference, bool above)
{
    // The parent sentinel allows placing a child below the parent as well as
    // above.
    if (child == reference)
        return false;
    auto find = [&](Surface *surface) {
        return std::find_if(m_pendingSubSurfaces.begin(), m_pendingSubSurfaces.end(),
                            [surface](const auto &e) {
                                return e.surface == surface;
                            });
    };
    auto position = find(reference);
    auto it = find(child);
    if (position == m_pendingSubSurfaces.end() || it == m_pendingSubSurfaces.end())
        return false;
    if (above)
        ++position;
    m_pendingSubSurfaces.splice(position, m_pendingSubSurfaces, it);
    return true;
}

void Surface::updateSubSurfaceStacking()
{
    size_t below = 0;
    bool foundParent = false;
    std::vector<scene::Node *> order;
    for (const auto &entry : m_subSurfaces)
        if (entry.surface != this && entry.surface->m_node)
            order.push_back(entry.surface->m_node);
    const bool reorder = m_node && m_node->children() != order;
    for (const auto &entry : m_subSurfaces) {
        if (entry.surface == this) {
            foundParent = true;
            continue;
        }
        entry.surface->setPosition(entry.position);
        if (reorder && entry.surface->m_node)
            m_node->raise(entry.surface->m_node);
        if (!foundParent)
            ++below;
    }
    if (m_node)
        m_node->setChildrenBelowParent(below);
}

std::shared_ptr<Buffer> Surface::buffer() const
{
    return m_state.buffer ? m_state.buffer->buffer.lock() : nullptr;
}

base::Size Surface::bufferSize() const
{
    return m_state.buffer ? m_state.buffer->size : kNoSize;
}

base::Size Surface::contentSize() const
{
    return contentSizeOf(m_state);
}

base::Size Surface::cachedContentSize() const
{
    return contentSizeOf(m_cached);
}

base::Size Surface::contentSizeOf(const ExtendedState &state)
{
    const base::Size size = state.buffer ? state.buffer->size : kNoSize;
    if (size.isEmpty())
        return kNoSize;

    if (state.basicState.viewport)
        return *state.basicState.viewport;
    base::Size content;
    if (state.basicState.crop) {
        content = state.basicState.crop->size().toSize();
    } else {
        const int scale = std::max(1, state.basicState.bufferScale);
        const base::Size scaled(size.width() / scale, size.height() / scale);
        content = transformSwapsAxes(state.basicState.bufferTransform)
                ? base::Size(scaled.height(), scaled.width())
                : scaled;
    }
    // A client viewport arrives in logical units already.
    const double clientScale = state.basicState.clientScale;
    if (clientScale != 1)
        content = base::Size(std::max(1, base::roundToInt(content.width() / clientScale)),
                             std::max(1, base::roundToInt(content.height() / clientScale)));
    return content;
}

Surface::ViewportError Surface::cachedViewportError() const
{
    const auto &state = m_cached.basicState;
    if (!state.crop)
        return ViewportError::None;
    if (!state.viewport
        && (std::floor(state.crop->width()) != state.crop->width()
            || std::floor(state.crop->height()) != state.crop->height()))
        return ViewportError::BadSize;
    const auto &attachment = m_cached.buffer ? m_cached.buffer : m_state.buffer;
    if (attachment && !attachment->size.isEmpty()) {
        base::SizeF size(attachment->size);
        if (transformSwapsAxes(state.bufferTransform))
            size = size.transposed();
        size = size / std::max(1, state.bufferScale);
        if (!base::RectF(size).contains(*state.crop))
            return ViewportError::OutOfBuffer;
    }
    return ViewportError::None;
}

base::AffineTransform Surface::surfaceToBuffer() const
{
    const base::Size size = bufferSize();
    const base::Size content = contentSize();
    if (size.isEmpty() || content.isEmpty())
        return {};

    using base::AffineTransform;
    // Normalized raw buffer to transformed buffer coordinates.
    AffineTransform transform;
    switch (bufferTransform()) {
    case Transform::Normal:
        break;
    case Transform::Rotate90:
        transform = AffineTransform(0, -1, 1, 0, 0, 1);
        break;
    case Transform::Rotate180:
        transform = AffineTransform(-1, 0, 0, -1, 1, 1);
        break;
    case Transform::Rotate270:
        transform = AffineTransform(0, 1, -1, 0, 1, 0);
        break;
    case Transform::Flipped:
        transform = AffineTransform(-1, 0, 0, 1, 1, 0);
        break;
    case Transform::FlippedRotate90:
        transform = AffineTransform(0, 1, 1, 0, 0, 0);
        break;
    case Transform::FlippedRotate180:
        transform = AffineTransform(1, 0, 0, -1, 0, 1);
        break;
    case Transform::FlippedRotate270:
        transform = AffineTransform(0, -1, -1, 0, 1, 1);
        break;
    }
    base::SizeF transformed(size);
    if (transformSwapsAxes(bufferTransform()))
        transformed = transformed.transposed();
    transformed = transformed / std::max(1, bufferScale());
    const base::RectF source = crop().value_or(base::RectF(transformed));
    return AffineTransform::fromScale(source.width() / content.width(),
                                      source.height() / content.height())
            * AffineTransform::fromTranslate(source.x(), source.y())
            * AffineTransform::fromScale(1 / transformed.width(), 1 / transformed.height())
            * transform.inverted() * AffineTransform::fromScale(size.width(), size.height());
}

base::AffineTransform Surface::textureMapping() const
{
    if (bufferSize().isEmpty() || contentSize().isEmpty())
        return {};
    return base::AffineTransform::fromScale(contentSize().width(), contentSize().height())
            * surfaceToBuffer()
            * base::AffineTransform::fromScale(1.0 / bufferSize().width(),
                                               1.0 / bufferSize().height());
}

base::Rect Surface::bufferRectToSurface(const base::Rect &rect) const
{
    if (contentSize().isEmpty())
        return {};
    const base::AffineTransform mapping = surfaceToBuffer();
    const double determinant = mapping.determinant();
    // Valid extreme scaling can fall below AffineTransform::inverted's singularity tolerance.
    const base::AffineTransform inverse(
            mapping.m22() / determinant, -mapping.m12() / determinant, -mapping.m21() / determinant,
            mapping.m11() / determinant,
            (mapping.m21() * mapping.dy() - mapping.m22() * mapping.dx()) / determinant,
            (mapping.m12() * mapping.dx() - mapping.m11() * mapping.dy()) / determinant);
    const base::RectF mapped = inverse.mapRect(base::RectF(rect));
    return mapped.intersected(base::RectF(base::SizeF(contentSize()))).toEnclosingRect();
}

base::Rect Surface::surfaceRectToBuffer(const base::Rect &rect) const
{
    if (contentSize().isEmpty())
        return {};
    // Outward rounding keeps the texels that linear sampling partly covers.
    return surfaceToBuffer()
            .mapRect(base::RectF(rect))
            .toEnclosingRect()
            .intersected(base::Rect(bufferSize()));
}

base::Region Surface::damageRegion() const
{
    base::Region result = m_state.damage;
    for (const base::Rect &rect : m_state.bufferDamage)
        result += bufferRectToSurface(rect);
    return result;
}

void Surface::reparentNode(scene::Node *newParent)
{
    if (!m_node || (newParent && m_node->parent() == newParent))
        return;

    std::unique_ptr<scene::Node> owned =
            m_node->parent() ? m_node->parent()->removeChild(m_node) : std::move(m_detachedNode);
    if (!owned)
        return;

    if (newParent)
        newParent->addChild(std::move(owned));
    else
        m_detachedNode = std::move(owned);
    reconcileFifoPacer();
}

void Surface::setHidden(bool hidden)
{
    const auto alive = m_lifetime;
    auto replaced = m_node ? m_node->presentationContent() : nullptr;
    if (hidden == m_hidden)
        return;
    m_hidden = hidden;
    updateMapping();
    if (!*alive)
        return;
    if (m_compositor)
        m_compositor->scheduleRepaint();
}

void Surface::setPosition(const base::Point &position)
{
    m_position = position;
    if (m_node) {
        m_node->setGeometry(base::Rect(m_position, contentSize()));
        // The opaque region can change without the buffer, so it is applied
        // here rather than at upload.
        m_node->setOpaque(isFullyOpaque());
        m_node->setBackgroundBlur(backgroundBlurRect(), backgroundBlurRadius(), glass(),
                                  backgroundBlurShape(), backgroundBlurItems());
        m_node->setSubsurfaceBlur(subsurfaceBlurRect().intersected(base::Rect(contentSize())),
                                  subsurfaceBlurRadius(), subsurfaceBlurShape(), subsurfaceBlurFill());
        m_node->setContentGlass(contentGlassItems(), contentGlass());
    }
}

bool Surface::canPrepareScanoutMetadata() const
{
    if (!m_textureDirty || !m_node)
        return true;
    const auto buffer = m_uploadBuffer ? m_uploadBuffer : this->buffer();
    return buffer && !buffer->size().isEmpty() && buffer->texture() && buffer->scanoutBuffer();
}

bool Surface::prepareScanoutMetadata()
{
    return !m_textureDirty || !m_node || updateTexture(nullptr);
}

bool Surface::updateTexture(render::Renderer &renderer)
{
    return updateTexture(&renderer);
}

bool Surface::updateTexture(render::Renderer *renderer)
{
    if (!m_textureDirty || !m_node)
        return false;

    // Texture uploads run after protocol dispatch, which may destroy wl_buffer.
    // Retain the exact applied attachment (not a cached or pending commit).
    std::shared_ptr<Buffer> buffer = m_uploadBuffer ? m_uploadBuffer : this->buffer();
    const bool hasBuffer = buffer && !buffer->size().isEmpty();
    auto imported = hasBuffer ? buffer->texture() : nullptr;
    auto *scanout = imported ? buffer->scanoutBuffer() : nullptr;
    auto fence = hasBuffer ? buffer->acquireFence().duplicate() : render::SyncFence();
    // In the metadata-only lane, every attachment must already have its
    // imported texture and exact KMS view. SHM, null attachments and unknown
    // fences keep their normal renderer path; do not consume that work here.
    if (!renderer && (!imported || !scanout || (buffer->acquireFence().isValid() && !fence.isValid())))
        return false;

    m_textureDirty = false;
    m_hasPreparedAttachment = false;
    m_state.damage = base::Region();
    m_state.bufferDamage = base::Region();
    m_uploadBuffer.reset();

    // Resource destruction is not a null attachment; the last uploaded contents
    // stay.
    if (!buffer && hasContents()) {
        reconcileFifoPacer();
        return false;
    }

    if (!buffer || buffer->size().isEmpty()) {
        m_node->setTexture(nullptr);
        m_node->setScanoutBuffer(nullptr);
        m_node->setAcquireFence(render::SyncFence());
        reconcileFifoPacer();
        return false;
    }

    m_node->setAcquireFence(std::move(fence));

    // A DMA-BUF is sampled in place, so the release waits for detach instead.
    if (imported) {
        m_node->setTexture(std::move(imported));
        // Aliased so the scanout view keeps the whole wl_buffer alive while KMS
        // shows it.
        if (scanout)
            m_node->setScanoutBuffer(std::shared_ptr<render::ScanoutBuffer>(buffer, scanout));
        else
            m_node->setScanoutBuffer(nullptr);
        m_hasPreparedAttachment = true;
        reconcileFifoPacer();
        return true;
    }

    m_node->setScanoutBuffer(nullptr);
    if (!buffer->pixels()) {
        m_node->setTexture(nullptr);
        reconcileFifoPacer();
        return false;
    }

    render::Texture *existing = m_node->texture();
    bool uploaded = false;
    // Outside its damage the buffer holds what the texture already has.
    const base::Region damage = std::exchange(m_uploadAll, false)
            ? base::Region(base::Rect(base::Point(), buffer->size()))
            : m_uploadDamage;
    m_uploadDamage = {};
    buffer->beginPixelAccess();
    if (existing && existing->size() == buffer->size() && existing->format() == buffer->format()) {
        uploaded = renderer->updateTexture(existing, buffer->pixels(), buffer->stride(),
                                          buffer->format(), damage);
    }
    if (!uploaded) {
        std::unique_ptr<render::Texture> texture = render::labelled(
                renderer->createTexture(buffer->size(), buffer->pixels(), buffer->stride(), buffer->format()),
                "surface");
        uploaded = texture != nullptr;
        m_node->setTexture(std::move(texture));
    }
    // The client pulled its storage away mid-copy, so the texture holds zeros.
    if (!buffer->endPixelAccess()) {
        m_node->setTexture(nullptr);
        uploaded = false;
    }

    m_hasPreparedAttachment = uploaded;
    reconcileFifoPacer();
    buffer->onContentsConsumed();
    return uploaded;
}

// Lets a display controller put it on a plane without blending.
bool Surface::isFullyOpaque() const
{
    const base::Size size = contentSize();
    if (size.isEmpty())
        return false;
    std::shared_ptr<Buffer> buffer = this->buffer();
    if (buffer && !render::pixelFormatHasAlpha(buffer->format()))
        return true;
    return opaqueRegion().contains(base::Rect(base::Point(0, 0), size));
}

void Surface::frameSubmitted(uint64_t generation)
{
    if (m_hadSubSurfaceRole && !isMapped())
        return;
    if (generation && (!isMapped() || !m_node || !m_node->isEffectivelyVisible()))
        return;
    if (m_state.frameCallbacks.empty())
        return;
    m_frameGeneration = generation;

    m_inFlightFrameCallbacks.insert(m_inFlightFrameCallbacks.end(),
                                    std::make_move_iterator(m_state.frameCallbacks.begin()),
                                    std::make_move_iterator(m_state.frameCallbacks.end()));
    m_state.frameCallbacks.clear();
}

render::FrameDemand Surface::frameDemand() const
{
    if (!isMapped() || !m_node || !m_node->isEffectivelyVisible())
        return render::FrameDemand::None;
    // A fresh buffer, even a same-size attachment with no damage, still has
    // to transfer its acquire/release and texture or scanout ownership.
    const auto presentation = m_node->presentationContent();
    if (m_textureDirty || (presentation && presentation->isPending()))
        return render::FrameDemand::Draw;
    if (m_state.frameCallbacks.empty())
        return render::FrameDemand::None;
    // Do not move callbacks off a frame that already has a real submission.
    return m_inFlightFrameCallbacks.empty() ? render::FrameDemand::CallbacksOnly
                                            : render::FrameDemand::Draw;
}

bool Surface::updatePlacement()
{
    Placement current;
    if (m_node) {
        current.bounds = m_node->absoluteGeometry();
        current.shown = m_node->isEffectivelyVisible() && !contentSize().isEmpty();
    }
    reconcileFifoPacer();
    return std::exchange(m_placement, current) != current;
}

void Surface::frameDiscarded(uint64_t generation)
{
    if (generation != m_frameGeneration)
        return;
    m_state.frameCallbacks.insert(m_state.frameCallbacks.begin(),
                                  std::make_move_iterator(m_inFlightFrameCallbacks.begin()),
                                  std::make_move_iterator(m_inFlightFrameCallbacks.end()));
    m_inFlightFrameCallbacks.clear();
}

void Surface::frameDrawn(uint32_t timeMs, uint64_t generation)
{
    if (generation != m_frameGeneration)
        return;
    std::vector<FrameCallback> callbacks;
    callbacks.swap(m_inFlightFrameCallbacks);
    const auto alive = m_lifetime;
    for (const FrameCallback &callback : callbacks)
        callback(*alive ? std::optional<uint32_t>(timeMs) : std::nullopt);
}

void Surface::setSkipTaskbar(bool skip)
{
    if (m_skipTaskbar == skip)
        return;
    m_skipTaskbar = skip;
    notifyWindowHintsChanged();
}

void Surface::setAlwaysOnTop(bool alwaysOnTop)
{
    setLevel(alwaysOnTop ? WindowLevel::Floating : WindowLevel::Normal);
}

void Surface::setLevel(WindowLevel level)
{
    if (m_level == level)
        return;
    m_level = level;
    notifyWindowHintsChanged();
}

void Surface::setBodyShape(const ui::Path &shape)
{
    if (shape == m_bodyShape)
        return;
    m_bodyShape = shape;
    notifyWindowHintsChanged();
}

void Surface::setCastsShadow(bool castsShadow)
{
    if (m_castsShadow == castsShadow)
        return;
    m_castsShadow = castsShadow;
    notifyWindowHintsChanged();
}

void Surface::setShadowOpacity(float opacity)
{
    if (m_shadowOpacity == opacity)
        return;
    m_shadowOpacity = opacity;
    notifyWindowHintsChanged();
}

void Surface::setOpacity(float opacity)
{
    if (m_opacity == opacity)
        return;
    m_opacity = opacity;
    notifyWindowHintsChanged();
}

void Surface::setFullscreenBars(std::optional<int> height, bool push)
{
    const bool pushing = height && push;
    if (m_hasFullscreenBars == height.has_value() && m_fullscreenBarsHeight == height.value_or(0)
        && m_fullscreenBarsPush == pushing)
        return;
    m_hasFullscreenBars = height.has_value();
    m_fullscreenBarsHeight = height.value_or(0);
    m_fullscreenBarsPush = pushing;
    for (auto *observer : std::vector<SurfaceObserver *>(m_observers)) {
        if (hasSurfaceObserver(observer))
            observer->onSurfaceFullscreenBarsChanged(this);
    }
}

void Surface::notifyWindowHintsChanged()
{
    for (auto *observer : std::vector<SurfaceObserver *>(m_observers)) {
        if (hasSurfaceObserver(observer))
            observer->onSurfaceWindowHintsChanged(this);
    }
}

uint64_t Surface::addMenuSource()
{
    const uint64_t id = ++m_nextMenuSource;
    m_menuSources.emplace(id, MenuAddress {});
    return id;
}

void Surface::setMenuAddress(uint64_t source, const MenuAddress &address)
{
    if (auto it = m_menuSources.find(source); it != m_menuSources.end()) {
        it->second = address;
        updateMenuAddress();
    }
}

void Surface::removeMenuSource(uint64_t source)
{
    m_menuSources.erase(source);
    updateMenuAddress();
}

void Surface::updateMenuAddress()
{
    MenuAddress address;
    for (auto it = m_menuSources.rbegin(); it != m_menuSources.rend(); ++it) {
        if (!it->second.service.empty() && !it->second.path.empty()) {
            address = it->second;
            break;
        }
    }
    if (address == m_menuAddress)
        return;
    m_menuAddress = address;
    notifyMenuChanged();
}

void Surface::setGtkMenuAddress(const GtkMenuAddress &address)
{
    if (address == m_gtkMenuAddress)
        return;
    m_gtkMenuAddress = address;
    notifyMenuChanged();
}

void Surface::setMainMenu(std::shared_ptr<MenuModel> menu)
{
    if (menu == m_mainMenu)
        return;
    m_mainMenu = std::move(menu);
    notifyMenuChanged();
}

void Surface::setDockMenu(std::shared_ptr<MenuModel> menu)
{
    if (menu == m_dockMenu)
        return;
    m_dockMenu = std::move(menu);
    notifyMenuChanged();
}

void Surface::notifyMenuChanged()
{
    for (auto *observer : std::vector<SurfaceObserver *>(m_observers)) {
        if (hasSurfaceObserver(observer))
            observer->onSurfaceMenuChanged(this);
    }
}

} // namespace cutefish::compositor
