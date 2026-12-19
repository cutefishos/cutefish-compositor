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

void ShellSurface::setGeometry(const base::Rect &geometry)
{
    // An empty geometry goes back to the content bounds; upstream refuses it.
    m_pendingGeometry = geometry.isEmpty() ? base::Rect() : geometry;
}

base::Rect ShellSurface::visibleBounds() const
{
    if (!m_geometry.isEmpty())
        return m_geometry;
    return base::Rect(base::Point(0, 0), m_surface ? m_surface->contentSize() : base::Size());
}

void ShellSurface::updateFromWindowGeometry()
{
    updateSurfaceOrigin();
    updateClientExteriorInsets();
}

void ShellSurface::updateSurfaceOrigin()
{
    if (m_window)
        m_window->setSurfaceOrigin(surfaceOriginForWindow());
}

void ShellSurface::updateClientExteriorInsets()
{
    if (m_window) {
        m_window->setClientExteriorInsets(clientExteriorInsets());
        m_window->setClientInputInsets(clientInputInsets());
    }
}

Insets ShellSurface::clientExteriorInsets() const
{
    // What the buffer covers outside the xdg_surface window geometry is the client's own exterior.
    if (m_geometry.isEmpty() || !m_surface)
        return Insets();
    const base::Size content = m_surface->contentSize();
    if (content.isEmpty())
        return Insets();
    if (m_window && m_window->isResizing()) {
        const auto exterior = m_window->clientExteriorInsets();
        if (!exterior.topLeft().isOrigin() && m_geometry.topLeft() == exterior.topLeft())
            return exterior;
    }
    return Insets {std::max(0, m_geometry.left()), std::max(0, m_geometry.top()),
                   std::max(0, content.width() - (m_geometry.left() + m_geometry.width())),
                   std::max(0, content.height() - (m_geometry.top() + m_geometry.height()))};
}

Insets ShellSurface::clientInputInsets() const
{
    // No input region means the whole surface takes input.
    if (!m_surface || !m_surface->inputRegion())
        return Insets();
    const base::Size content = m_surface->contentSize();
    const base::Rect input =
            m_surface->inputRegion()->boundingRect().intersected(base::Rect(base::Point(), content));
    if (content.isEmpty() || input.isEmpty())
        return Insets();
    return Insets {input.left(), input.top(), content.width() - (input.left() + input.width()),
                   content.height() - (input.top() + input.height())};
}

base::Point ShellSurface::surfaceOriginForWindow() const
{
    base::Rect visible = visibleBounds();
    if (m_resizeEdge != ResizeEdge::None && m_surface && !m_surface->contentSize().isEmpty())
        visible.setSize(visible.topLeft().isOrigin()
                                ? m_surface->contentSize()
                                : clientExteriorInsets().inset(m_surface->contentSize()));
    const base::Size windowSize = m_window->contentBounds().size();

    base::Point anchor;
    switch (m_resizeEdge) {
    case ResizeEdge::None:
        // A snap can finish before the client commits the configure that cancels the drag offset.
        if (!isSnappedStateType(m_window->presentedStateType()) || m_window->isResizing())
            anchor = m_originOffset;
        break;
    case ResizeEdge::Bottom:
    case ResizeEdge::Right:
    case ResizeEdge::BottomRight:
        break;
    case ResizeEdge::Top:
    case ResizeEdge::TopRight:
        anchor = base::Point(0, windowSize.height() - visible.height());
        break;
    case ResizeEdge::Left:
    case ResizeEdge::BottomLeft:
        anchor = base::Point(windowSize.width() - visible.width(), 0);
        break;
    case ResizeEdge::TopLeft:
        anchor = base::Point(windowSize.width() - visible.width(),
                        windowSize.height() - visible.height());
        break;
    }
    return anchor - visible.topLeft();
}

