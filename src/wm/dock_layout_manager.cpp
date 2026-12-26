// Copyright 2012 The Chromium Authors
// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ash/shelf/shelf_layout_manager.{h,cc}
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "wm/dock_layout_manager.h"

#include <algorithm>
#include <cmath>

#include "compositor/compositor.h"
#include "compositor/surface.h"
#include "input/pointer_constraint_delegate.h"
#include "input/seat.h"
#include "scene/node.h"
#include "wm/activation.h"
#include "wm/overview/overview_controller.h"
#include "wm/window.h"
#include "wm/window_manager.h"

namespace cutefish::wm {

namespace {

bool isEdgeSurface(const Window *window)
{
    return (window->role() == WindowRole::Dock || window->role() == WindowRole::Panel)
            && !window->isPopup();
}

bool isWorkspaceWindow(const Window *window)
{
    return window->role() == WindowRole::Normal && !window->isPopup() && window->isVisible();
}

bool isFullscreenOrOverFullscreen(const Window *window)
{
    for (; window; window = window->transientParent()) {
        if (window->stateType() == WindowStateType::Fullscreen)
            return true;
    }
    return false;
}

ScreenEdge edgeFor(const base::Rect &bounds, const base::Rect &output)
{
    if (bounds.width() >= bounds.height()) {
        return bounds.top() - output.top() < output.bottom() - bounds.bottom() ? ScreenEdge::Top
                                                                                : ScreenEdge::Bottom;
    }
    return bounds.left() - output.left() < output.right() - bounds.right() ? ScreenEdge::Left
                                                                            : ScreenEdge::Right;
}

base::Rect reachedBounds(const Window *dock, ScreenEdge edge)
{
    base::Rect bounds = dock->bounds();
    const int reach = dock->edgeReach();
    if (reach <= 0)
        return bounds;
    switch (edge) {
    case ScreenEdge::Top:
        bounds.setBottom(std::min(bounds.bottom(), bounds.top() + reach));
        break;
    case ScreenEdge::Bottom:
        bounds.setTop(std::max(bounds.top(), bounds.bottom() - reach));
        break;
    case ScreenEdge::Left:
        bounds.setRight(std::min(bounds.right(), bounds.left() + reach));
        break;
    case ScreenEdge::Right:
        bounds.setLeft(std::max(bounds.left(), bounds.right() - reach));
        break;
    }
    return bounds;
}

base::Point hiddenOffset(const base::Rect &bounds, const base::Rect &output, ScreenEdge edge)
{
    switch (edge) {
    case ScreenEdge::Top:
        return base::Point(0, output.top() - bounds.bottom());
    case ScreenEdge::Bottom:
        return base::Point(0, output.bottom() - bounds.top());
    case ScreenEdge::Left:
        return base::Point(output.left() - bounds.right(), 0);
    case ScreenEdge::Right:
        return base::Point(output.right() - bounds.left(), 0);
    }
    return base::Point();
}

base::Rect revealStrip(const base::Rect &output, ScreenEdge edge)
{
    const int px = DockLayoutManager::kRevealStripPx;
    switch (edge) {
    case ScreenEdge::Top:
        return base::Rect(output.left(), output.top(), output.width(), px);
    case ScreenEdge::Bottom:
        return base::Rect(output.left(), output.bottom() - px, output.width(), px);
    case ScreenEdge::Left:
        return base::Rect(output.left(), output.top(), px, output.height());
    case ScreenEdge::Right:
        return base::Rect(output.right() - px, output.top(), px, output.height());
    }
    return base::Rect();
}

base::Rect shownRegion(const base::Rect &bounds, const base::Rect &output, ScreenEdge edge)
{
    base::Rect region = bounds;
    switch (edge) {
    case ScreenEdge::Top:
        region.setTop(output.top());
        break;
    case ScreenEdge::Bottom:
        region.setBottom(output.bottom());
        break;
    case ScreenEdge::Left:
        region.setLeft(output.left());
        break;
    case ScreenEdge::Right:
        region.setRight(output.right());
        break;
    }
    return region;
}

double easeOut(double t)
{
    t = std::clamp(t, 0.0, 1.0);
    return 1 - std::pow(1 - t, 3);
}

} // namespace

DockLayoutManager::DockLayoutManager(WindowManager *manager)
    : m_manager(manager)
{
    m_managerSignals.push_back(m_manager->windowAdded.connect([this](Window *window) {
        onWindowAdded(window);
    }));
    m_managerSignals.push_back(m_manager->windowRemoved.connect([this](Window *window) {
        onWindowRemoved(window);
    }));
    m_managerSignals.push_back(m_manager->activeWindowChanged.connect([this](Window *) {
        update();
    }));
    m_managerSignals.push_back(m_manager->pointerMoved.connect([this](const base::PointF &location) {
        onPointerMoved(location);
    }));
    if (input::Seat *seat = m_manager->seat()) {
        m_pointer = seat->pointerLocation();
        m_managerSignals.push_back(seat->pointerConstraints()->activeChanged.connect([this] {
            update();
        }));
    }
    for (Window *window : m_manager->windows())
        window->addObserver(this);
}

DockLayoutManager::~DockLayoutManager()
{
    for (Window *window : m_manager->windows()) {
        if (window->hasObserver(this))
            window->removeObserver(this);
    }
}

void DockLayoutManager::setBehavior(DockAutoHideBehavior behavior)
{
    if (behavior == m_behavior)
        return;
    m_behavior = behavior;
    update();
}

void DockLayoutManager::setSessionStarting(bool starting)
{
    if (starting == m_sessionStarting)
        return;
    m_sessionStarting = starting;
    update();
}

void DockLayoutManager::setSessionEnding(bool ending)
{
    if (ending == m_sessionEnding)
        return;
    m_sessionEnding = ending;
    update();
}

DockVisibilityState DockLayoutManager::visibilityState(const Window *dock) const
{
    const Dock *entry = dockFor(dock);
    return entry ? entry->visibility : DockVisibilityState::Visible;
}

DockAutoHideState DockLayoutManager::autoHideState(const Window *dock) const
{
    const Dock *entry = dockFor(dock);
    return entry ? entry->autoHide : DockAutoHideState::Shown;
}

bool DockLayoutManager::isSliding(const Window *dock) const
{
    const Dock *entry = dockFor(dock);
    return entry && entry->sliding;
}

DockLayoutManager::Dock *DockLayoutManager::dockFor(Window *window)
{
    const auto it = m_docks.find(window);
    return it == m_docks.end() ? nullptr : it->second.get();
}

const DockLayoutManager::Dock *DockLayoutManager::dockFor(const Window *window) const
{
    const auto it = m_docks.find(const_cast<Window *>(window));
    return it == m_docks.end() ? nullptr : it->second.get();
}

const Window *DockLayoutManager::topmostWindowFor(const base::Rect &output) const
{
    const auto &windows = m_manager->windows();
    auto onOutput = [&](const Window *window) {
        return isWorkspaceWindow(window) && m_manager->outputBoundsFor(window) == output;
    };

    const Window *active = m_manager->activation()->activeWindow();
    if (active && onOutput(active))
        return active;
    for (auto it = windows.rbegin(); it != windows.rend(); ++it) {
        if (onOutput(*it))
            return *it;
    }
    return nullptr;
}

WorkspaceState DockLayoutManager::workspaceStateFor(const base::Rect &output) const
{
    const Window *topmost = topmostWindowFor(output);
    if (topmost && isFullscreenOrOverFullscreen(topmost))
        return WorkspaceState::Fullscreen;

    if (m_manager->hasMaximizedWindow(output))
        return WorkspaceState::Maximized;
    return WorkspaceState::Default;
}

Window *DockLayoutManager::fullscreenWindowFor(const base::Rect &output) const
{
    for (Window *window = m_manager->activation()->activeWindow(); window; window = window->transientParent()) {
        if (window->stateType() == WindowStateType::Fullscreen)
            return m_manager->outputBoundsFor(window) == output ? window : nullptr;
    }
    return nullptr;
}

bool DockLayoutManager::fullscreenCapturesPointer(const base::Rect &output) const
{
    input::Seat *seat = m_manager->seat();
    const auto *constraint = seat ? seat->pointerConstraints()->active() : nullptr;
    if (!constraint)
        return false;
    const Window *fullscreen = fullscreenWindowFor(output);
    return fullscreen && m_manager->windowForSurface(constraint->constrainedSurface()) == fullscreen;
}

bool DockLayoutManager::isLaunchpadShowing(const base::Rect &output) const
{
    const auto &windows = m_manager->windows();
    return std::any_of(windows.begin(), windows.end(), [&](const Window *window) {
        return window->role() == WindowRole::Launchpad && !window->isPopup() && window->isVisible()
                && m_manager->outputBoundsFor(window) == output;
    });
}

DockVisibilityState DockLayoutManager::computeVisibility(const Window *dock,
                                                         const base::Rect &output) const
{
    WorkspaceState workspace = workspaceStateFor(output);
    // In overview the dock behaves as on an empty desktop: fullscreen
    // and maximized windows no longer obstruct it, only the dock's own
    // visibility preference decides (Never shown, Always hidden).
    if (dock->role() == WindowRole::Dock && m_overviewProgress > 0)
        workspace = WorkspaceState::Default;
    if (isAwayForSession() || workspace == WorkspaceState::Fullscreen)
        return DockVisibilityState::AutoHide;
    if (dock->role() == WindowRole::Panel)
        return DockVisibilityState::Visible;
    switch (m_behavior) {
    case DockAutoHideBehavior::Never:
        return DockVisibilityState::Visible;
    case DockAutoHideBehavior::Always:
        return DockVisibilityState::AutoHide;
    case DockAutoHideBehavior::WhenObstructed:
        return workspace == WorkspaceState::Maximized ? DockVisibilityState::AutoHide
                                                      : DockVisibilityState::Visible;
    }
    return DockVisibilityState::Visible;
}

DockAutoHideState DockLayoutManager::computeAutoHideState(const Window *dock, const Dock &entry,
                                                          const base::Rect &output, bool revealing) const
{
    if (entry.visibility != DockVisibilityState::AutoHide)
        return DockAutoHideState::Shown;

    if (isAwayForSession())
        return DockAutoHideState::Hidden;

    if (isLaunchpadShowing(output))
        return DockAutoHideState::Shown;

    const auto &children = dock->transientChildren();
    if (std::any_of(children.begin(), children.end(), [](const Window *child) {
            return child->isVisible();
        })) {
        return DockAutoHideState::Shown;
    }

    if (dock->role() == WindowRole::Dock && fullscreenCapturesPointer(output))
        return DockAutoHideState::Hidden;

    if (isTopBar(dock, entry, output)) {
        const Window *fullscreen = fullscreenWindowFor(output);
        if (!fullscreen || !fullscreen->rootSurface() || !fullscreen->rootSurface()->hasFullscreenBars())
            return DockAutoHideState::Hidden;
    }

    if (m_pointer) {
        base::Rect region = shownRegion(reachedBounds(dock, entry.edge), output, entry.edge);
        if (isTopBar(dock, entry, output))
            region.setBottom(region.bottom() + fullscreenWindowFor(output)->rootSurface()->fullscreenBarsHeight());
        if (revealing && region.contains(m_pointer->toPoint()))
            return DockAutoHideState::Shown;
        if (revealStrip(output, entry.edge).contains(m_pointer->toPoint()))
            return DockAutoHideState::Shown;
    }

    return DockAutoHideState::Hidden;
}

void DockLayoutManager::update()
{
    m_manager->updateWorkAreas();
    for (Window *window : m_manager->windows()) {
        if (window->role() == WindowRole::Desktop)
            window->setPresentationHidden(m_sessionEnding);
        if (!isEdgeSurface(window))
            continue;
        auto &entry = m_docks[window];
        if (!entry) {
            entry = std::make_unique<Dock>();
            entry->autoHideTimer.setSingleShot(true);
            entry->autoHideTimer.setInterval(std::chrono::milliseconds(kAutoHideDelayMs));
            entry->autoHideTimer.onTimeout = [this, window] {
                updateAutoHideStateNow(window);
            };
            enter(window, *entry);
        }
        updateDock(window, *entry);
    }
}

void DockLayoutManager::enter(Window *dock, Dock &entry)
{
    const base::Rect output = m_manager->outputBoundsFor(dock);
    if (output.isEmpty())
        return;
    entry.edge = edgeFor(dock->bounds(), output);
    entry.visibility = computeVisibility(dock, output);
    entry.autoHide = computeAutoHideState(dock, entry, output, false);
    m_manager->setDockHidden(dock, entry.autoHide == DockAutoHideState::Hidden);
    entry.offset = hiddenOffset(reachedBounds(dock, entry.edge), output, entry.edge);
    entry.parked = true;
    present(dock, entry);
    if (entry.autoHide == DockAutoHideState::Shown)
        slideTo(dock, entry, base::Point());
}

void DockLayoutManager::updateAutoHideStateNow(Window *dock)
{
    Dock *entry = dockFor(dock);
    if (!entry || !m_manager->hasWindow(dock))
        return;
    const base::Rect output = m_manager->outputBoundsFor(dock);
    if (output.isEmpty())
        return;
    const DockAutoHideState autoHide = computeAutoHideState(dock, *entry, output, true);
    if (autoHide != entry->autoHide)
        applyAutoHideState(dock, *entry, autoHide);
}

void DockLayoutManager::updateDock(Window *dock, Dock &entry)
{
    const base::Rect output = m_manager->outputBoundsFor(dock);
    if (output.isEmpty())
        return;
    entry.edge = edgeFor(dock->bounds(), output);
    entry.visibility = computeVisibility(dock, output);

    const bool wasPointerOver = entry.pointerOver;
    entry.pointerOver = m_pointer
            && (shownRegion(reachedBounds(dock, entry.edge), output, entry.edge).contains(m_pointer->toPoint())
                || revealStrip(output, entry.edge).contains(m_pointer->toPoint()));

    if (entry.visibility == DockVisibilityState::AutoHide
        && entry.autoHide == DockAutoHideState::Shown && wasPointerOver && !entry.pointerOver) {
        entry.autoHideTimer.start();
    }

    const bool revealing =
            entry.autoHide == DockAutoHideState::Shown || entry.autoHideTimer.isActive();
    const DockAutoHideState autoHide = computeAutoHideState(dock, entry, output, revealing);
    const bool applying = autoHide != entry.autoHide
            && (entry.visibility == DockVisibilityState::Visible
                || (!entry.autoHideTimer.isActive() && autoHide == DockAutoHideState::Hidden));
    if (!applying)
        updateReveal(dock, entry);
    if (autoHide == entry.autoHide) {
        if (autoHide == DockAutoHideState::Hidden || entry.pointerOver)
            entry.autoHideTimer.stop();
        if (autoHide == DockAutoHideState::Hidden)
            slideTo(dock, entry, hiddenOffset(reachedBounds(dock, entry.edge), output, entry.edge));
        return;
    }
    if (entry.visibility == DockVisibilityState::Visible) {
        entry.autoHideTimer.stop();
        applyAutoHideState(dock, entry, autoHide);
        return;
    }
    if (entry.autoHideTimer.isActive())
        return;
    if (autoHide == DockAutoHideState::Shown)
        entry.autoHideTimer.start();
    else
        applyAutoHideState(dock, entry, autoHide);
}

void DockLayoutManager::applyAutoHideState(Window *dock, Dock &entry, DockAutoHideState state)
{
    entry.autoHide = state;
    m_manager->setDockHidden(dock, state == DockAutoHideState::Hidden);
    const base::Rect output = m_manager->outputBoundsFor(dock);
    slideTo(dock, entry,
            state == DockAutoHideState::Hidden ? hiddenOffset(reachedBounds(dock, entry.edge), output, entry.edge)
                                               : base::Point());
    updateReveal(dock, entry);
    present(dock, entry);
}

bool DockLayoutManager::isTopBar(const Window *dock, const Dock &entry, const base::Rect &output) const
{
    return dock->role() == WindowRole::Panel && entry.edge == ScreenEdge::Top
            && dock->bounds().width() >= output.width();
}

void DockLayoutManager::updateReveal(Window *dock, Dock &entry)
{
    const base::Rect output = m_manager->outputBoundsFor(dock);
    if (!isTopBar(dock, entry, output))
        return;
    Window *fullscreen = fullscreenWindowFor(output);
    const int offset = fullscreen && entry.autoHide == DockAutoHideState::Shown
            ? std::max(0, dock->bounds().bottom() - output.top())
            : 0;
    Window *previous = m_manager->windowById(entry.revealedOver);
    if (previous != fullscreen) {
        if (previous && entry.revealSent != 0)
            m_manager->fullscreenRevealChanged.emit(previous, 0, kSlideDurationMs);
        entry.revealedOver = fullscreen ? fullscreen->id() : 0;
        entry.revealSent = 0;
    }
    if (fullscreen && offset != entry.revealSent) {
        entry.revealSent = offset;
        m_manager->fullscreenRevealChanged.emit(fullscreen, offset, kSlideDurationMs);
    }

    Window *pushing = fullscreen && fullscreen->rootSurface() && fullscreen->rootSurface()->fullscreenBarsPush()
            ? fullscreen
            : nullptr;
    Window *pushed = m_manager->windowById(entry.pushed);
    if (pushed == pushing)
        return;
    if (pushed)
        pushed->setPresentationOffset(base::Point());
    entry.pushed = pushing ? pushing->id() : 0;
    present(dock, entry);
}

void DockLayoutManager::slideTo(Window *dock, Dock &entry, const base::Point &offset)
{
    if (entry.sliding ? offset == entry.slideTo : offset == entry.offset) {
        // Already there and not moving: settle the parked flag instead
        // of leaving a stale unparked state behind (e.g. after the
        // overview handback synced the offset straight to the hidden
        // placement).
        if (!entry.sliding)
            entry.parked = entry.autoHide == DockAutoHideState::Hidden;
        return;
    }
    entry.slideFrom = entry.offset;
    entry.slideStarted = -1;
    entry.sliding = true;
    entry.slideTo = offset;
    // A parked dock comes back into the scene before it moves.
    entry.parked = false;
    present(dock, entry);
    requestFrame();
}

void DockLayoutManager::setStripDriven(Window *dock, bool driven)
{
    if (driven)
        m_stripDriven.insert(dock);
    else
        m_stripDriven.erase(dock);
}

void DockLayoutManager::endStripDriven(Window *dock, bool shown)
{
    m_stripDriven.erase(dock);
    Dock *entry = dockFor(dock);
    if (!entry || !m_manager->hasWindow(dock))
        return;
    entry->sliding = false;
    entry->slideStarted = -1;
    if (shown) {
        entry->autoHide = DockAutoHideState::Shown;
        entry->offset = base::Point();
        entry->slideTo = base::Point();
        entry->parked = false;
    } else {
        entry->autoHide = DockAutoHideState::Hidden;
        entry->offset = hiddenOffset(reachedBounds(dock, entry->edge),
                                     m_manager->outputBoundsFor(dock), entry->edge);
        entry->slideTo = entry->offset;
        entry->parked = true;
    }
    present(dock, *entry);
}

void DockLayoutManager::present(Window *dock, const Dock &entry)
{
    if (m_stripDriven.count(dock))
        return;
    base::Point offset = entry.offset;
    bool hidden = entry.parked;
    if (const auto rise = m_stripRise.find(dock); rise != m_stripRise.end()) {
        // The desk strip is driving: place the dock between sunk past its
        // edge and home, whatever the slide below currently says.
        const base::Point sunk = hiddenOffset(reachedBounds(dock, entry.edge),
                                              m_manager->outputBoundsFor(dock), entry.edge);
        offset = (base::PointF(sunk) * (1.0 - rise->second)).toPoint();
        hidden = rise->second <= 0.0;
    }
    if (const auto drive = m_overviewDrives.find(dock); drive != m_overviewDrives.end()) {
        const base::Point sunk = hiddenOffset(reachedBounds(dock, entry.edge),
                                              m_manager->outputBoundsFor(dock), entry.edge);
        offset = (base::PointF(drive->second.from)
                  + base::PointF(drive->second.to - drive->second.from) * m_overviewProgress)
                         .toPoint();
        hidden = offset == sunk;
    } else if (dock->role() == WindowRole::Panel && m_overviewProgress > 0) {
        const base::Point away =
                hiddenOffset(dock->bounds(), m_manager->outputBoundsFor(dock), entry.edge);
        offset += (base::PointF(away - offset) * m_overviewProgress).toPoint();
        hidden = hidden || m_overviewProgress >= 1;
    }
    dock->setPresentationOffset(offset);
    dock->setPresentationOffsetTarget(entry.sliding ? entry.slideTo : entry.offset);
    dock->setPresentationHidden(hidden);
    if (Window *pushed = m_manager->windowById(entry.pushed)) {
        const base::Rect output = m_manager->outputBoundsFor(dock);
        const int reach = hidden ? 0 : std::max(0, dock->bounds().bottom() + offset.y() - output.top());
        pushed->setPresentationOffset(base::Point(0, reach));
    }
    if (scene::Node *node = dock->node())
        node->setEventTargetingBlocked(entry.autoHide == DockAutoHideState::Hidden);
}

void DockLayoutManager::advance(double frameTimeMs)
{
    const double overview = m_manager->overview()->shownProgress(frameTimeMs);
    const bool overviewMoved = overview != m_overviewProgress;
    m_overviewProgress = overview;
    bool sliding = false;
    for (auto &[dock, entry] : m_docks) {
        // Entering or leaving the overview changes what obstructs the
        // dock (see computeVisibility): recompute now, not whenever
        // the next activation or bounds signal happens along.
        if (overviewMoved) {
            // Handback first: at progress 0 the entry goes back to the
            // offset it had before the overview, so the recompute below
            // starts any slide from there instead of replaying its own
            // slide from a stale home offset after the lerp already
            // brought the dock back down.
            if (dock->role() == WindowRole::Dock && overview <= 0) {
                if (const auto drive = m_overviewDrives.find(dock);
                    drive != m_overviewDrives.end()) {
                    entry->offset = drive->second.from;
                    entry->sliding = false;
                    entry->slideStarted = -1;
                    m_overviewDrives.erase(drive);
                }
            }
            updateDock(dock, *entry);
            if (dock->role() == WindowRole::Dock) {
                if (overview > 0 && !m_overviewDrives.count(dock)) {
                    const bool shown = entry->visibility == DockVisibilityState::Visible;
                    m_overviewDrives[dock] = {entry->offset,
                                              shown ? base::Point()
                                                    : hiddenOffset(reachedBounds(dock, entry->edge),
                                                                   m_manager->outputBoundsFor(dock),
                                                                   entry->edge)};
                }
                if (overview >= 1) {
                    // Sync the entry to the landed placement, but keep
                    // the drive: closing the overview lerps back along
                    // the same line instead of replaying a slide.
                    if (const auto drive = m_overviewDrives.find(dock);
                        drive != m_overviewDrives.end()) {
                        entry->offset = drive->second.to;
                        entry->sliding = false;
                        entry->slideStarted = -1;
                        entry->parked = drive->second.to != base::Point();
                    }
                }
            }
        }
        if (!entry->sliding) {
            if (overviewMoved)
                present(dock, *entry);
            continue;
        }
        if (entry->slideStarted < 0)
            entry->slideStarted = frameTimeMs;
        const double progress = easeOut((frameTimeMs - entry->slideStarted) / kSlideDurationMs);
        const base::PointF travel = entry->slideTo - entry->slideFrom;
        entry->offset = entry->slideFrom + (travel * progress).toPoint();
        if (progress >= 1) {
            entry->sliding = false;
            entry->parked = entry->autoHide == DockAutoHideState::Hidden;
        } else {
            sliding = true;
        }
        present(dock, *entry);
    }
    if (sliding)
        requestFrame();
}

void DockLayoutManager::setStripRise(Window *dock, double fraction)
{
    Dock *entry = dockFor(dock);
    if (!entry || !m_manager->hasWindow(dock))
        return;
    // Kept even at 1: until the strip ends the layout state can still
    // read obstructed (the starting desk's windows are still showing),
    // and handing the placement back early would let the slide below
    // sink the dock again before the strip lands.
    m_stripRise[dock] = std::clamp(fraction, 0.0, 1.0);
    present(dock, *entry);
}

void DockLayoutManager::endStripRise(Window *dock)
{
    const auto rise = m_stripRise.find(dock);
    const double fraction = rise == m_stripRise.end() ? 1.0 : rise->second;
    m_stripRise.erase(dock);
    Dock *entry = dockFor(dock);
    if (!entry || !m_manager->hasWindow(dock))
        return;
    entry->sliding = false;
    entry->slideStarted = -1;
    if (fraction > 0.5 || entry->autoHide == DockAutoHideState::Shown) {
        // Arrived: sync home, state included, or a later update would
        // find the stale Hidden and replay the slide against it.
        entry->autoHide = DockAutoHideState::Shown;
        entry->offset = base::Point();
        entry->slideTo = base::Point();
        entry->parked = false;
    } else {
        entry->autoHide = DockAutoHideState::Hidden;
        entry->offset = hiddenOffset(reachedBounds(dock, entry->edge),
                                     m_manager->outputBoundsFor(dock), entry->edge);
        entry->slideTo = entry->offset;
        entry->parked = true;
    }
    present(dock, *entry);
}

bool DockLayoutManager::hasStripRise(const Window *dock) const
{
    return m_stripRise.count(const_cast<Window *>(dock)) != 0;
}

void DockLayoutManager::requestFrame()
{
    if (auto *compositor = m_manager->compositor())
        compositor->scheduleRepaint();
}

void DockLayoutManager::onWindowAdded(Window *window)
{
    window->addObserver(this);
    update();
}

void DockLayoutManager::onWindowRemoved(Window *window)
{
    if (window->hasObserver(this))
        window->removeObserver(this);
    if (Dock *entry = dockFor(window)) {
        if (Window *pushed = m_manager->windowById(entry->pushed))
            pushed->setPresentationOffset(base::Point());
    }
    m_docks.erase(window);
    m_stripRise.erase(window);
    m_stripDriven.erase(window);
    m_overviewDrives.erase(window);
    m_manager->setDockHidden(window, false);
    update();
}

void DockLayoutManager::onPointerMoved(const base::PointF &location)
{
    m_pointer = location;
    update();
}

void DockLayoutManager::onWindowBoundsChanged(Window *, const base::Rect &)
{
    update();
}

void DockLayoutManager::onWindowStateTypeChanged(Window *, WindowStateType)
{
    update();
}

void DockLayoutManager::onWindowVisibilityChanged(Window *, bool)
{
    update();
}

void DockLayoutManager::onWindowTransientParentChanged(Window *, Window *)
{
    update();
}

} // namespace cutefish::wm
