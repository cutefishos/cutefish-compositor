// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ash/wm/desks/desks_controller.cc and desks_util.cc
// Revision: 8abbac30b9cf2fe976422c58c000c94685648b65

#include "wm/desks/desks_controller.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "base/auto_reset.h"
#include "base/strings.h"
#include "core/logging.h"
#include "display/display_manager.h"
#include "input/seat.h"
#include "scene/slide_out_node.h"
#include "scene/window_animation.h"
#include "wm/desks/desk.h"
#include "wm/desks/desk_animation.h"
#include "wm/overview/overview_controller.h"
#include "wm/stacking.h"
#include "wm/toplevel_event_handler.h"
#include "wm/window.h"
#include "wm/window_manager.h"
#include "wm/window_state.h"

namespace cutefish::wm {

DesksController::DesksController(WindowManager *manager)
    : m_manager(manager)
{
    // There is always an active desk.
    m_shared.desks.push_back(std::make_unique<Desk>(this));
    m_shared.active = m_shared.desks.front().get();
    m_shared.active->m_active = true;
    m_manager->activation()->addObserver(this);
    m_outputsChanged = m_manager->outputsChanged.connect([this] { syncOutputs(); });
}

DesksController::~DesksController()
{
    m_outputsChanged.reset();
    m_animation.reset();
    m_finishedAnimation.reset();
    m_manager->activation()->removeObserver(this);
    for (const auto &[window, desk] : m_windowDesks)
        const_cast<Window *>(window)->removeObserver(this);
}

void DesksController::addObserver(DesksObserver *observer)
{
    if (std::find(m_observers.begin(), m_observers.end(), observer) == m_observers.end())
        m_observers.push_back(observer);
}

void DesksController::removeObserver(DesksObserver *observer)
{
    std::erase(m_observers, observer);
}

std::string DesksController::outputKey(const base::Rect &bounds) const
{
    if (!m_independent || bounds.isEmpty())
        return {};
    const auto *manager = m_manager->displayManager();
    if (manager && manager->applied()) {
        for (const auto &logical : manager->applied()->logicalDisplays) {
            if (logical.bounds != bounds)
                continue;
            if (logical.destinations.size() == 1) {
                const auto &displays = manager->applied()->physicalDisplays;
                const auto physical = std::find_if(displays.begin(), displays.end(), [&](const auto &display) {
                    return display.sessionId == logical.destinations.front();
                });
                if (physical != displays.end() && !physical->persistentKey.empty())
                    return physical->persistentKey;
            }
            return logical.waylandName;
        }
    }
    for (const auto &area : m_manager->outputAreas()) {
        if (area.bounds == bounds)
            return area.name;
    }
    return {};
}

base::Rect DesksController::boundsForGroup(const std::string &output) const
{
    for (const auto &area : m_manager->outputAreas()) {
        if (outputKey(area.bounds) == output)
            return area.bounds;
    }
    return {};
}

std::string DesksController::commandOutput() const
{
    return outputKey(m_manager->outputForNewWindow());
}

base::Rect DesksController::pointerOutput() const
{
    if (const auto *seat = m_manager->seat()) {
        for (const auto &area : m_manager->outputAreas()) {
            if (area.bounds.contains(seat->pointerLocation().toPoint()))
                return area.bounds;
        }
    }
    return m_manager->outputForNewWindow();
}

const DesksController::DeskGroup &DesksController::group(const std::string &output) const
{
    const auto it = m_outputGroups.find(output);
    return it == m_outputGroups.end() ? m_shared : it->second;
}

DesksController::DeskGroup &DesksController::ensureGroup(const std::string &output)
{
    if (output.empty())
        return m_shared;
    auto [entry, inserted] = m_outputGroups.try_emplace(output);
    DeskGroup &joined = entry->second;
    if (inserted) {
        for (const auto &desk : m_shared.desks) {
            auto copy = std::make_unique<Desk>(this, output);
            copy->m_name = desk->name();
            copy->m_nameSetByUser = desk->isNameSetByUser();
            if (desk.get() == m_shared.active) {
                joined.active = copy.get();
                copy->m_active = true;
            }
            joined.desks.push_back(std::move(copy));
        }
    }
    return joined;
}

const std::vector<std::unique_ptr<Desk>> &DesksController::desks() const
{
    return group(commandOutput()).desks;
}

const std::vector<std::unique_ptr<Desk>> &DesksController::desksForOutput(const base::Rect &bounds) const
{
    return group(outputKey(bounds)).desks;
}

Desk *DesksController::activeDesk() const
{
    return group(commandOutput()).active;
}

Desk *DesksController::activeDeskForWindow(const Window *window) const
{
    return group(outputKey(m_manager->outputBoundsFor(transientRoot(window)))).active;
}

void DesksController::setIndependent(bool independent)
{
    if (m_independent == independent)
        return;
    if (m_animation)
        m_animation->finishNow();
    if (m_switchNode && m_switchNode->isActive())
        m_switchNode->stop();
    m_swipeOutput.reset();

    const base::AutoReset modifying(m_modifying, true);
    m_independent = independent;
    if (independent) {
        for (const auto &area : m_manager->outputAreas())
            ensureGroup(outputKey(area.bounds));
    }

    const auto windows = std::vector<Window *>(m_manager->windows());
    for (Window *window : windows) {
        if (!m_manager->hasWindow(window) || transientRoot(window) != window)
            continue;
        Desk *old = deskOf(window);
        if (!old)
            continue;
        applyDeskForMode(window, old, independent);
    }
    updateDeskVisibility();
    notify([](DesksObserver *observer) { observer->onDeskModeChanged(); });
}

void DesksController::applyDeskForMode(Window *window, Desk *old, bool independent)
{
    auto &target = ensureGroup(outputKey(m_manager->outputBoundsFor(window)));
    const int index = deskIndex(old);
    if (!independent && index >= int(target.desks.size())) {
        while (int(target.desks.size()) <= index)
            target.desks.push_back(std::make_unique<Desk>(this));
    }
    Desk *desk = old->isActive() || index < 0
            ? target.active : target.desks[std::min(size_t(index), target.desks.size() - 1)].get();
    assignWindow(window, desk);
}

void DesksController::syncOutputs()
{
    if (!m_independent)
        return;
    for (const auto &area : m_manager->outputAreas())
        ensureGroup(outputKey(area.bounds));
    for (Window *window : std::vector<Window *>(m_manager->windows())) {
        if (m_manager->hasWindow(window))
            updateWindowOutput(window);
    }
}

void DesksController::updateWindowOutput(Window *window)
{
    if (!m_independent || m_modifying || transientRoot(window) != window)
        return;
    Desk *desk = deskOf(window);
    const std::string output = outputKey(m_manager->outputBoundsFor(window));
    if (desk && output != desk->m_output)
        assignWindow(window, ensureGroup(output).active);
    else if (desk || isVisibleOnAllDesks(window))
        updateDeskVisibility(window);
}

void DesksController::onWindowBoundsChanged(Window *window, const base::Rect &)
{
    updateWindowOutput(window);
}

int DesksController::deskIndex(const Desk *desk) const
{
    const auto indexIn = [desk](const DeskGroup &group) -> int {
        const auto it = std::find_if(group.desks.begin(), group.desks.end(), [desk](const auto &item) {
            return item.get() == desk;
        });
        return it == group.desks.end() ? -1 : int(it - group.desks.begin());
    };
    if (const int index = indexIn(m_shared); index >= 0)
        return index;
    for (const auto &[output, group] : m_outputGroups) {
        if (const int index = indexIn(group); index >= 0)
            return index;
    }
    return -1;
}

Desk *DesksController::deskAt(int index) const
{
    const auto &items = desks();
    return index >= 0 && index < int(items.size()) ? items[index].get() : nullptr;
}

Desk *DesksController::deskById(uint32_t id) const
{
    const auto find = [id](const DeskGroup &desks) -> Desk * {
        for (const auto &desk : desks.desks) {
            if (desk->id() == id)
                return desk.get();
        }
        return nullptr;
    };
    if (Desk *desk = find(m_shared))
        return desk;
    for (const auto &[output, desks] : m_outputGroups) {
        if (Desk *desk = find(desks))
            return desk;
    }
    return nullptr;
}

Desk *DesksController::targetActiveDesk() const
{
    if (m_animation)
        return deskAt(m_animation->endingDeskIndex());
    if (m_deskToActivate)
        return m_deskToActivate;
    return activeDesk();
}

Desk *DesksController::chosenDesk() const
{
    if (m_animation && m_animation->chosenDeskIndex() >= 0)
        return deskAt(m_animation->chosenDeskIndex());
    return activeDesk();
}

Desk *DesksController::nextDesk() const
{
    return deskAt(deskIndex(targetActiveDesk()) + 1);
}

Desk *DesksController::previousDesk() const
{
    return deskAt(deskIndex(targetActiveDesk()) - 1);
}

bool DesksController::areDesksBeingModified() const
{
    return m_modifying || m_animation;
}

bool DesksController::canCreateDesks() const
{
    return int(desks().size()) < kMaxDesks;
}

bool DesksController::canRemoveDesks() const
{
    return desks().size() > 1;
}

Desk *DesksController::newDesk(DesksCreationRemovalSource, const std::string &name,
                              std::optional<base::Rect> outputBounds)
{
    const auto output = outputBounds ? outputKey(*outputBounds) : commandOutput();
    DeskGroup &target = ensureGroup(output);
    if (target.desks.size() >= kMaxDesks)
        return nullptr;
    const base::AutoReset modifying(m_modifying, true);
    target.desks.push_back(std::make_unique<Desk>(this, output));
    Desk *desk = target.desks.back().get();
    // Observers learn of the desk before its name.
    notify([desk](DesksObserver *observer) {
        observer->onDeskAdded(desk);
    });
    if (!name.empty())
        desk->setName(name, /*setByUser=*/true);
    return desk;
}

void DesksController::removeDesk(Desk *desk, DesksCreationRemovalSource source)
{
    if (deskIndex(desk) < 0 || group(desk->m_output).desks.size() < 2)
        return;
    // A running switch knows its desks by index, which the removal shifts, so it lands first.
    if (m_animation) {
        m_animation->finishNow();
        if (deskIndex(desk) < 0 || group(desk->m_output).desks.size() < 2)
            return;
    }

    const OverviewController *overview = m_manager->overview();
    const bool inOverview = overview && overview->isActive();
    if (!m_independent && desk == m_shared.active && !inOverview
        && source != DesksCreationRemovalSource::DesksRestore) {
        const int current = deskIndex(desk);
        const int target = current + (current > 0 ? -1 : 1);
        m_animation = std::make_unique<DeskRemovalAnimation>(this, current, target);
        m_animation->launch();
        return;
    }

    removeDeskInternal(desk, /*deskSwitched=*/false);
}

void DesksController::reorderDesk(int from, int to)
{
    reorderDesk(deskAt(from), to);
}

void DesksController::reorderDesk(const Desk *desk, int to)
{
    const int from = deskIndex(desk);
    if (m_animation || from == to || from < 0 || to < 0)
        return;
    auto &items = ensureGroup(desk->m_output).desks;
    if (to >= int(items.size()))
        return;
    std::unique_ptr<Desk> moving = std::move(items[size_t(from)]);
    items.erase(items.begin() + from);
    items.insert(items.begin() + to, std::move(moving));
    notify([from, to](DesksObserver *observer) {
        observer->onDeskReordered(from, to);
    });
}

void DesksController::activateDesk(Desk *desk, DesksSwitchSource source)
{
    if (deskIndex(desk) < 0 || m_animation || (!m_independent && !desk->m_output.empty()))
        return;
    if (desk->isActive())
        return;

    if (m_independent || source == DesksSwitchSource::DeskRestored) {
        Window *focused = m_manager->activation()->activeWindow();
        const bool focus = source != DesksSwitchSource::WindowActivated
                && (!m_independent || !focused || deskOf(focused) == group(desk->m_output).active);
        activateDeskInternal(desk, focus);
        return;
    }

    launchActivationAnimation(desk, source);
}

void DesksController::launchActivationAnimation(Desk *desk, DesksSwitchSource source)
{
    Window *active = m_manager->activation()->activeWindow();
    const bool updateWindowActivation =
            source != DesksSwitchSource::WindowActivated && (!active || deskOf(active));

    m_animation = std::make_unique<DeskActivationAnimation>(this, activeDeskIndex(),
                                                            deskIndex(desk), source,
                                                            updateWindowActivation);
    m_animation->launch();
}

bool DesksController::activateAdjacentDesk(bool goingLeft, DesksSwitchSource source)
{
    if (!m_manager->allowsActivation())
        return false;

    if (m_animation) {
        if (m_animation->replace(goingLeft, source))
            return true;
        m_animation->finishNow();
    }

    if (Desk *desk = goingLeft ? previousDesk() : nextDesk())
        activateDesk(desk, source);
    else
        performHitTheWallAnimation(goingLeft);
    return true;
}

bool DesksController::startSwipeAnimation(bool moveLeft, std::optional<base::Rect> output)
{
    const std::string key = outputKey(output.value_or(pointerOutput()));
    if (!m_manager->allowsActivation() || group(key).desks.size() < 2)
        return false;

    if (m_independent) {
        m_swipeOutput = key;
        m_swipeDistance = 0;
        return true;
    }
    constexpr auto source = DesksSwitchSource::DeskSwitchTouchpad;
    if (m_animation) {
        if (m_animation->replace(moveLeft, source))
            return true;
        m_animation->finishNow();
    }
    Desk *desk = moveLeft ? previousDesk() : nextDesk();
    launchActivationAnimation(desk ? desk : m_shared.active, source);
    return true;
}

void DesksController::updateSwipeAnimation(double deskDelta, double timeMs)
{
    if (m_swipeOutput && std::isfinite(deskDelta))
        m_swipeDistance += deskDelta;
    if (m_animation)
        m_animation->updateSwipeAnimation(deskDelta, timeMs);
}

void DesksController::endSwipeAnimation(double timeMs, bool cancelled)
{
    if (auto output = std::exchange(m_swipeOutput, std::nullopt)) {
        if (cancelled || std::abs(m_swipeDistance) < 0.25 || boundsForGroup(*output).isEmpty())
            return;
        const auto &target = group(*output);
        const int index = deskIndex(target.active) + (m_swipeDistance > 0 ? -1 : 1);
        if (index >= 0 && index < int(target.desks.size()))
            activateDesk(target.desks[index].get(), DesksSwitchSource::DeskSwitchTouchpad);
        return;
    }
    if (m_animation && m_animation->endSwipeAnimation(timeMs))
        notify([](DesksObserver *observer) { observer->onChosenDeskChanged(); });
}

bool DesksController::moveWindowFromActiveDeskTo(Window *window, Desk *target)
{
    return moveWindowFromSourceDeskTo(window, activeDeskForWindow(window), target);
}

void DesksController::sendToDeskAtIndex(Window *window, int index)
{
    if (!window)
        return;
    const auto &targetGroup = group(outputKey(m_manager->outputBoundsFor(transientRoot(window))));
    Desk *target = index >= 0 && index < int(targetGroup.desks.size()) ? targetGroup.desks[index].get() : nullptr;
    if (!target)
        return;
    if (isVisibleOnAllDesks(window))
        setVisibleOnAllDesks(window, false);
    if (target == targetGroup.active)
        return;
    const bool goingLeft = index < deskIndex(targetGroup.active);
    if (!belongsToActiveDesk(window)) {
        if (Desk *source = deskOf(window))
            moveWindowFromSourceDeskTo(window, source, target);
        return;
    }
    if (!m_independent)
        performWindowMoveToDeskAnimation(window, goingLeft);
    moveWindowFromActiveDeskTo(window, target);
}

bool DesksController::moveWindowFromSourceDeskTo(Window *window, Desk *source, Desk *target)
{
    if (!window || !source || !target || source == target)
        return false;
    Window *root = transientRoot(window);
    if (!source->contains(root))
        return false;

    const base::AutoReset modifying(m_modifying, true);
    if (source->m_output != target->m_output) {
        const base::Rect destination = boundsForGroup(target->m_output);
        if (destination.isEmpty())
            return false;
        const base::Rect current = m_manager->outputBoundsFor(root);
        const base::Rect work = m_manager->workAreaForOutput(destination);
        const base::Rect area = work.isEmpty() ? destination : work;
        base::Rect moved = root->bounds().translated(destination.topLeft() - current.topLeft());
        moved.setSize(std::min(moved.width(), area.width()), std::min(moved.height(), area.height()));
        moved.moveTopLeft({std::clamp(moved.x(), area.x(), area.right() - moved.width()),
                           std::clamp(moved.y(), area.y(), area.bottom() - moved.height())});
        root->requestBounds(moved);
    }
    source->moveWindowToDesk(root, target);
    return true;
}

Desk *DesksController::deskOf(const Window *window) const
{
    if (!window)
        return nullptr;
    const auto it = m_windowDesks.find(transientRoot(window));
    return it == m_windowDesks.end() ? nullptr : it->second;
}

bool DesksController::belongsToActiveDesk(const Window *window) const
{
    const Desk *desk = deskOf(window);
    return desk && desk->isActive();
}

bool DesksController::isVisibleOnAllDesks(const Window *window) const
{
    return window && m_visibleOnAllDesks.count(transientRoot(window));
}

void DesksController::setVisibleOnAllDesks(Window *window, bool visibleOnAllDesks)
{
    Window *root = transientRoot(window);
    if (!root || isVisibleOnAllDesks(root) == visibleOnAllDesks)
        return;
    if (visibleOnAllDesks) {
        if (!deskOf(root))
            return;
        m_visibleOnAllDesks.insert(root);
        assignWindow(root, nullptr);
    } else {
        m_visibleOnAllDesks.erase(root);
        if (isDeskWindow(root))
            assignWindow(root, activeDeskForWindow(root));
    }
}

void DesksController::setDeskName(Desk *desk, const std::string &name)
{
    if (deskIndex(desk) < 0)
        return;
    desk->setName(std::string(base::strings::trimmed(name)), /*setByUser=*/true);
}

bool DesksController::isDeskWindow(const Window *window) const
{
    return window->role() == WindowRole::Normal && !window->isPopup()
            && layerFor(window) == StackingLayer::Normal;
}

Window *DesksController::transientRoot(Window *window) const
{
    while (window && window->transientParent() && m_manager->hasWindow(window->transientParent()))
        window = window->transientParent();
    return window;
}

const Window *DesksController::transientRoot(const Window *window) const
{
    return transientRoot(const_cast<Window *>(window));
}

void DesksController::onWindowAdded(Window *window)
{
    window->addObserver(this);
    updateWindow(window);
}

void DesksController::onWindowRemoving(Window *window)
{
    window->removeObserver(this);
    Desk *desk = deskOf(window);
    const bool onAllDesks = isVisibleOnAllDesks(window);
    for (Window *child : std::vector<Window *>(window->transientChildren())) {
        if (!m_manager->hasWindow(child) || !isDeskWindow(child))
            continue;
        if (onAllDesks)
            m_visibleOnAllDesks.insert(child);
        else if (desk)
            assignWindow(child, desk);
    }
    m_visibleOnAllDesks.erase(window);
    const auto it = m_windowDesks.find(window);
    if (it == m_windowDesks.end())
        return;
    it->second->removeWindow(window);
    m_windowDesks.erase(it);
}

void DesksController::updateWindow(Window *window)
{
    if (!m_manager->hasWindow(window))
        return;
    Window *root = transientRoot(window);
    if (window != root) {
        if (m_windowDesks.count(window)) {
            m_windowDesks[window]->removeWindow(window);
            m_windowDesks.erase(window);
        }
        m_visibleOnAllDesks.erase(window);
    } else if (!isDeskWindow(window)) {
        m_visibleOnAllDesks.erase(window);
        if (m_windowDesks.count(window))
            assignWindow(window, nullptr);
    } else if (!m_windowDesks.count(window) && !m_visibleOnAllDesks.count(window)) {
        Desk *active = ensureGroup(outputKey(m_manager->outputBoundsFor(window))).active;
        if (m_deskToActivate && m_deskToActivate->m_output == active->m_output)
            active = m_deskToActivate;
        assignWindow(window, active);
        return;
    }
    updateDeskVisibility(window);
}

void DesksController::onWindowTransientParentChanged(Window *window, Window *)
{
    updateWindow(window);
}

void DesksController::assignWindow(Window *window, Desk *desk)
{
    const auto it = m_windowDesks.find(window);
    Desk *previous = it == m_windowDesks.end() ? nullptr : it->second;
    if (previous == desk)
        return;
    if (previous) {
        previous->removeWindow(window);
        m_windowDesks.erase(it);
    }
    if (desk) {
        desk->addWindow(window);
        m_windowDesks[window] = desk;
    }
    updateDeskVisibility(window);
    notify([window](DesksObserver *observer) {
        observer->onWindowDeskChanged(window);
    });
}

void DesksController::updateDeskVisibility()
{
    for (Window *window : std::vector<Window *>(m_manager->windows())) {
        if (m_manager->hasWindow(window) && transientRoot(window) == window)
            updateDeskVisibility(window);
    }
}

void DesksController::updateDeskVisibility(Window *window)
{
    const Desk *desk = deskOf(window);
    window->setDeskHidden(desk && !desk->isActive());
    if (auto *animation = dynamic_cast<scene::WindowAnimation *>(window->node())) {
        const Window *root = transientRoot(window);
        const bool local = m_independent && (desk || isVisibleOnAllDesks(root));
        animation->setDeskViewport(local ? m_manager->outputBoundsFor(root) : base::Rect());
    }
    for (Window *child : std::vector<Window *>(window->transientChildren())) {
        if (m_manager->hasWindow(child))
            updateDeskVisibility(child);
    }
}

void DesksController::onWindowActivating(Window *gainingActive, Window *)
{
    if (m_modifying || !gainingActive)
        return;
    Desk *desk = deskOf(gainingActive);
    if (!desk || desk->isActive())
        return;
    if (m_animation)
        m_animation->finishNow();
    activateDesk(desk, DesksSwitchSource::WindowActivated);
}

void DesksController::activateDeskInternal(Desk *desk, bool updateWindowActivation)
{
    if (!desk || desk->isActive())
        return;

    const base::AutoReset modifying(m_modifying, true);
    const base::AutoReset toActivate(m_deskToActivate, desk);

    if (!m_independent || updateWindowActivation)
        m_manager->dismissPopupGrabs();

    DeskGroup &target = ensureGroup(desk->m_output);
    Desk *old = target.active;
    if (Window *dragged = transientRoot(m_manager->eventHandler()->draggedWindow());
        dragged && m_windowDesks.count(dragged) && m_windowDesks[dragged] == old)
        assignWindow(dragged, desk);

    // Active first, so windows losing activation on the old desk do not pass it on there.
    target.active = desk;
    // The ending desk shows before the old one hides.
    desk->activate(updateWindowActivation);
    if (m_independent && updateWindowActivation
        && deskOf(m_manager->activation()->activeWindow()) == old) {
        m_manager->activation()->activate(nullptr);
    }
    old->deactivate(updateWindowActivation && !m_independent);

    CF_DEBUG(cfCompositor) << "desk" << deskIndex(desk) << "active";
    notify([desk, old](DesksObserver *observer) {
        observer->onDeskActivationChanged(desk, old);
    });
}

void DesksController::removeDeskInternal(Desk *desk, bool deskSwitched)
{
    const int index = deskIndex(desk);
    if (index < 0)
        return;
    DeskGroup &group = ensureGroup(desk->m_output);
    if (group.desks.size() < 2)
        return;

    const base::AutoReset modifying(m_modifying, true);
    const bool wasActive = desk->isActive() || deskSwitched;
    std::unique_ptr<Desk> removed = std::move(group.desks[index]);
    group.desks.erase(group.desks.begin() + index);

    if (wasActive) {
        Desk *target = group.desks[index > 0 ? index - 1 : 0].get();
        if (!deskSwitched)
            activateDeskInternal(target, !m_independent || !m_manager->activation()->activeWindow()
                    || deskOf(m_manager->activation()->activeWindow()) == removed.get());
        removed->moveWindowsToDesk(target);
    } else {
        removed->moveWindowsToDesk(group.active);
    }
    for (auto it = m_windowDesks.begin(); it != m_windowDesks.end();)
        it = it->second == removed.get() ? m_windowDesks.erase(it) : std::next(it);
    updateDeskVisibility();

    notify([&removed](DesksObserver *observer) {
        observer->onDeskRemoved(removed.get());
    });
}

void DesksController::onAnimationFinished(DeskAnimationBase *animation)
{
    if (m_animation.get() != animation)
        return;
    // It is still on the stack.
    m_finishedAnimation = std::move(m_animation);
}

scene::DeskSwitchNode::Frames
DesksController::takeScreenshots(const std::function<void(render::Renderer &)> &paint) const
{
    if (!m_screenshotter)
        return {};
    return m_screenshotter(paint);
}

scene::DeskSwitchNode::Frames
DesksController::takeWindowScreenshots(const std::function<bool(const Window *)> &filter) const
{
    std::vector<Window *> windows;
    for (Window *window : m_manager->windows()) {
        if (window->isVisible() && filter(window))
            windows.push_back(window);
    }
    return takeScreenshots([&windows](render::Renderer &renderer) {
        renderer.clear({0, 0, 0, 0});
        for (Window *window : windows) {
            if (scene::Node *node = window->node())
                node->render(renderer);
        }
    });
}

int DesksController::referenceWidth() const
{
    return m_manager->outputForNewWindow().width();
}

void DesksController::performWindowMoveToDeskAnimation(Window *window, bool goingLeft)
{
    Window *root = transientRoot(window);
    if (!m_windowMoveNode || !root->node() || !root->isVisible())
        return;
    auto frames = takeWindowScreenshots([this, root](const Window *candidate) {
        return transientRoot(candidate) == root;
    });
    m_windowMoveNode->setGeometry(m_manager->outputBounds());
    m_windowMoveNode->slideOut(std::move(frames), root->bounds(), m_manager->outputBoundsFor(root),
                               goingLeft);
}

void DesksController::performHitTheWallAnimation(bool goingLeft)
{
    if (m_independent || !m_switchNode || m_switchNode->isActive())
        return;
    auto frames = takeScreenshots([this](render::Renderer &renderer) {
        m_switchNode->paintCoveredContent(renderer);
    });
    if (frames.empty())
        return;
    m_switchNode->setGeometry(m_manager->outputBounds());
    m_switchNode->setFinishedCallback([this] {
        m_manager->runLater(std::chrono::milliseconds(0), [this] {
            // Another animation may have taken the node over meanwhile.
            if (!m_animation && m_switchNode)
                m_switchNode->stop();
        });
    });
    m_switchNode->hitTheWall(goingLeft, std::move(frames), referenceWidth());
}

} // namespace cutefish::wm