void ShellSurface::updateWindowBoundsFromClient()
{
    if (!m_window)
        return;
    // Deferred while the client still owes an acknowledgement.
    if (!m_pendingConfigs.empty())
        return;
    // An ack followed by a state-only commit still describes the old buffer.
    if (auto *animation = dynamic_cast<scene::WindowAnimation *>(m_window->node())) {
        if (animation->isWaitingForBoundsContent())
            return;
    }
    if (!m_window->state()->isNormal() || m_window->isResizing())
        return;

    const base::Size size = visibleBounds().size();
    if (size.isEmpty())
        return;

    const bool placing = std::exchange(m_clientChoosesNormalSize, false);
    if (!placing && size == m_window->contentBounds().size())
        return;

    base::Rect bounds = m_window->bounds();
    if (placing) {
        bounds = placeNormalWindow(size);
    } else {
        const base::Size oldSize = bounds.size();
        // A client that rounds its size to a grid (a terminal's cells, say)
        // must not pull an edge it shares flush with a neighbour away from
        // it: keep the shared edge put and let the opposite edge absorb the
        // difference, unless both opposite edges are shared.
        bool flushLeft = false, flushRight = false, flushTop = false, flushBottom = false;
        for (Window *other : m_manager->windows()) {
            if (other == m_window || other->isPopup() || !other->isVisible())
                continue;
            const base::Rect otherBounds = other->bounds();
            const bool verticalOverlap = bounds.y() < otherBounds.bottom()
                    && otherBounds.y() < bounds.bottom();
            const bool horizontalOverlap = bounds.x() < otherBounds.right()
                    && otherBounds.x() < bounds.right();
            flushLeft |= verticalOverlap && otherBounds.right() == bounds.x();
            flushRight |= verticalOverlap && otherBounds.x() == bounds.right();
            flushTop |= horizontalOverlap && otherBounds.bottom() == bounds.y();
            flushBottom |= horizontalOverlap && otherBounds.y() == bounds.bottom();
        }
        const bool anchorRight = flushRight && !flushLeft;
        const bool anchorBottom = flushBottom && !flushTop;
        const int previousRight = bounds.right();
        const int previousBottom = bounds.bottom();
        bounds.setSize(m_window->frameInsets().outset(size));
        if (anchorRight)
            bounds.setX(previousRight - bounds.width());
        if (anchorBottom)
            bounds.setY(previousBottom - bounds.height());
        if (!anchorRight && !anchorBottom
            && m_surface->resizeAnchor() == compositor::ResizeAnchor::Center) {
            // Halves of the difference: an integer centre would drift a pixel on every odd-sized step.
            bounds.translate((oldSize.width() - bounds.width()) / 2,
                             (oldSize.height() - bounds.height()) / 2);
            const base::Rect workArea = m_manager->workAreaFor(m_window);
            if (!workArea.isEmpty()) {
                bounds.moveLeft(std::max(workArea.left(),
                                         std::min(bounds.left(),
                                                  workArea.right() - bounds.width())));
                bounds.moveTop(std::max(workArea.top(),
                                        std::min(bounds.top(),
                                                 workArea.bottom() - bounds.height())));
            }
        }
        // A client may not grow past the work area, whatever its minimum size.
        const base::Rect workArea =
                m_window->isPopup() ? base::Rect() : m_manager->workAreaFor(m_window, bounds);
        if (!workArea.isEmpty())
            adjustBoundsSmallerThan(workArea.size(), &bounds);
    }
    if (placing) {
        if (auto *animation = dynamic_cast<scene::WindowAnimation *>(m_window->node()))
            animation->setBoundsTarget(bounds);
    }
    if (m_window->frameInsets().inset(bounds.size()) != size) {
        const bool resized = bounds.size() != m_window->bounds().size();
        m_window->setBounds(bounds);
        if (!resized)
            configure();
        return;
    }
    m_applyingClientBounds = true;
    m_window->setBounds(bounds);
    m_applyingClientBounds = false;
}

void ShellSurface::updateSizeConstraints()
{
    if (!m_window)
        return;
    m_window->setMinimumSize(m_minimumSize.isEmpty() ? base::Size(1, 1) : m_minimumSize);
    m_window->setMaximumSize(m_maximumSize);
    m_window->setResizable(computeResizable());
    // Only a configure carries a change of wm_capabilities to the client.
    const std::optional<ConfigureState> &last =
            m_pendingConfigs.empty() ? m_acknowledgedConfigure : m_pendingConfigs.back().state;
    if (last && last->maximizable != m_window->isResizable())
        configure();
}

base::Rect ShellSurface::placeNormalWindow(const base::Size &size) const
{
    base::Rect bounds = Placement().place(normalFrameInsets().outset(size),
                                          m_manager->workAreaFor(m_window));
    if (isPositionManaged())
        bounds = m_manager->boundsForNewWindow(m_window, bounds);
    return bounds;
}

base::Size ShellSurface::configureBounds() const
{
    // A client clamping its size to the bounds would lift the desktop off the dock's strip.
    if (m_manager->shellMetadata(m_surface) || (m_window && m_window->isShellWindow()))
        return base::Size(0, 0);
    const Insets insets = normalFrameInsets();
    base::Rect workArea = m_window ? m_manager->workAreaFor(m_window)
                              : m_manager->placementWorkAreaForOutput(m_initialOutput);
    if (workArea.isEmpty())
        workArea = m_manager->workAreaFor(nullptr);
    return insets.inset(workArea.size());
}

Insets ShellSurface::normalFrameInsets() const
{
    if (decorationMode() == DecorationMode::ServerSide && m_manager->frameProvider())
        return m_manager->frameProvider()->defaultExtents();
    return Insets();
}

bool ShellSurface::computeResizable() const
{
    // Both defaults are empty, and a window with no constraints must stay resizable.
    return m_minimumSize.isEmpty() || m_minimumSize != m_maximumSize;
}

base::Size ShellSurface::initialSizeForState(WindowStateType stateType) const
{
    const Insets insets = normalFrameInsets();

    switch (stateType) {
    case WindowStateType::Maximized: {
        base::Rect workArea = m_manager->workAreaForOutput(m_initialOutput);
        if (workArea.isEmpty())
            workArea = m_manager->workAreaFor(nullptr);
        return insets.inset(workArea.size());
    }
    case WindowStateType::Fullscreen:
        return m_manager->outputBoundsFor(m_window).size();
    case WindowStateType::Normal:
    case WindowStateType::Minimized:
    case WindowStateType::PrimarySnapped:
    case WindowStateType::SecondarySnapped:
        // Zero lets the client pick, as xdg-shell asks of a compositor with no opinion.
        return base::Size(0, 0);
    }
    return base::Size(0, 0);
}

} // namespace cutefish::wm
