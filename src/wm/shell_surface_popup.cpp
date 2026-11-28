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

bool ShellSurface::setPopup(ShellSurface *parent, const base::Rect &bounds)
{
    if (m_role != Role::None || !m_surface || !parent || parent == this)
        return false;

    for (ShellSurface *ancestor = parent; ancestor; ancestor = ancestor->m_parentShell) {
        if (ancestor == this)
            return false;
    }

    m_role = Role::Popup;
    m_surface->setHasRole(true);
    m_parentShell = parent;
    parent->addChildShell(this);
    m_popupBounds = bounds;
    return true;
}

void ShellSurface::grab(const void *client)
{
    if (m_role != Role::Popup)
        return;
    m_hasGrab = true;
    m_grabClient = client;
    m_manager->pushPopupGrab(this);
}

void ShellSurface::reposition(const base::Rect &bounds)
{
    if (m_role != Role::Popup)
        return;
    if (m_popupConfigureCallback) {
        sendPopupConfigure(bounds, true);
        return;
    }
    m_popupBounds = bounds;
    updatePopupPosition();
}

void ShellSurface::configurePopup()
{
    if (m_role != Role::Popup || !m_popupConfigureCallback)
        return;
    sendPopupConfigure(m_popupBounds, false);
}

void ShellSurface::sendPopupConfigure(const base::Rect &bounds, bool reposition)
{
    const std::shared_ptr<ShellSurface *> self = m_self;
    const PopupConfigureCallback callback = m_popupConfigureCallback;
    const uint32_t serial = callback(bounds);
    if (!*self)
        return;
    const std::optional<base::Rect> popupBounds =
            reposition ? std::optional<base::Rect>(bounds) : std::nullopt;
    if (serial) {
        m_pendingConfigs.push_back(Config {serial, base::Point(), ResizeEdge::None, {}, popupBounds});
    } else if (popupBounds) {
        m_popupBounds = *popupBounds;
        updatePopupPosition();
    }
}

base::Point ShellSurface::absoluteOrigin() const
{
    if (m_role == Role::Popup && m_parentShell)
        return m_parentShell->absoluteOrigin() + m_popupBounds.topLeft();
    // Relative to the parent's window geometry, which starts inside the frame.
    if (m_window)
        return m_window->contentBounds().topLeft();
    return base::Point();
}

void ShellSurface::mapPopup()
{
    if (!m_parentShell || !m_parentShell->window()) {
        m_surface->setHidden(true);
        return;
    }
    m_popupMapped = true;
    WindowInit init;
    init.type = WindowType::Popup;
    init.origin = absoluteOrigin();
    init.requestedSize = visibleBounds().size();
    init.transientParent = m_parentShell ? m_parentShell->window() : nullptr;
    m_window = m_manager->createWindow(m_surface, init);
    m_window->addObserver(this);
    updatePopupPosition();

    CF_DEBUG(cfCompositor) << "xdg popup mapped at" << absoluteOrigin() << "grab" << m_hasGrab;
}

void ShellSurface::unmapChildPopups()
{
    for (ShellSurface *child : std::vector<ShellSurface *>(m_childShells)) {
        if (child->m_popupMapped)
            child->unmapPopup();
    }
}

void ShellSurface::unmapPopup()
{
    unmapChildPopups();
    CF_DEBUG(cfCompositor) << "xdg popup unmapped";
    m_popupMapped = false;
    if (m_window) {
        Window *window = m_window;
        m_window = nullptr;
        window->removeObserver(this);
        m_manager->destroyWindow(window);
    }
    m_manager->removePopupGrab(this);
    m_hasGrab = false;
}

void ShellSurface::updatePopupPosition()
{
    if (m_role != Role::Popup || !m_surface)
        return;
    if (m_window) {
        m_window->setVisible(m_parentShell && m_parentShell->window()
                             && m_parentShell->window()->targetVisibility());
        m_window->setBounds(base::Rect(absoluteOrigin(), visibleBounds().size()));
        updateFromWindowGeometry();
    }
    updateChildPopupPositions();
    if (m_manager->compositor())
        m_manager->compositor()->scheduleRepaint();
}

void ShellSurface::updateChildPopupPositions()
{
    for (ShellSurface *child : std::vector<ShellSurface *>(m_childShells))
        child->updatePopupPosition();
}

bool ShellSurface::hasPopupDescendant(const compositor::Surface *root) const
{
    for (const ShellSurface *child : m_childShells) {
        if (child->rootSurface() == root || child->hasPopupDescendant(root))
            return true;
    }
    return false;
}

void ShellSurface::addChildShell(ShellSurface *child)
{
    if (std::find(m_childShells.begin(), m_childShells.end(), child) == m_childShells.end())
        m_childShells.push_back(child);
}

void ShellSurface::removeChildShell(ShellSurface *child)
{
    m_childShells.erase(std::remove(m_childShells.begin(), m_childShells.end(), child),
                        m_childShells.end());
}

} // namespace cutefish::wm
