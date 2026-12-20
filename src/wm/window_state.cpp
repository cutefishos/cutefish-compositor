// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "wm/window_state.h"

#include <algorithm>
#include <utility>

#include "scene/window_animation.h"
#include "wm/activation.h"
#include "wm/effect_preferences.h"
#include "wm/placement.h"
#include "wm/window.h"
#include "wm/window_manager.h"
#include "wm/window_observer.h"
#include "wm/window_snap.h"
#include "wm/wm_event.h"

namespace cutefish::wm {

namespace {

// The panel's resting reach from its screen edge (its window may be taller, for magnified icons),
// where its slide is heading.
base::Rect drawnPanel(const Window *panel, const base::Rect &output)
{
    base::Rect bounds = panel->bounds();
    const int reach = panel->edgeReach();
    if (reach > 0) {
        if (bounds.width() >= bounds.height()) {
            if (bounds.top() - output.top() < output.bottom() - bounds.bottom())
                bounds.setBottom(std::min(bounds.bottom(), bounds.top() + reach));
            else
                bounds.setTop(std::max(bounds.top(), bounds.bottom() - reach));
        } else if (bounds.left() - output.left() < output.right() - bounds.right()) {
            bounds.setRight(std::min(bounds.right(), bounds.left() + reach));
        } else {
            bounds.setLeft(std::max(bounds.left(), bounds.right() - reach));
        }
    }
    return bounds.translated(panel->presentationOffsetTarget());
}


constexpr int kMinimizedSnapshotSize = 384;

base::WeakPtr<WindowManager> weakManager(Window *window)
{
    return window->manager() ? window->manager()->weakPtr() : base::WeakPtr<WindowManager>();
}

// A window may only restore back to a state at a strictly lower layer.
int restoreLayer(WindowStateType type)
{
    switch (type) {
    case WindowStateType::Normal:
        return 0;
    case WindowStateType::PrimarySnapped:
    case WindowStateType::SecondarySnapped:
        return 1;
    case WindowStateType::Maximized:
        return 2;
    case WindowStateType::Fullscreen:
        return 3;
    case WindowStateType::Minimized:
        return 4;
    }
    return 0;
}

bool canRestoreState(WindowStateType current, WindowStateType previous)
{
    return restoreLayer(current) > restoreLayer(previous);
}

constexpr int kMaximizedWindowInset = 10;

} // namespace

WindowState::WindowState(Window *window)
    : m_window(window)
{
}

WindowState::~WindowState() = default;

void WindowState::saveCurrentBoundsForRestore()
{
    m_restoreBounds = m_window->bounds();
    if (m_keyboardAdjustment && m_keyboardAdjustment->fitted == *m_restoreBounds)
        m_restoreBounds = m_keyboardAdjustment->original;
}

bool WindowState::canSnap() const
{
    return m_window->isResizable()
            && canSnapSize(m_window->minimumOuterSize(),
                           m_window->manager()->workAreaFor(m_window));
}

WindowStateType WindowState::restoreStateType() const
{
    return m_restoreHistory.empty() ? WindowStateType::Normal : m_restoreHistory.back();
}

void WindowState::onEvent(const WMEvent &event)
{
    if (m_window->isPopup())
        return;
    switch (event.type()) {
    case WMEventType::Normal:
        enterState(WindowStateType::Normal);
        break;
    case WMEventType::Maximize:
        enterState(WindowStateType::Maximized);
        break;
    case WMEventType::Minimize:
        enterState(WindowStateType::Minimized);
        break;
    case WMEventType::Fullscreen:
        enterState(WindowStateType::Fullscreen);
        break;
    case WMEventType::SnapPrimary:
        enterState(WindowStateType::PrimarySnapped);
        break;
    case WMEventType::SnapSecondary:
        enterState(WindowStateType::SecondarySnapped);
        break;
    case WMEventType::Restore:
        enterState(restoreStateType());
        break;
    case WMEventType::ToggleMaximize:
        enterState(isMaximized() ? restoreStateType() : WindowStateType::Maximized);
        break;
    case WMEventType::ToggleFullscreen:
        if (isFullscreen())
            enterState(restoreStateType());
        else if (m_window->isResizable())
            enterState(WindowStateType::Fullscreen);
        break;
    case WMEventType::SetBounds: {
        const auto &setBounds = static_cast<const SetBoundsWMEvent &>(event);
        if (isNormal()) {
            base::Rect bounds = setBounds.requestedBounds();
            adjustBoundsToEnsureMinimumVisibility(
                    m_window->manager()->visibleAreaFor(m_window, bounds), &bounds,
                    m_window->manager()->workAreaFor(m_window, bounds), m_window->isResizable());
            setBoundsDirect(bounds);
        } else if (isMinimized()) {
            m_restoreBounds = setBounds.requestedBounds();
        }
        break;
    }
    case WMEventType::WorkAreaChanged:
        if (!m_window->manager()->outputBounds().isEmpty())
            updateBoundsFromState(m_type);
        break;
    }
}

void WindowState::enterState(WindowStateType next)
{
    if (next == WindowStateType::Maximized && !m_window->isResizable())
        return;
    if (isSnappedStateType(next) && !canSnap())
        return;
    if (next == m_type)
        return;

    const WindowStateType previous = m_type;
    const base::Rect previousBounds = m_window->bounds();

    if (previous == WindowStateType::Normal)
        saveCurrentBoundsForRestore();

    m_type = next;
    updateRestoreHistory(previous);
    updateBoundsFromState(previous);
    updateVisibility(previous);

    // A minimize snapshot taken while hidden would be blank.
    auto *animation = dynamic_cast<scene::WindowAnimation *>(m_window->node());
    if (animation && !m_window->isHidden() && !m_window->isDeskHidden()) {
        using Type = scene::WindowAnimation::Type;
        base::Rect target = m_window->minimizedGeometry();
        if (target.isEmpty()) {
            const base::Rect output = m_window->manager()->outputBoundsFor(m_window);
            target = base::Rect(centerPixel(output).x(), output.bottom() - 1, 1, 1);
        }
        const bool dock = next == WindowStateType::Minimized || previous == WindowStateType::Minimized;
        const base::WeakPtr<WindowManager> manager = weakManager(m_window);
        const uint64_t id = m_window->id();
        animation->setHoldAtEnd(next == WindowStateType::Minimized);
        // shell.conf Dock/MinimizeEffect picks genie or scale; compositor.conf
        // [Effects] GenieDuration (ms) and GenieGridResolution (logical px) tune it.
        if (dock) {
            animation->setAbovePanelsChanged([manager] {
                if (manager)
                    manager->runLater(std::chrono::milliseconds(0), [manager] {
                        if (manager)
                            manager->restackScene();
                    });
            });
            const EffectPreferences &effects = effectPreferences();
            const base::Rect output = m_window->manager()->outputBoundsFor(m_window);
            const Window *panel = m_window->minimizedPanel();
            const bool genie = m_window->manager()->minimizeEffect() == scene::MinimizeEffect::Genie;
            animation->setGenie(genie, effects.genieDurationMs, effects.genieGridResolution, output,
                                    panel ? drawnPanel(panel, output) : base::Rect());
        }
        if (next == WindowStateType::Minimized) {
            animation->setFinishedCallback([manager, id] {
                if (!manager)
                    return;
                manager->runLater(std::chrono::milliseconds(0), [manager, id] {
                    if (Window *window = manager->windowById(id))
                        window->beginMinimizeHandoff();
                });
            });
        } else if (dock) {
            animation->setFinishedCallback([manager, id] {
                if (!manager)
                    return;
                manager->runLater(std::chrono::milliseconds(0), [manager, id] {
                    manager->restackScene();
                    if (Window *window = manager->windowById(id))
                        window->notifyRestoreFinished();
                });
            });
        } else {
            animation->setFinishedCallback({});
        }
        if (next == WindowStateType::Minimized) {
            animation->start(Type::Minimize, previousBounds, target);
            requestMinimizedSnapshot(animation);
        } else if (previous == WindowStateType::Minimized) {
            animation->start(Type::Restore, target, m_window->bounds());
        } else if (previousBounds != m_window->bounds()) {
            animation->start(Type::Bounds, previousBounds, m_window->bounds());
        }
        if (dock)
            m_window->manager()->restackScene();
    } else if (animation && previous == WindowStateType::Minimized) {
        animation->setHoldAtEnd(false);
        animation->setFinishedCallback({});
        animation->skip(scene::WindowAnimation::Type::Restore);
        m_window->notifyRestoreFinished();
    } else if (!animation && previous == WindowStateType::Minimized) {
        m_window->notifyRestoreFinished();
    }

    // An empty history means there is nothing left to restore to.
    if (m_restoreHistory.empty())
        clearRestoreBounds();

    for (WindowObserver *observer : std::vector<WindowObserver *>(m_window->m_observers)) {
        if (m_window->hasObserver(observer))
            observer->onWindowStateTypeChanged(m_window, previous);
    }
}

void WindowState::updateMinimizeTarget()
{
    const base::Rect target = m_window->minimizedGeometry();
    auto *animation = dynamic_cast<scene::WindowAnimation *>(m_window->node());
    const bool restoring = animation && animation->isRunning()
            && animation->type() == scene::WindowAnimation::Type::Restore;
    if (animation && (isMinimized() || restoring) && !target.isEmpty())
        animation->setMinimizeTarget(target);
    if (animation && animation->isRunning() && (isMinimized() || restoring)) {
        if (const Window *panel = m_window->minimizedPanel())
            animation->setGenieDock(drawnPanel(panel, m_window->manager()->outputBoundsFor(m_window)));
    }
}

void WindowState::requestMinimizedSnapshot(scene::WindowAnimation *animation)
{
    const base::WeakPtr<WindowManager> manager = weakManager(m_window);
    const uint64_t id = m_window->id();
    animation->requestSnapshot(
            [manager, id](const ui::Bitmap &bitmap) {
                if (!manager)
                    return;
                // Rendering is not the place to notify observers.
                manager->runLater(std::chrono::milliseconds(0), [manager, id, bitmap] {
                    Window *window = manager->windowById(id);
                    if (!window || !window->state()->isMinimized())
                        return;
                    window->setMinimizedSnapshot(bitmap);
                });
            },
            kMinimizedSnapshotSize);
}

void WindowState::updateRestoreHistory(WindowStateType previous)
{
    while (!m_restoreHistory.empty() && !canRestoreState(m_type, m_restoreHistory.back()))
        m_restoreHistory.pop_back();

    if (canRestoreState(m_type, previous))
        m_restoreHistory.push_back(previous);
}

void WindowState::updateBoundsFromState(WindowStateType previous)
{
    WindowManager *manager = m_window->manager();
    const base::Rect workArea = manager->workAreaFor(m_window);

    switch (m_type) {
    case WindowStateType::Normal: {
        base::Rect bounds = m_window->bounds();
        base::Rect normalWorkArea = workArea;
        if (hasRestoreBounds()) {
            bounds = restoreBounds();
            normalWorkArea = manager->workAreaFor(m_window, bounds);
            if (previous == WindowStateType::Maximized && !normalWorkArea.isEmpty()
                && bounds.width() >= normalWorkArea.width()
                && bounds.height() >= normalWorkArea.height()) {
                bounds = normalWorkArea.adjusted(kMaximizedWindowInset, kMaximizedWindowInset,
                                                 -kMaximizedWindowInset, -kMaximizedWindowInset);
            }
        }
        adjustBoundsToEnsureMinimumVisibility(manager->visibleAreaFor(m_window, bounds), &bounds,
                                              normalWorkArea, m_window->isResizable());
        if (m_keyboard && previous != WindowStateType::Normal)
            bounds = fitAboveKeyboard(bounds);
        setBoundsDirect(bounds);
        break;
    }
    case WindowStateType::PrimarySnapped:
    case WindowStateType::SecondarySnapped:
        setBoundsDirect(snapBounds(m_type == WindowStateType::PrimarySnapped ? SnapType::Primary
                                                                             : SnapType::Secondary,
                                   workArea));
        break;
    case WindowStateType::Maximized:
        setBoundsDirect(workArea);
        break;
    case WindowStateType::Fullscreen:
        setBoundsDirect(manager->outputBoundsFor(m_window));
        break;
    case WindowStateType::Minimized:
        break;
    }
}

void WindowState::updateVisibility(WindowStateType previous)
{
    if (isMinimized()) {
        m_window->setVisible(false);
    } else if (previous == WindowStateType::Minimized) {
        m_window->setMinimizedSnapshot(ui::Bitmap());
        m_window->setVisible(!m_window->isHidden());
        m_window->manager()->restackScene();
    }
}

void WindowState::setOnScreenKeyboard(std::optional<base::Rect> keyboard)
{
    if (m_keyboard == keyboard)
        return;
    m_keyboard = keyboard;
    if (!isNormal()) {
        m_keyboardAdjustment.reset();
        if (!isMinimized())
            updateBoundsFromState(m_type);
        return;
    }

    // A user move or resize made with the keyboard open takes precedence.
    const auto previous = std::exchange(m_keyboardAdjustment, std::nullopt);
    if (m_window->isDragged())
        return;
    auto bounds = m_window->bounds();
    if (previous && previous->fitted == bounds)
        bounds = previous->original;
    if (keyboard)
        bounds = fitAboveKeyboard(bounds);
    if (bounds != m_window->bounds())
        m_window->requestBounds(bounds);
}

base::Rect WindowState::fitAboveKeyboard(const base::Rect &bounds)
{
    m_keyboardAdjustment.reset();
    const auto area = m_window->manager()->workAreaFor(m_window);
    if (area.isEmpty() || !m_keyboard || m_keyboard->top() <= area.top())
        return bounds;
    const int room = m_keyboard->top() - area.top();
    const auto minimum = m_window->minimumOuterSize();
    auto fitted = bounds;
    if (m_window->isResizable()) {
        fitted.setWidth(std::max(minimum.width(), std::min(bounds.width(), area.width())));
        fitted.setHeight(std::max(minimum.height(), std::min(bounds.height(), room)));
    }
    fitted.moveLeft(std::clamp(bounds.left(), area.left(),
                               std::max(area.left(), area.right() - fitted.width())));
    fitted.moveTop(std::clamp(bounds.top(), area.top(),
                              std::max(area.top(), m_keyboard->top() - fitted.height())));
    if (fitted != bounds)
        m_keyboardAdjustment = KeyboardAdjustment {bounds, fitted};
    return fitted;
}

void WindowState::setBoundsDirect(const base::Rect &bounds)
{
    base::Rect adjusted = bounds;
    if (m_keyboard && (isMaximized() || isFullscreen() || isSnapped())
        && bounds.intersects(*m_keyboard) && m_keyboard->top() > bounds.top())
        adjusted.setBottom(m_keyboard->top());
    if (isNormal()) {
        const base::Size minimum = m_window->minimumOuterSize();
        adjusted.setWidth(std::max(adjusted.width(), minimum.width()));
        adjusted.setHeight(std::max(adjusted.height(), minimum.height()));
    }
    m_window->setBounds(adjusted);
}

} // namespace cutefish::wm
