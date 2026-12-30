// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ash/wm/desks/desks_controller.cc and desks_util.cc
// Revision: 8abbac30b9cf2fe976422c58c000c94685648b65

#include "wm/desks/desks_controller.h"

#include <algorithm>

#include "base/auto_reset.h"
#include "base/strings.h"
#include "core/logging.h"
#include "scene/slide_out_node.h"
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
    m_desks.push_back(std::make_unique<Desk>(this));
    m_activeDesk = m_desks.front().get();
    m_activeDesk->m_active = true;
    m_manager->activation()->addObserver(this);
}

DesksController::~DesksController()
{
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

int DesksController::deskIndex(const Desk *desk) const
{
    for (size_t i = 0; i < m_desks.size(); ++i) {
        if (m_desks[i].get() == desk)
            return int(i);
    }
    return -1;
}

Desk *DesksController::deskAt(int index) const
{
    return index >= 0 && index < int(m_desks.size()) ? m_desks[index].get() : nullptr;
}

Desk *DesksController::deskById(uint32_t id) const
{
    for (const auto &desk : m_desks) {
        if (desk->id() == id)
            return desk.get();
    }
    return nullptr;
}

Desk *DesksController::targetActiveDesk() const
{
    if (m_animation)
        return deskAt(m_animation->endingDeskIndex());
    if (m_deskToActivate)
        return m_deskToActivate;
    return m_activeDesk;
}

Desk *DesksController::chosenDesk() const
{
    if (m_animation && m_animation->chosenDeskIndex() >= 0)
        return deskAt(m_animation->chosenDeskIndex());
    return m_activeDesk;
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
    // Desks are a plain vector: as many as the user cares to make.
    return true;
}

bool DesksController::canRemoveDesks() const
{
    return m_desks.size() > 1;
}

Desk *DesksController::newDesk(DesksCreationRemovalSource, const std::string &name)
{
    if (!canCreateDesks())
        return nullptr;
    const base::AutoReset modifying(m_modifying, true);
    m_desks.push_back(std::make_unique<Desk>(this));
    Desk *desk = m_desks.back().get();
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
    if (!canRemoveDesks() || deskIndex(desk) < 0)
        return;
    // A running switch knows its desks by index, which the removal shifts, so it lands first.
    if (m_animation) {
        m_animation->finishNow();
        if (!canRemoveDesks() || deskIndex(desk) < 0)
            return;
    }

    const OverviewController *overview = m_manager->overview();
    const bool inOverview = overview && overview->isActive();
    if (desk == m_activeDesk && !inOverview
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
    const int count = int(m_desks.size());
    if (m_animation || from == to || from < 0 || from >= count || to < 0 || to >= count)
        return;
    std::unique_ptr<Desk> desk = std::move(m_desks[size_t(from)]);
    m_desks.erase(m_desks.begin() + from);
    m_desks.insert(m_desks.begin() + to, std::move(desk));
    notify([from, to](DesksObserver *observer) {
        observer->onDeskReordered(from, to);
    });
}

void DesksController::activateDesk(Desk *desk, DesksSwitchSource source)
{
    if (deskIndex(desk) < 0 || m_animation)
        return;
    if (desk == m_activeDesk)
        return;

    if (source == DesksSwitchSource::DeskRestored) {
        activateDeskInternal(desk, /*updateWindowActivation=*/true);
        return;
    }

    launchActivationAnimation(desk, source);
}

void DesksController::launchActivationAnimation(Desk *desk, DesksSwitchSource source)
{
    Window *active = m_manager->activation()->activeWindow();
    // A non-desk window holding focus (the desktop on an empty desk) must
    // not stop the target desk's window from taking it on arrival.
    const bool updateWindowActivation = source != DesksSwitchSource::WindowActivated
            && (!active || deskOf(active) || !isDeskWindow(active));

    // Continuous and glide switches slide the real windows; a quick switch
    // cross-fades, which only a copied frame can do. Inside the overview
    // every switch slides (the strip position drives its items), whatever
    // the source.
    OverviewController *overview = m_manager->overview();
    const bool overviewActive = overview && overview->isActive();
    const bool live = hasScreenshotter()
            && (overviewActive || source == DesksSwitchSource::DeskSwitchShortcut
                || source == DesksSwitchSource::DeskSwitchTouchpad
                || source == DesksSwitchSource::MiniViewButton);
    m_animation = std::make_unique<DeskActivationAnimation>(this, activeDeskIndex(),
                                                            deskIndex(desk), source,
                                                            updateWindowActivation, live);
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

bool DesksController::startSwipeAnimation(bool moveLeft)
{
    if (!m_manager->allowsActivation() || m_desks.size() < 2)
        return false;

    constexpr auto source = DesksSwitchSource::DeskSwitchTouchpad;
    if (m_animation) {
        if (m_animation->replace(moveLeft, source))
            return true;
        m_animation->finishNow();
    }
    Desk *desk = moveLeft ? previousDesk() : nextDesk();
    launchActivationAnimation(desk ? desk : m_activeDesk, source);
    return true;
}

void DesksController::updateSwipeAnimation(double deskDelta, double timeMs)
{
    if (m_animation)
        m_animation->updateSwipeAnimation(deskDelta, timeMs);
}

void DesksController::endSwipeAnimation(double timeMs)
{
    if (m_animation && m_animation->endSwipeAnimation(timeMs))
        notify([](DesksObserver *observer) { observer->onChosenDeskChanged(); });
}

bool DesksController::moveWindowFromActiveDeskTo(Window *window, Desk *target)
{
    return moveWindowFromSourceDeskTo(window, m_activeDesk, target);
}

void DesksController::sendToDeskAtIndex(Window *window, int index)
{
    Desk *target = deskAt(index);
    if (!window || !target)
        return;
    if (isVisibleOnAllDesks(window))
        setVisibleOnAllDesks(window, false);
    if (target == m_activeDesk)
        return;
    const bool goingLeft = index < activeDeskIndex();
    if (!belongsToActiveDesk(window)) {
        if (Desk *source = deskOf(window))
            moveWindowFromSourceDeskTo(window, source, target);
        return;
    }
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
    return deskOf(window) == m_activeDesk && m_activeDesk;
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
            assignWindow(root, m_activeDesk);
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
        assignWindow(window, m_deskToActivate ? m_deskToActivate : m_activeDesk);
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
        if (m_manager->hasWindow(window)) {
            const Desk *desk = deskOf(window);
            window->setDeskHidden(desk && !desk->isActive());
        }
    }
}

void DesksController::updateDeskVisibility(Window *window)
{
    const Desk *desk = deskOf(window);
    window->setDeskHidden(desk && !desk->isActive());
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
    if (!desk || desk == m_activeDesk)
        return;
    if (m_animation)
        m_animation->finishNow();
    activateDesk(desk, DesksSwitchSource::WindowActivated);
}

void DesksController::activateDeskInternal(Desk *desk, bool updateWindowActivation)
{
    if (!desk || desk == m_activeDesk)
        return;

    const base::AutoReset modifying(m_modifying, true);
    const base::AutoReset toActivate(m_deskToActivate, desk);

    m_manager->dismissPopupGrabs();

    Desk *old = m_activeDesk;
    if (Window *dragged = transientRoot(m_manager->eventHandler()->draggedWindow());
        dragged && m_windowDesks.count(dragged) && m_windowDesks[dragged] == old)
        assignWindow(dragged, desk);

    // Active first, so windows losing activation on the old desk do not pass it on there.
    m_activeDesk = desk;
    // The ending desk shows before the old one hides.
    desk->activate(updateWindowActivation);
    old->deactivate(updateWindowActivation);

    CF_DEBUG(cfCompositor) << "desk" << deskIndex(desk) << "active";
    notify([desk, old](DesksObserver *observer) {
        observer->onDeskActivationChanged(desk, old);
    });
}

void DesksController::removeDeskInternal(Desk *desk, bool deskSwitched)
{
    const int index = deskIndex(desk);
    if (index < 0 || !canRemoveDesks())
        return;

    const base::AutoReset modifying(m_modifying, true);
    const bool wasActive = desk->isActive() || deskSwitched;
    std::unique_ptr<Desk> removed = std::move(m_desks[index]);
    m_desks.erase(m_desks.begin() + index);

    if (wasActive) {
        Desk *target = m_desks[index > 0 ? index - 1 : 0].get();
        if (!deskSwitched)
            activateDeskInternal(target, /*updateWindowActivation=*/true);
        removed->moveWindowsToDesk(target);
    } else {
        removed->moveWindowsToDesk(m_activeDesk);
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
    if (!m_switchNode || m_switchNode->isActive())
        return;
    // The wall bounce is a snapshot of the desktop; while the overview is
    // up (entering, shown or leaving) that snapshot would freeze its
    // presented windows mid-flight and bounce them over the live ones.
    if (OverviewController *overview = m_manager->overview(); overview && overview->isActive())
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
