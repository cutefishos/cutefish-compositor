// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "wm/toplevel_event_handler.h"

#include <linux/input-event-codes.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include "compositor/compositor.h"
#include "core/logging.h"
#include "input/seat.h"
#include "scene/window_animation.h"
#include "wm/resize_cursor.h"
#include "wm/snap_drag_controller.h"
#include "wm/window.h"
#include "wm/window_manager.h"
#include "wm/window_resizer.h"
#include "wm/window_snap.h"
#include "wm/window_state.h"
#include "wm/wm_event.h"

namespace cutefish::wm {

namespace {

constexpr int kHeldResizeTimeoutMs = 50;
// How close a moving window's edge may land to another window's edge and
// still pin flush against it.
constexpr int kEdgePinThreshold = 12;

bool spansOverlap(int begin, int end, int otherBegin, int otherEnd)
{
    return std::max(begin, otherBegin) < std::min(end, otherEnd);
}

// Along one axis of an edge shared by two windows: `xAxis` reads x/right and
// width, otherwise y/bottom and height.
int axisBegin(const base::Rect &rect, bool xAxis)
{
    return xAxis ? rect.x() : rect.y();
}

int axisEnd(const base::Rect &rect, bool xAxis)
{
    return xAxis ? rect.right() : rect.bottom();
}

void setAxisBegin(base::Rect &rect, bool xAxis, int value)
{
    if (xAxis)
        rect.setX(value);
    else
        rect.setY(value);
}

void setAxisSize(base::Rect &rect, bool xAxis, int value)
{
    if (xAxis)
        rect.setWidth(value);
    else
        rect.setHeight(value);
}

int minimumAxisSize(Window *window, bool xAxis)
{
    const base::Size size = window->minimumOuterSize();
    return std::max(1, xAxis ? size.width() : size.height());
}

// Zero when the window has no maximum along the axis.
int maximumAxisSize(Window *window, bool xAxis)
{
    const base::Size size = window->maximumOuterSize();
    return xAxis ? size.width() : size.height();
}

scene::WindowAnimation *animationFor(Window *window)
{
    return dynamic_cast<scene::WindowAnimation *>(window->node());
}

void crossFade(Window *window, const base::Rect &from, scene::WindowAnimation::Type type)
{
    scene::WindowAnimation *animation = animationFor(window);
    if (animation && from != window->bounds())
        animation->start(type, from, window->bounds());
}

} // namespace

ToplevelEventHandler::ToplevelEventHandler(WindowManager *manager)
    : m_manager(manager)
    , m_snapController(std::make_unique<SnapDragController>(manager))
{
}

ToplevelEventHandler::~ToplevelEventHandler()
{
    m_frameStarted.reset();
}

Window *ToplevelEventHandler::draggedWindow() const
{
    return m_resizer ? m_resizer->window() : nullptr;
}

ResizeEdge ToplevelEventHandler::draggedEdge() const
{
    return m_resizer ? m_resizer->edge() : ResizeEdge::None;
}

bool ToplevelEventHandler::beginMove(Window *window, const base::PointF &pointerPosition,
                                     std::optional<int32_t> touchId)
{
    return beginDrag(window, ResizeEdge::None, pointerPosition, touchId);
}

bool ToplevelEventHandler::beginResize(Window *window, ResizeEdge edge,
                                       const base::PointF &pointerPosition,
                                       std::optional<int32_t> touchId)
{
    if (edge == ResizeEdge::None || !window || !window->isResizable())
        return false;
    return beginDrag(window, edge, pointerPosition, touchId);
}

bool ToplevelEventHandler::beginDrag(Window *window, ResizeEdge edge,
                                     const base::PointF &pointerPosition,
                                     std::optional<int32_t> touchId)
{
    if (!window || window->isPopup() || m_resizer)
        return false;

    WindowState *state = window->state();
    if (state->isMinimized() || state->isFullscreen())
        return false;

    base::Rect restoreBounds;
    if (edge == ResizeEdge::None && !state->isNormal())
        restoreBounds = state->restoreBounds();

    m_initialStateType = state->stateType();
    m_initialRestoreBounds = state->restoreBounds();

    m_resizer = std::make_unique<WindowResizer>(window, pointerPosition, edge,
                                                m_manager->workAreaFor(window), restoreBounds,
                                                m_manager->visibleAreaFor(window));
    m_touchId = touchId;
    CF_DEBUG(cfInputTransitions) << "drag begin target" << window << "edge" << toString(edge)
                                << (touchId ? "touch point" : "pointer") << touchId.value_or(-1);
    window->setDraggedInternal(true);
    window->setResizingInternal(edge != ResizeEdge::None);
    m_resizeNeighbors.clear();
    for (Window *neighbor : edgeNeighbors(window, edge))
        m_resizeNeighbors.push_back({neighbor->id(), neighbor->bounds()});
    if (edge == ResizeEdge::None)
        m_snapController->begin(window, pointerPosition);
    CF_DEBUG(cfCompositor) << "drag started:" << toString(edge) << "from"
                          << window->bounds();
    if (auto *seat = m_manager->seat()) {
        if (touchId) {
            // The client asked to be moved by this point; the rest of the sequence belongs to the drag.
            seat->takeTouchPoint(*touchId);
        } else {
            seat->setCursorOverride(edge == ResizeEdge::None ? input::CursorShape::Grabbing
                                                             : resizeCursor(edge));
            // The client must drop its pointer state before restore changes its hit regions.
            seat->clearPointerFocus();
        }
    }
    return true;
}

bool ToplevelEventHandler::onPointerMotion(const base::PointF &location)
{
    if (!m_resizer)
        return false;
    if (!m_touchId)
        drag(location);
    return true;
}

bool ToplevelEventHandler::onTouchMotion(int32_t id, const base::PointF &location)
{
    if (!m_resizer || m_touchId != id)
        return false;
    drag(location);
    return true;
}

bool ToplevelEventHandler::onTouchUp(int32_t id)
{
    if (!m_resizer || m_touchId != id)
        return false;
    CF_DEBUG(cfInputTransitions) << "drag terminating touch up target" << draggedWindow();
    completeDrag(DragResult::Success);
    return true;
}

void ToplevelEventHandler::onTouchCancel()
{
    if (isTouchDrag())
        completeDrag(DragResult::Success);
}

void ToplevelEventHandler::drag(const base::PointF &location)
{
    compositor::Compositor *compositor = m_manager->compositor();
    if (!m_resizer->isResize() || !compositor) {
        applyMotion(location);
        return;
    }
    if (m_holdingResize) {
        m_heldResize = location;
        return;
    }
    if (!m_frameStarted) {
        m_frameStarted = compositor->frameStarted.connect([this](double) {
            releaseHeldResize();
        });
    }
    holdResize();
    applyMotion(location);
}

void ToplevelEventHandler::holdResize()
{
    m_holdingResize = true;
    m_manager->runLater(std::chrono::milliseconds(kHeldResizeTimeoutMs), [this] {
        releaseHeldResize();
    });
}

void ToplevelEventHandler::releaseHeldResize()
{
    m_holdingResize = false;
    const auto location = std::exchange(m_heldResize, std::nullopt);
    if (!location || !m_resizer)
        return;
    holdResize();
    applyMotion(*location);
}

std::vector<Window *> ToplevelEventHandler::edgeNeighbors(Window *window, ResizeEdge edge) const
{
    std::vector<Window *> neighbors;
    if (!window || edge == ResizeEdge::None)
        return neighbors;

    const base::Rect workArea = m_manager->workAreaFor(window);
    const base::Rect bounds = window->bounds();
    const auto eligible = [&](Window *other, bool xAxis, int shared) {
        if (other == window || !other->isResizable() || other->isPopup() || !other->isVisible())
            return false;
        const WindowStateType type = other->state()->stateType();
        if (type == WindowStateType::Maximized || type == WindowStateType::Fullscreen
            || type == WindowStateType::Minimized)
            return false;
        if (m_manager->workAreaFor(other) != workArea)
            return false;
        const base::Rect otherBounds = other->bounds();
        if (otherBounds.isEmpty()
            || (axisBegin(otherBounds, xAxis) != shared && axisEnd(otherBounds, xAxis) != shared))
            return false;
        if (isSnappedStateType(type)) {
            // A snapped neighbour only follows along its inner vertical edge,
            // full height against the work area's own edge; any other move
            // would leave its snapped bounds invalid.
            const bool primaryInner = type == WindowStateType::PrimarySnapped
                    && otherBounds.right() == shared && otherBounds.x() == workArea.x();
            const bool secondaryInner = type == WindowStateType::SecondarySnapped
                    && otherBounds.x() == shared && otherBounds.right() == workArea.right();
            const bool fullHeight = otherBounds.y() == workArea.y()
                    && otherBounds.height() == workArea.height();
            if (!xAxis || (edge != ResizeEdge::Left && edge != ResizeEdge::Right) || !fullHeight
                || (!primaryInner && !secondaryInner))
                return false;
        }
        return true;
    };

    // Every window with an edge on the dragged edge's line, chained by
    // overlapping spans along it: dragging one link of the line moves the
    // whole line, on both sides of it.
    const auto collect = [&](bool xAxis) {
        if (xAxis ? !changesWidth(edge) : !changesHeight(edge))
            return;
        const int shared = (xAxis ? isRightEdge(edge) : isBottomEdge(edge))
                ? axisEnd(bounds, xAxis)
                : axisBegin(bounds, xAxis);
        std::vector<Window *> group {window};
        for (bool added = true; added;) {
            added = false;
            for (Window *other : m_manager->windows()) {
                if (std::find(group.begin(), group.end(), other) != group.end()
                    || !eligible(other, xAxis, shared))
                    continue;
                const base::Rect otherBounds = other->bounds();
                const bool chained = std::any_of(group.begin(), group.end(), [&](Window *member) {
                    const base::Rect memberBounds = member->bounds();
                    return spansOverlap(axisBegin(otherBounds, !xAxis), axisEnd(otherBounds, !xAxis),
                                        axisBegin(memberBounds, !xAxis), axisEnd(memberBounds, !xAxis));
                });
                if (!chained)
                    continue;
                group.push_back(other);
                added = true;
            }
        }
        for (Window *member : group) {
            if (member != window
                && std::find(neighbors.begin(), neighbors.end(), member) == neighbors.end())
                neighbors.push_back(member);
        }
    };
    collect(true);
    collect(false);
    return neighbors;
}

base::Rect ToplevelEventHandler::pinnedForMove(Window *window, const base::Rect &bounds) const
{
    const base::Rect output = m_manager->outputBoundsFor(window);
    std::optional<int> bestX;
    std::optional<int> bestY;
    const auto consider = [](int delta, std::optional<int> &best) {
        if (delta == 0 || std::abs(delta) > kEdgePinThreshold)
            return;
        if (!best || std::abs(delta) < std::abs(*best))
            best = delta;
    };
    // The work area's edges: the monitor's on free sides, the dock's or
    // panel's boundary where one claims a strip.
    const base::Rect workArea = m_manager->workAreaFor(window, bounds);
    if (!workArea.isEmpty()) {
        consider(workArea.left() - bounds.x(), bestX);
        consider(workArea.right() - bounds.right(), bestX);
        consider(workArea.top() - bounds.y(), bestY);
        consider(workArea.bottom() - bounds.bottom(), bestY);
    }
    for (Window *other : m_manager->windows()) {
        if (other == window || other->isPopup() || other->isShellWindow() || !other->isVisible()
            || other->state()->isMinimized())
            continue;
        if (!output.isEmpty() && m_manager->outputBoundsFor(other) != output)
            continue;
        const base::Rect otherBounds = other->bounds();
        if (otherBounds.isEmpty())
            continue;
        // Flush against, or aligned with, one of its vertical edges.
        if (spansOverlap(bounds.y(), bounds.bottom(), otherBounds.y(), otherBounds.bottom())) {
            consider(otherBounds.right() - bounds.x(), bestX);
            consider(otherBounds.x() - bounds.right(), bestX);
            consider(otherBounds.x() - bounds.x(), bestX);
            consider(otherBounds.right() - bounds.right(), bestX);
        }
        if (spansOverlap(bounds.x(), bounds.right(), otherBounds.x(), otherBounds.right())) {
            consider(otherBounds.bottom() - bounds.y(), bestY);
            consider(otherBounds.y() - bounds.bottom(), bestY);
            consider(otherBounds.y() - bounds.y(), bestY);
            consider(otherBounds.bottom() - bounds.bottom(), bestY);
        }
    }
    base::Rect pinned = bounds;
    if (bestX)
        pinned.moveLeft(bounds.x() + *bestX);
    if (bestY)
        pinned.moveTop(bounds.y() + *bestY);
    return pinned;
}

bool ToplevelEventHandler::applySharedEdges(Window *window)
{
    if (m_resizeNeighbors.empty() || !m_resizer)
        return true;
    const base::Rect initial = m_resizer->initialBounds();
    const ResizeEdge edge = m_resizer->edge();
    const std::vector<ResizeNeighbor> neighbors = m_resizeNeighbors;

    // One axis of the shared edge: the edge's coordinate is clamped by every
    // window on it, then each window's near edge moves to it while its far
    // edge stays. False when a bounds change ended the drag.
    const auto applyAxis = [&](bool xAxis) {
        if (xAxis ? !changesWidth(edge) : !changesHeight(edge))
            return true;
        const bool draggedBefore = xAxis ? isRightEdge(edge) : isBottomEdge(edge);
        const int initialShared = draggedBefore ? axisEnd(initial, xAxis) : axisBegin(initial, xAxis);
        int lo = std::numeric_limits<int>::min() / 2;
        int hi = std::numeric_limits<int>::max() / 2;
        const auto constrain = [&](Window *side, const base::Rect &sideInitial, bool before) {
            const int begin = axisBegin(sideInitial, xAxis);
            const int end = axisEnd(sideInitial, xAxis);
            const int minimum = minimumAxisSize(side, xAxis);
            const int maximum = maximumAxisSize(side, xAxis);
            if (before) {
                lo = std::max(lo, begin + minimum);
                if (maximum > 0)
                    hi = std::min(hi, begin + maximum);
            } else {
                hi = std::min(hi, end - minimum);
                if (maximum > 0)
                    lo = std::max(lo, end - maximum);
            }
        };
        constrain(window, initial, draggedBefore);
        struct Side {
            const ResizeNeighbor *neighbor;
            bool before;
        };
        // This axis's chain along the line, as in edgeNeighbors: a neighbour
        // captured for the other axis, or only corner-touching this one, is
        // not moved along it.
        std::vector<Side> sides;
        std::vector<base::Rect> chained {initial};
        for (bool added = true; added;) {
            added = false;
            for (const ResizeNeighbor &neighbor : neighbors) {
                const base::Rect &bounds = neighbor.initialBounds;
                const bool onLine = axisBegin(bounds, xAxis) == initialShared
                        || axisEnd(bounds, xAxis) == initialShared;
                const bool link = std::any_of(chained.begin(), chained.end(), [&](const base::Rect &member) {
                    return spansOverlap(axisBegin(bounds, !xAxis), axisEnd(bounds, !xAxis),
                                        axisBegin(member, !xAxis), axisEnd(member, !xAxis));
                });
                if (!onLine || !link
                    || std::find_if(sides.begin(), sides.end(), [&](const Side &side) {
                           return side.neighbor == &neighbor;
                       }) != sides.end())
                    continue;
                const bool before = axisEnd(bounds, xAxis) == initialShared;
                if (Window *other = m_manager->windowById(neighbor.id))
                    constrain(other, bounds, before);
                sides.push_back({&neighbor, before});
                chained.push_back(bounds);
                added = true;
            }
        }
        if (lo > hi)
            return true;
        const int desired = draggedBefore ? axisEnd(window->bounds(), xAxis)
                                          : axisBegin(window->bounds(), xAxis);
        const int at = std::clamp(desired, lo, hi);

        base::Rect draggedBounds = window->bounds();
        if (draggedBefore) {
            // From the initial edge, not the current one: a client rounding
            // its size to a grid shifts this edge a little on every commit,
            // and measuring from it would accumulate the difference.
            setAxisBegin(draggedBounds, xAxis, axisBegin(initial, xAxis));
            setAxisSize(draggedBounds, xAxis, at - axisBegin(draggedBounds, xAxis));
        } else {
            setAxisBegin(draggedBounds, xAxis, at);
            setAxisSize(draggedBounds, xAxis, axisEnd(initial, xAxis) - at);
        }
        window->setBounds(draggedBounds);
        if (!m_resizer)
            return false;
        for (const Side &side : sides) {
            Window *other = m_manager->windowById(side.neighbor->id);
            if (!other)
                continue;
            base::Rect bounds = other->bounds();
            if (side.before) {
                setAxisBegin(bounds, xAxis, axisBegin(side.neighbor->initialBounds, xAxis));
                setAxisSize(bounds, xAxis, at - axisBegin(bounds, xAxis));
            } else {
                setAxisBegin(bounds, xAxis, at);
                setAxisSize(bounds, xAxis, axisEnd(side.neighbor->initialBounds, xAxis) - at);
            }
            other->setBounds(bounds);
            if (!m_resizer)
                return false;
            if (auto *animation = animationFor(other))
                animation->setDragTarget(bounds);
        }
        return true;
    };

    return applyAxis(true) && applyAxis(false);
}

void ToplevelEventHandler::applyMotion(const base::PointF &location)
{
    const bool hadMoved = m_resizer->hasMovedOrResized();
    Window *window = m_resizer->window();
    const base::Rect previousBounds = window->bounds();
    if (!m_resizer->isResize()) {
        const base::Rect pointer(int(std::floor(location.x())), int(std::floor(location.y())),
                                 1, 1);
        m_resizer->setAreas(m_manager->workAreaFor(window, pointer),
                            m_manager->visibleAreaFor(window, pointer));
    }
    m_resizer->drag(location);
    // A client-facing callback can end the drag or destroy the window from inside that call.
    if (!m_resizer)
        return;

    // A moved window pins flush to another window's edge when it lands
    // within the threshold of it.
    if (!m_resizer->isResize()) {
        const base::Rect pinned = pinnedForMove(window, window->bounds());
        if (pinned != window->bounds()) {
            window->setBounds(pinned);
            if (!m_resizer)
                return;
        }
    }

    // Dragging a shared edge resizes every window pinned along it: the edge
    // moves, neither side's outer edge does.
    if (!applySharedEdges(window))
        return;

    if (!hadMoved && m_resizer->hasMovedOrResized() && !m_resizer->restoreBounds().isEmpty()) {
        window->state()->clearRestoreBounds();
        // Before the restored look is announced, which makes the shell surface hold the cross-fade.
        crossFade(window, previousBounds, scene::WindowAnimation::Type::DragBounds);
        window->setRestoringFromDragInternal(true);
        if (!m_resizer)
            return;
    } else if (auto *animation = animationFor(window)) {
        animation->setDragTarget(window->bounds());
    }

    // A maximized client has to keep the size it is given, so a resize makes it normal at once.
    if (!hadMoved && m_resizer->hasMovedOrResized() && m_resizer->isResize()
        && window->state()->isMaximized()) {
        window->state()->clearRestoreBounds();
        window->setRestoringFromDragInternal(true);
        if (!m_resizer)
            return;
    }

    if (!m_resizer->isResize() && m_resizer->hasMovedOrResized())
        m_snapController->update(location);
}

bool ToplevelEventHandler::onPointerButtonReleased()
{
    if (!m_resizer)
        return false;
    if (m_touchId)
        return true;
    CF_DEBUG(cfInputTransitions) << "drag terminating release target" << draggedWindow();
    completeDrag(DragResult::Success);
    return true;
}

bool ToplevelEventHandler::onKeyPressed(uint32_t evdevCode)
{
    if (!m_resizer || evdevCode != KEY_ESC)
        return false;
    completeDrag(DragResult::Revert);
    return true;
}

void ToplevelEventHandler::settleDrag(WindowResizer *resizer, SnapType snapped,
                                      const base::Rect &initialRestoreBounds)
{
    if (!resizer->hasMovedOrResized())
        return;

    Window *window = resizer->window();
    WindowState *state = window->state();

    if (state->stateType() != m_initialStateType)
        return;

    if (snapped != SnapType::None) {
        if (!state->hasRestoreBounds()) {
            state->setRestoreBounds(initialRestoreBounds.isEmpty() ? resizer->initialBounds()
                                                                   : initialRestoreBounds);
        }
        switch (snapped) {
        case SnapType::Primary:
            window->snapPrimary();
            break;
        case SnapType::Secondary:
            window->snapSecondary();
            break;
        case SnapType::Maximize:
            window->maximize();
            break;
        case SnapType::None:
            break;
        }
        if (state->stateType() == snapStateType(snapped)) {
            const base::Rect dragged = window->bounds();
            state->onEvent(WMEvent(WMEventType::WorkAreaChanged));
            crossFade(window, dragged, scene::WindowAnimation::Type::Bounds);
        }
        return;
    }

    if (state->isNormal()) {
        state->clearRestoreBounds();
        return;
    }

    if (state->isSnapped() && resizer->isResize()
        && areBoundsValidSnappedBounds(state->stateType(), window->bounds(),
                                       m_manager->workAreaFor(window))) {
        return;
    }
    state->saveCurrentBoundsForRestore();
    state->onEvent(WMEvent(WMEventType::Normal));
}

void ToplevelEventHandler::completeDrag(DragResult result)
{
    if (result == DragResult::Success)
        releaseHeldResize();
    m_heldResize.reset();
    m_holdingResize = false;
    if (!m_resizer)
        return;

    CF_DEBUG(cfInputTransitions) << "drag finish target" << draggedWindow() << "reason"
                                << (result == DragResult::Success ? "release/explicit-success"
                                            : result == DragResult::Revert
                                            ? "escape/explicit-revert"
                                            : "window-destroyed");

    // Out of the member first: callbacks below may start another drag or destroy the window.
    std::unique_ptr<WindowResizer> resizer = std::move(m_resizer);
    m_touchId.reset();
    const base::Rect initialRestoreBounds = std::exchange(m_initialRestoreBounds, base::Rect());
    const std::vector<ResizeNeighbor> neighbors = std::exchange(m_resizeNeighbors, {});
    CF_DEBUG(cfInputTransitions) << "drag capture cleared";
    const SnapType snapped = m_snapController->end();

    if (result != DragResult::WindowDestroyed) {
        Window *window = resizer->window();
        if (result == DragResult::Revert) {
            resizer->revertDrag();
            if (auto *animation = animationFor(window))
                animation->setDragTarget(window->bounds());
            if (!initialRestoreBounds.isEmpty())
                window->state()->setRestoreBounds(initialRestoreBounds);
            for (const ResizeNeighbor &neighbor : neighbors) {
                if (Window *other = m_manager->windowById(neighbor.id))
                    other->setBounds(neighbor.initialBounds);
            }
        } else {
            resizer->completeDrag();
            settleDrag(resizer.get(), snapped, initialRestoreBounds);
        }
        // After the state change, so the window is never drawn tiled at the drag's bounds.
        window->setRestoringFromDragInternal(false);
        window->setResizingInternal(false);
        window->setDraggedInternal(false);
    }

    // Completion callbacks may already have started another drag.
    if (!m_resizer) {
        if (auto *seat = m_manager->seat())
            seat->setCursorOverride(std::nullopt);
    }
}

void ToplevelEventHandler::onWindowRemoving(Window *window)
{
    std::erase_if(m_resizeNeighbors,
                  [window](const ResizeNeighbor &neighbor) { return neighbor.id == window->id(); });
    if (m_resizer && m_resizer->window() == window)
        completeDrag(DragResult::WindowDestroyed);
}

} // namespace cutefish::wm
