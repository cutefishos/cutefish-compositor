// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/shell_surface_base.cc
//           chromium/src/components/exo/shell_surface.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "wm/shell_surface.h"

#include <algorithm>
#include <cassert>
#include <chrono>

#include "compositor/compositor.h"
#include "compositor/surface.h"
#include "core/logging.h"
#include "core/main_loop.h"
#include "input/seat.h"
#include "scene/node.h"
#include "scene/surface_node.h"
#include "scene/window_animation.h"
#include "wm/activation.h"
#include "wm/placement.h"
#include "wm/toplevel_event_handler.h"
#include "wm/window.h"
#include "wm/window_frame.h"
#include "wm/window_manager.h"
#include "wm/window_state.h"
#include "wm/wm_event.h"

namespace cutefish::wm {

namespace {

constexpr std::chrono::milliseconds kContentAwaitTimeout(100);
// As in the XWayland frontend: a bounds cross-fade whose resized content
// never arrives ends after this long instead of repainting forever.
constexpr std::chrono::milliseconds kBoundsContentTimeout(1000);

} // namespace

ShellSurface::ScopedConfigure::ScopedConfigure(ShellSurface *shellSurface, bool forceConfigure)
    : m_shellSurface(shellSurface)
    , m_alive(shellSurface->m_self)
    , m_forceConfigure(forceConfigure)
{
    // Instances cannot be nested.
    assert(!m_shellSurface->m_scopedConfigure);
    m_shellSurface->m_scopedConfigure = this;
}

ShellSurface::ScopedConfigure::~ScopedConfigure()
{
    // The body that opened this scope may have destroyed the shell surface.
    if (!*m_alive)
        return;

    m_shellSurface->m_scopedConfigure = nullptr;
    if (m_needsConfigure || m_forceConfigure)
        m_shellSurface->configure();
    if (*m_alive && m_shellSurface->m_window) {
        m_shellSurface->updateWindowBoundsFromClient();
        m_shellSurface->updateFromWindowGeometry();
    }
}

ShellSurface::ShellSurface(WindowManager *manager, compositor::Surface *surface)
    : m_self(std::make_shared<ShellSurface *>(this))
    , m_manager(manager)
    , m_surface(surface)
    , m_contentAwaitTimer(core::mainLoop())
    , m_boundsContentTimer(core::mainLoop())
{
    if (m_surface)
        m_surface->addSurfaceObserver(this);
    m_contentAwaitTimer.setSingleShot(true);
    m_contentAwaitTimer.setInterval(kContentAwaitTimeout);
    m_contentAwaitTimer.onTimeout = [this] {
        finishAwaitingContent();
    };
    m_boundsContentTimer.setSingleShot(true);
    m_boundsContentTimer.setInterval(kBoundsContentTimeout);
    m_boundsContentTimer.onTimeout = [this] {
        finishAwaitingContent();
    };
}

ShellSurface::~ShellSurface()
{
    // Tells callers still on the stack below a client callback not to touch this object.
    *m_self = nullptr;
    stopAwaitingContent();
    unmapChildPopups();

    // Out of every registry before anything is told this object is going away.
    if (m_parentShell)
        m_parentShell->removeChildShell(this);
    for (ShellSurface *child : std::vector<ShellSurface *>(m_childShells))
        child->m_parentShell = nullptr;
    m_childShells.clear();
    detachTransientRelationships();

    if (m_manager) {
        m_manager->removePopupGrab(this);
        if (m_surface)
            m_manager->clearSurfaceOwner(m_surface);
    }

    if (m_surface && m_surface->hasSurfaceObserver(this))
        m_surface->removeSurfaceObserver(this);

    if (m_window) {
        Window *window = m_window;
        m_window = nullptr;
        window->removeObserver(this);
        m_manager->destroyWindow(window);
    }
}

void ShellSurface::setConfigureCallback(ConfigureCallback callback)
{
    m_configureCallback = std::move(callback);
}

void ShellSurface::setPopupConfigureCallback(PopupConfigureCallback callback)
{
    m_popupConfigureCallback = std::move(callback);
}

void ShellSurface::setCloseCallback(CloseCallback callback)
{
    m_closeCallback = std::move(callback);
}

void ShellSurface::setPingCallback(PingCallback callback)
{
    m_pingCallback = std::move(callback);
}

void ShellSurface::setKillCallback(KillCallback callback)
{
    m_killCallback = std::move(callback);
}

bool ShellSurface::setToplevel()
{
    if (m_role != Role::None || !m_surface)
        return false;
    m_role = Role::Toplevel;
    m_surface->setHasRole(true);
    return true;
}

void ShellSurface::clearRole()
{
    if (m_role == Role::None)
        return;

    if (m_role == Role::Popup) {
        if (m_popupMapped)
            unmapPopup();
        if (m_parentShell) {
            m_parentShell->removeChildShell(this);
            m_parentShell = nullptr;
        }
        m_popupBounds = base::Rect();
    } else {
        if (m_window)
            unmapToplevel();
        detachTransientRelationships();
    }

    m_role = Role::None;
    if (m_surface)
        m_surface->setHasRole(false);
    m_hasDecorationObject = false;
    m_decorationRemovalPending = false;
    m_committed.reset();
    m_requestedMode.reset();
    m_hasDialogObject = false;
    m_modal = false;
    resetConfigureState();
    m_initialStateType = WindowStateType::Normal;
    m_initialOutput = base::Rect();
}

Window *ShellSurface::ownerWindow() const
{
    for (const ShellSurface *shell = this; shell; shell = shell->m_parentShell) {
        if (shell->m_role != Role::Popup && shell->m_window)
            return shell->m_window;
    }
    return nullptr;
}

bool ShellSurface::acknowledgeConfigure(uint32_t serial)
{
    const auto match = std::find_if(m_pendingConfigs.begin(), m_pendingConfigs.end(),
                                    [serial](const Config &config) {
                                        return config.serial == serial;
                                    });
    // Never sent, or already superseded by a later acknowledgement.
    if (match == m_pendingConfigs.end())
        return false;

    // The surface origin and the resize direction move at the next commit, not here.
    while (!m_pendingConfigs.empty()) {
        const Config config = m_pendingConfigs.front();
        m_pendingConfigs.pop_front();
        m_pendingOriginOffset += config.originOffset;
        m_pendingResizeEdge = config.resizeEdge;
        m_acknowledgedConfigure = config.state;
        if (config.popupBounds)
            m_pendingPopupBounds = config.popupBounds;
        if (config.serial == serial)
            break;
    }
    return true;
}

void ShellSurface::setTitle(const std::string &title)
{
    m_title = title;
    if (m_window)
        m_window->setTitle(title);
}

void ShellSurface::setApplicationId(const std::string &id)
{
    m_applicationId = id;
    if (m_window)
        m_window->setApplicationId(id);
}

void ShellSurface::setMinimumSize(const base::Size &size)
{
    m_pendingMinimumSize = size;
}

void ShellSurface::setMaximumSize(const base::Size &size)
{
    m_pendingMaximumSize = size;
}

void ShellSurface::setModal(bool modal)
{
    m_modal = modal;
    if (m_window)
        m_window->setModal(modal);
}

bool ShellSurface::isPositionManaged() const
{
    return m_role == Role::Toplevel && !m_transientParentShell
            && !m_manager->shellMetadata(m_surface);
}

bool ShellSurface::setTransientParent(ShellSurface *parent)
{
    for (ShellSurface *ancestor = parent; ancestor; ancestor = ancestor->m_transientParentShell) {
        if (ancestor == this)
            return false;
    }

    // An unmapped parent counts as none, and nothing restores it later.
    if (parent && (parent->m_role != Role::Toplevel || !parent->m_window))
        parent = nullptr;
    linkTransientParent(parent);
    return true;
}

void ShellSurface::linkTransientParent(ShellSurface *parent)
{
    if (parent != m_transientParentShell) {
        if (m_transientParentShell)
            std::erase(m_transientParentShell->m_transientChildShells, this);
        m_transientParentShell = parent;
        if (parent)
            parent->m_transientChildShells.push_back(this);
    }
    if (m_window)
        m_window->setTransientParent(parent ? parent->window() : nullptr);
}

void ShellSurface::releaseTransientChildren()
{
    for (ShellSurface *child : std::vector<ShellSurface *>(m_transientChildShells))
        child->linkTransientParent(m_transientParentShell);
}

void ShellSurface::detachTransientRelationships()
{
    releaseTransientChildren();
    if (m_transientParentShell) {
        std::erase(m_transientParentShell->m_transientChildShells, this);
        m_transientParentShell = nullptr;
    }
}

void ShellSurface::setHasDecorationObject(bool has)
{
    if (has == m_hasDecorationObject)
        return;
    m_hasDecorationObject = has;
    m_decorationRemovalPending = !has;
    if (has) {
        applyDecorationMode();
        return;
    }
    // Clients destroy this right before the toplevel: the frame goes at the next commit.
    m_requestedMode.reset();
}

void ShellSurface::setRequestedDecorationMode(std::optional<DecorationMode> mode)
{
    if (mode == m_requestedMode)
        return;
    m_requestedMode = mode;
    applyDecorationMode();
}

ShellSurface::DecorationMode ShellSurface::decorationMode() const
{
    return decorationModeFor(m_requestedMode);
}

ShellSurface::DecorationMode
ShellSurface::decorationModeFor(std::optional<DecorationMode> requested) const
{
    if (!m_hasDecorationObject)
        return DecorationMode::ClientSide;
    return requested.value_or(kPreferredDecorationMode);
}

void ShellSurface::applyDecorationMode()
{
    if (!m_window)
        return;
    // The protocol asks for a configure either way; this keeps it to one.
    ScopedConfigure scoped(this, /*forceConfigure=*/true);
    m_window->setDecorated(decorationMode() == DecorationMode::ServerSide);
}

void ShellSurface::maximize()
{
    if (!m_window) {
        m_initialStateType = WindowStateType::Maximized;
        return;
    }
    ScopedConfigure scoped(this, false);
    m_window->maximize();
}

void ShellSurface::unmaximize()
{
    if (!m_window) {
        if (m_initialStateType == WindowStateType::Maximized)
            m_initialStateType = WindowStateType::Normal;
        return;
    }
    ScopedConfigure scoped(this, false);
    if (m_window->state()->isMaximized())
        m_window->restore();
}

void ShellSurface::minimize()
{
    if (!m_window) {
        m_initialStateType = WindowStateType::Minimized;
        return;
    }
    ScopedConfigure scoped(this, false);
    m_window->minimize();
}

void ShellSurface::setFullscreen(bool fullscreen)
{
    if (!m_window) {
        if (fullscreen)
            m_initialStateType = WindowStateType::Fullscreen;
        else if (m_initialStateType == WindowStateType::Fullscreen)
            m_initialStateType = WindowStateType::Normal;
        if (!fullscreen)
            m_fullscreenOutputName.clear();
        return;
    }
    ScopedConfigure scoped(this, false);
    if (fullscreen && !m_fullscreenOutputName.empty())
        m_manager->setWindowOutput(m_window, m_fullscreenOutputName);
    m_window->setFullscreen(fullscreen);
    if (!fullscreen) {
        m_fullscreenOutputName.clear();
        m_manager->clearWindowOutput(m_window);
    }
}

void ShellSurface::setFullscreenOutput(const std::string &waylandName)
{
    m_fullscreenOutputName = waylandName;
    if (!waylandName.empty() && m_window && m_window->stateType() == WindowStateType::Fullscreen) {
        m_manager->setWindowOutput(m_window, waylandName);
        m_window->state()->onEvent(WMEvent(WMEventType::WorkAreaChanged));
    }
}

bool ShellSurface::startMove(bool byTouch)
{
    if (!m_window || !m_manager->seat())
        return false;
    input::Seat *seat = m_manager->seat();
    if (byTouch) {
        const auto point = seat->touchPointOn(m_window->rootSurface());
        return point && m_manager->eventHandler()->beginMove(m_window, point->location, point->id);
    }
    return m_manager->eventHandler()->beginMove(m_window, seat->pointerLocation());
}

bool ShellSurface::startResize(ResizeEdge edge, bool byTouch)
{
    if (!m_window || !m_manager->seat())
        return false;
    input::Seat *seat = m_manager->seat();
    if (byTouch) {
        const auto point = seat->touchPointOn(m_window->rootSurface());
        return point
                && m_manager->eventHandler()->beginResize(m_window, edge, point->location, point->id);
    }
    return m_manager->eventHandler()->beginResize(m_window, edge, seat->pointerLocation());
}

void ShellSurface::close()
{
    if (!m_closeCallback)
        return;
    // Running the callback can destroy this object; the local copy keeps the callable alive.
    const CloseCallback callback = m_closeCallback;
    callback();
}

void ShellSurface::onSurfaceDestroying(compositor::Surface *surface)
{
    if (surface != m_surface) {
        std::erase(m_awaitedContent, surface);
        return;
    }

    stopAwaitingContent();
    unmapChildPopups();

    // Off every registry first: the teardown below re-enters the window manager.
    m_surface->removeSurfaceObserver(this);
    if (m_manager) {
        m_manager->clearSurfaceOwner(m_surface);
        m_manager->removePopupGrab(this);
    }
    m_surface = nullptr;
    m_hasGrab = false;
    m_popupMapped = false;

    if (m_window) {
        Window *window = m_window;
        m_window = nullptr;
        window->removeObserver(this);
        m_manager->destroyWindow(window);
    }

    for (ShellSurface *child : std::vector<ShellSurface *>(m_childShells))
        child->updatePopupPosition();
}

void ShellSurface::onSurfaceCommit(compositor::Surface *surface)
{
    if (surface != m_surface) {
        if (!surface->isMovedAheadOfContent() && std::erase(m_awaitedContent, surface)) {
            surface->removeSurfaceObserver(this);
            if (m_awaitedContent.empty())
                finishAwaitingContent();
        }
        return;
    }
    if (m_role == Role::None)
        return;

    if (!m_committed)
        return;
    const CommittedState committed = *std::exchange(m_committed, std::nullopt);

    ScopedConfigure scoped(this, false);

    applyCommittedState(committed);

    if (committed.decorationRemoval) {
        if (m_window) {
            m_window->setDecorated(decorationMode() == DecorationMode::ServerSide);
            scoped.setNeedsConfigure();
        }
    }

    const bool hasContents = m_surface->hasContents();

    if (m_role == Role::Popup) {
        if (hasContents && !m_popupMapped)
            mapPopup();
        else if (!hasContents && m_popupMapped)
            unmapPopup();
        else if (m_popupMapped)
            updatePopupPosition();
        return;
    }

    if (!m_window) {
        if (!hasContents) {
            // xdg-shell: the first commit has no buffer and asks for the initial configure.
            if (!m_initialConfigureSent) {
                m_initialConfigureSent = true;
                m_initialOutput = isPositionManaged() ? m_manager->outputForNewWindow() : base::Rect();
                configure();
            }
            return;
        }
        mapToplevel();
        return;
    }

    if (!hasContents) {
        unmapToplevel();
        return;
    }

    // A client's render thread can attach an old-size frame after the configure ack.
    const bool resized = m_boundsTransitionOldContentSize.isEmpty()
            || surface->contentSize() != m_boundsTransitionOldContentSize;
    const auto &ack = committed.acknowledgedConfigure;
    const bool acknowledged = !m_configureCallback
            || (ack && (ack->size.isEmpty() || ack->size == m_window->contentBounds().size())
                && ack->stateType == m_window->presentedStateType());
    // A viewport can resize the content without a new buffer.
    const bool newContent = surface->lastCommitAttachedBuffer()
            || !m_boundsTransitionOldContentSize.isEmpty();
    if (acknowledged && newContent && resized)
        markBoundsContentReady();
    else if (acknowledged && ack && !ack->size.isEmpty()
             && surface->contentSize() == m_window->contentBounds().size())
        // An explicit-size configure at the size the surface already has
        // (an acknowledgement-only commit, or a viewport resize to it)
        // needs no new buffer either.
        markBoundsContentReady();
    else if (acknowledged && ack && ack->size.isEmpty())
        awaitSizeChoice();
    updateForcedSurfaceSize();
    updateChildPopupPositions();
}

void ShellSurface::markBoundsContentReady()
{
    auto *animation = dynamic_cast<scene::WindowAnimation *>(m_window->node());
    // A wait for subsurfaces keeps its deadline across the commits that follow.
    if (!animation || !animation->isWaitingForBoundsContent() || !m_awaitedContent.empty())
        return;
    stopAwaitingContent();

    std::vector<compositor::Surface *> pending {m_surface};
    while (!pending.empty()) {
        compositor::Surface *surface = pending.back();
        pending.pop_back();
        for (const auto &[child, position] : surface->subSurfaceStack()) {
            if (child == surface)
                continue;
            pending.push_back(child);
            if (child->isMovedAheadOfContent() && child->hasContents()) {
                child->addSurfaceObserver(this);
                m_awaitedContent.push_back(child);
            }
        }
    }
    if (m_awaitedContent.empty()) {
        animation->setBoundsContentReady(true);
        return;
    }

    m_contentAwaitTimer.start();
}

void ShellSurface::awaitSizeChoice()
{
    if (m_contentAwaitTimer.isActive())
        return;
    auto *animation = dynamic_cast<scene::WindowAnimation *>(m_window->node());
    if (animation && animation->isWaitingForBoundsContent())
        m_contentAwaitTimer.start();
}

void ShellSurface::finishAwaitingContent()
{
    stopAwaitingContent();
    if (!m_window)
        return;
    if (auto *animation = dynamic_cast<scene::WindowAnimation *>(m_window->node()))
        animation->setBoundsContentReady(true);
    if (m_scopedConfigure)
        return;
    updateWindowBoundsFromClient();
    updateFromWindowGeometry();
}

void ShellSurface::stopAwaitingContent()
{
    for (compositor::Surface *surface : std::exchange(m_awaitedContent, {}))
        surface->removeSurfaceObserver(this);
    m_contentAwaitTimer.stop();
    m_boundsContentTimer.stop();
}

void ShellSurface::onWindowBoundsChanged(Window *window, const base::Rect &)
{
    if (window != m_window)
        return;

    if (m_role == Role::Popup) {
        updateFromWindowGeometry();
        updateChildPopupPositions();
        return;
    }

    // In client-area terms: a frame appearing or disappearing is not a resize to the client.
    const base::Rect newContent = window->contentBounds();
    const base::Rect oldContent = m_configuredContentBounds;
    m_configuredContentBounds = newContent;

    if (newContent.size() != oldContent.size() && !m_applyingClientBounds && m_configureCallback) {
        // The offset is handed back at the commit that follows the acknowledgement.
        const base::Point delta = newContent.topLeft() - oldContent.topLeft();
        m_originOffset -= delta;
        m_pendingOriginOffsetAccumulator += delta;
        configure();
    }

    updateForcedSurfaceSize();
    updateFromWindowGeometry();
    updateChildPopupPositions();
}

void ShellSurface::updateForcedSurfaceSize()
{
    if (!m_window || !m_surface)
        return;
    const base::Size content = m_window->contentBounds().size();
    const base::Size current = m_surface->contentSize();
    const bool stretch = m_window->isResizing() && !content.isEmpty() && !current.isEmpty()
            && current != content;
    m_surface->setForcedSize(stretch ? std::optional<base::Size>(content) : std::nullopt);
}

void ShellSurface::onWindowFrameChanged(Window *window)
{
    if (window != m_window)
        return;
    updateFromWindowGeometry();
    configure();
}

void ShellSurface::onWindowHiddenChanged(Window *window)
{
    if (window != m_window)
        return;
    configure();
}

void ShellSurface::onWindowDeskHiddenChanged(Window *window)
{
    if (window != m_window)
        return;
    configure();
}

void ShellSurface::onWindowStateTypeChanged(Window *window, WindowStateType oldType)
{
    if (window != m_window)
        return;
    CF_DEBUG(cfCompositor) << "xdg toplevel state:" << m_applicationId << toString(oldType) << "->"
                         << toString(window->stateType()) << window->bounds();
    if (window->isDragged() && window->state()->isNormal())
        m_clientChoosesNormalSize = false;
    const base::Size targetSize = window->contentBounds().size();
    const auto targetState = window->presentedStateType();
    const bool sameTarget = m_boundsTransitionTarget && m_boundsTransitionTarget->size == targetSize
            && m_boundsTransitionTarget->stateType == targetState;
    if (sameTarget) {
        configure();
        return;
    }
    m_boundsTransitionTarget = ConfigureState {.size = targetSize, .stateType = targetState};
    m_boundsTransitionOldContentSize = window->contentBounds().size() != visibleBounds().size()
                    && window->contentBounds().size() != m_surface->contentSize()
            ? m_surface->contentSize()
            : base::Size();
    // Already at the target size (snapping between halves, say): the current
    // buffer satisfies the configure however the client commits it, so there
    // is no resized content to wait for. A client-chosen size still awaits
    // the choice.
    const bool alreadySized = !m_surface->contentSize().isEmpty()
            && m_surface->contentSize() == targetSize
            && !(m_clientChoosesNormalSize && window->state()->isNormal());
    stopAwaitingContent();
    if (auto *animation = dynamic_cast<scene::WindowAnimation *>(window->node())) {
        animation->setBoundsContentReady(!m_configureCallback || alreadySized);
        // A client may coalesce the last drag configure without attaching another frame.
        if (window->state()->isSnapped() && animation->isWaitingForBoundsContent())
            m_contentAwaitTimer.start();
        else if (animation->isWaitingForBoundsContent())
            m_boundsContentTimer.start();
    }
    configure();
}

void ShellSurface::onWindowActivationChanged(Window *window, bool)
{
    if (window != m_window)
        return;
    configure();
}

void ShellSurface::onWindowResizingChanged(Window *window, bool)
{
    if (window != m_window)
        return;
    updateForcedSurfaceSize();
    configure();
}

void ShellSurface::onWindowDestroying(Window *window)
{
    if (window != m_window)
        return;
    m_window = nullptr;
    window->removeObserver(this);
    resetConfigureState();
}

void ShellSurface::configure()
{
    // Deferred during a commit, unless unmapped: the initial configure goes out on its own.
    if (m_window && m_scopedConfigure) {
        m_scopedConfigure->setNeedsConfigure();
        return;
    }
    if (!m_configureCallback)
        return;

    const base::Point originOffset = m_pendingOriginOffsetAccumulator;
    m_pendingOriginOffsetAccumulator = base::Point();

    ConfigureState state;
    ResizeEdge resizeEdge = ResizeEdge::None;

    if (m_window) {
        // Zero lets the client pick its own size, as at the initial configure.
        state.size = m_clientChoosesNormalSize && m_window->state()->isNormal()
                ? base::Size(0, 0)
                : m_window->contentBounds().size();
        m_configuredContentBounds = m_window->contentBounds();
        state.stateType = m_window->presentedStateType();
        state.restoreStateType = m_window->state()->restoreStateType();
        state.resizing = m_window->isResizing();
        state.activated = m_window->isActive();
        state.maximizable = m_window->isResizable();
        state.suspended = m_window->stateType() == WindowStateType::Minimized
                || m_window->isHidden() || m_window->isDeskHidden();
        if (state.resizing && m_manager->eventHandler()->draggedWindow() == m_window)
            resizeEdge = m_manager->eventHandler()->draggedEdge();
    } else {
        state.stateType = m_initialStateType;
        state.size = initialSizeForState(state.stateType);
        state.maximizable = computeResizable();
        // Never suspended before mapping: a suspended client may hold back its first buffer.
    }
    state.bounds = configureBounds();

    // The callback may destroy this object, and with it the callable's captures.
    const std::shared_ptr<ShellSurface *> self = m_self;
    const ConfigureCallback callback = m_configureCallback;
    const uint32_t serial = callback(state);
    if (!*self)
        return;

    if (!serial) {
        m_acknowledgedConfigure = state;
        m_pendingOriginOffset += originOffset;
        m_pendingResizeEdge = resizeEdge;
        return;
    }

    m_pendingConfigs.push_back(Config {serial, originOffset, resizeEdge, state});
    if (m_pendingConfigs.size() > 100) {
        CF_WARNING(cfCompositor) << "Outstanding xdg configure acknowledgements:"
                                << m_pendingConfigs.size();
    }
}

std::function<void()> ShellSurface::onSurfaceCommitRequested(compositor::Surface *surface)
{
    if (surface != m_surface || m_role == Role::None)
        return {};
    CommittedState state {
        .geometry = m_pendingGeometry,
        .minimumSize = m_pendingMinimumSize,
        .maximumSize = m_pendingMaximumSize,
        .originOffset = std::exchange(m_pendingOriginOffset, base::Point()),
        .resizeEdge = m_pendingResizeEdge,
        .acknowledgedConfigure = m_acknowledgedConfigure,
        .decorationRemoval = std::exchange(m_decorationRemovalPending, false),
        .popupBounds = std::exchange(m_pendingPopupBounds, std::nullopt),
    };
    // The surface drops this when the observer goes away.
    return [this, state = std::move(state)] {
        m_committed = state;
    };
}

void ShellSurface::applyCommittedState(const CommittedState &state)
{
    m_geometry = state.geometry;
    m_minimumSize = state.minimumSize;
    m_maximumSize = state.maximumSize;
    m_originOffset += state.originOffset;
    m_resizeEdge = state.resizeEdge;
    if (state.popupBounds)
        m_popupBounds = *state.popupBounds;

    updateSizeConstraints();
}

void ShellSurface::mapToplevel()
{
    const base::Rect visible = visibleBounds();
    WindowInit init;
    init.requestedSize = visible.size();
    init.title = m_title;
    init.applicationId = m_applicationId;
    init.processId = m_processId;
    init.decorated = decorationMode() == DecorationMode::ServerSide;
    init.minimumSize = m_minimumSize.isEmpty() ? base::Size(1, 1) : m_minimumSize;
    init.maximumSize = m_maximumSize;
    init.transientParent = m_transientParentShell ? m_transientParentShell->window() : nullptr;
    init.positionManaged = isPositionManaged();
    init.modal = m_modal;
    init.output = isPositionManaged() ? m_initialOutput : base::Rect();
    m_window = m_manager->createWindow(m_surface, init);
    if (!m_fullscreenOutputName.empty())
        m_manager->setWindowOutput(m_window, m_fullscreenOutputName);
    const std::shared_ptr<ShellSurface *> self = m_self;
    m_window->setCloseCallback([self] {
        if (*self)
            (*self)->close();
    });
    m_window->setPingCallback([self] {
        if (*self && (*self)->m_pingCallback)
            (*self)->m_pingCallback();
    });
    m_window->setKillCallback([self] {
        if (*self && (*self)->m_killCallback)
            (*self)->m_killCallback();
    });
    m_window->addObserver(this);
    updateSizeConstraints();
    updateFromWindowGeometry();

    switch (m_initialStateType) {
    case WindowStateType::Maximized:
        m_window->maximize();
        break;
    case WindowStateType::Fullscreen:
        m_window->setFullscreen(true);
        break;
    case WindowStateType::Minimized:
        m_window->minimize();
        break;
    case WindowStateType::Normal:
    case WindowStateType::PrimarySnapped:
    case WindowStateType::SecondarySnapped:
        break;
    }

    const base::Size restoreSize = m_surface->restoreSize();
    if (m_window->state()->isMaximized() || m_window->state()->isFullscreen()) {
        if (!restoreSize.isEmpty())
            m_window->state()->setRestoreBounds(placeNormalWindow(restoreSize));
        else
            m_clientChoosesNormalSize = true;
    }
    m_surface->setRequestedPosition(std::nullopt);

    if (m_window->role() == WindowRole::Capture || m_window->role() == WindowRole::Picker)
        m_manager->setKeyboardGrab(m_window);
    else if (!m_window->state()->isMinimized())
        m_manager->activation()->activate(m_window);
    m_configuredContentBounds = m_window->contentBounds();
    updateChildPopupPositions();

    CF_DEBUG(cfCompositor) << "xdg toplevel mapped:" << m_applicationId << m_title
                         << (m_window->isDecorated() ? "ssd" : "csd") << "outer"
                         << m_window->bounds() << "content"
                         << m_window->contentBounds();
}

void ShellSurface::unmapToplevel()
{
    unmapChildPopups();
    // Before the window goes, so the children's windows move to the new parent.
    releaseTransientChildren();
    CF_DEBUG(cfCompositor) << "xdg toplevel unmapped:" << m_applicationId << m_title;
    Window *window = m_window;
    m_window = nullptr;
    window->removeObserver(this);
    m_manager->destroyWindow(window);
    resetConfigureState();
}

void ShellSurface::resetConfigureState()
{
    m_pendingConfigs.clear();
    m_acknowledgedConfigure.reset();
    m_boundsTransitionTarget.reset();
    m_initialConfigureSent = false;
    m_originOffset = base::Point();
    m_pendingOriginOffset = base::Point();
    m_pendingOriginOffsetAccumulator = base::Point();
    m_resizeEdge = ResizeEdge::None;
    m_pendingResizeEdge = ResizeEdge::None;
    m_pendingPopupBounds.reset();
    m_configuredContentBounds = base::Rect();
    m_boundsTransitionOldContentSize = base::Size();
    m_clientChoosesNormalSize = false;
    stopAwaitingContent();
}

} // namespace cutefish::wm
