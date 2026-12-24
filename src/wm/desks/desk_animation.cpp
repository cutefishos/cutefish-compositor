// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ash/wm/desks/desk_animation_base.cc and
//           desk_animation_impl.h
// Revision: 8abbac30b9cf2fe976422c58c000c94685648b65

#include "wm/desks/desk_animation.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <utility>
#include <vector>

#include "base/event_loop.h"
#include "compositor/compositor.h"
#include "core/main_loop.h"
#include "input/seat.h"
#include "scene/node.h"
#include "scene/wallpaper_node.h"
#include "scene/window_animation.h"
#include "wm/overview/overview_controller.h"
#include "wm/desks/desk.h"
#include "wm/dock_layout_manager.h"
#include "wm/mru_window_tracker.h"
#include "wm/window.h"
#include "wm/window_manager.h"

namespace cutefish::wm {

DeskAnimationBase::DeskAnimationBase(DesksController *controller, int endingDesk,
                                     bool isContinuousGestureAnimation)
    : m_controller(controller)
    , m_node(controller->switchNode())
    , m_endingDesk(endingDesk)
    , m_isContinuousGestureAnimation(isContinuousGestureAnimation)
    , m_screenshotTimeout(core::mainLoop())
{
    m_screenshotTimeout.setSingleShot(true);
    m_screenshotTimeout.setInterval(std::chrono::milliseconds(kEndingScreenshotTimeoutMs));
    m_screenshotTimeout.onTimeout = [this] {
        activateTargetDeskWithoutAnimation();
    };
}

DeskAnimationBase::~DeskAnimationBase()
{
    if (!m_finished)
        releaseNode();
}

void DeskAnimationBase::beginLiveStrip(bool inOverview)
{
    if (!m_node || !m_node->isLive() || m_liveSubscription)
        return;
    m_overviewStrip = inOverview;
    m_liveOriginDesk = m_node->startingDesk();
    if (m_liveOriginDesk < 0 || !m_node->stripDesks().count(m_liveOriginDesk))
        m_liveOriginDesk = m_node->stripDesks().empty() ? -1 : *m_node->stripDesks().begin();
    if (compositor::Compositor *compositor = m_controller->windowManager()->compositor()) {
        m_liveSubscription = compositor->frameStarted.connect([this](double frameTime) {
            if (m_node && m_node->isLive())
                applyLiveStrip(m_node->stripPosition(frameTime));
        });
    }
    if (!inOverview)
        captureLiveDesktopWindows();
    applyLiveStrip(m_node->currentPosition());
}

void DeskAnimationBase::captureLiveDesktopWindows()
{
    if (!m_liveDesktopWindows.empty() || !m_controller->hasScreenshotter())
        return;
    WindowManager *manager = m_controller->windowManager();
    for (Window *window : manager->windows()) {
        // The menu bar is captured too, even while fullscreen hides it:
        // every desk gets its own bar sliding in, mac-style.
        if ((window->role() != WindowRole::Desktop && window->role() != WindowRole::Panel)
            || !window->node() || window->bounds().isEmpty())
            continue;
        LiveDesktopWindow live;
        // The menu bar's clone crops to the client area: the glass
        // shadow margins outside it would cross the screen mid-slide
        // as a faint smudge at the bar's end.
        live.bounds = window->role() == WindowRole::Panel ? window->contentBounds() : window->bounds();
        if (live.bounds.isEmpty())
            live.bounds = window->bounds();
        m_liveDesktopWindows.emplace(window, std::move(live));
    }
    if (m_liveDesktopWindows.empty())
        return;
    // One frozen picture per strip, slid in for every desk but the
    // starting one (whose slot the real icons slide out with), the way
    // the wallpaper layers already do. The menu bar is captured once
    // per desk instead: its app menus belong to that desk's active
    // window, so a single shared picture would show the starting
    // desk's menus on every desk.
    m_controller->takeScreenshots([this](render::Renderer &renderer) {
        const bool blurSuppressed = renderer.suppressBackgroundBlur;
        renderer.suppressBackgroundBlur = true;
        for (auto &[window, live] : m_liveDesktopWindows) {
            const auto *animation = dynamic_cast<scene::WindowAnimation *>(window->node());
            if (!animation)
                continue;
            if (window->role() == WindowRole::Panel) {
                // Capture the starting desk first: by the time the
                // ending desk is activated for its picture, the app
                // menus already describe the ending desk, and the
                // starting desk's picture can no longer be taken.
                std::vector<int> desks(m_node->stripDesks().begin(), m_node->stripDesks().end());
                std::sort(desks.begin(), desks.end(), [&](int a, int b) {
                    return (a == m_liveOriginDesk) > (b == m_liveOriginDesk);
                });
                for (int desk : desks)
                    if (!live.deskTextures.count(desk))
                        live.deskTextures[desk] =
                                captureMenuBarForDesk(desk, live.bounds, renderer);
                continue;
            }
            if (live.texture)
                continue;
            const base::Rect target(base::Point(), live.bounds.size());
            const bool drawn = renderer.renderToTexture(live.texture, target, [&] {
                renderer.clear({0, 0, 0, 0});
                animation->renderPresented(renderer, {base::RectF(target), 1, 0, 0});
            });
            if (!drawn)
                live.texture.reset();
            else
                live.texture->label = "desk switch desktop clone";
        }
        renderer.suppressBackgroundBlur = blurSuppressed;
    });
    // The menu bar belongs to the strip for this switch: the layout
    // must not place or hide it underneath, and a bar parked hidden
    // under a fullscreen window has to show for its slide.
    if (DockLayoutManager *layout = manager->dockLayoutManager()) {
        for (auto &[window, live] : m_liveDesktopWindows) {
            if (window->role() != WindowRole::Panel || live.deskTextures.empty())
                continue;
            layout->setStripDriven(window, true);
            window->setPresentationHidden(false);
        }
    }
}

bool DeskAnimationBase::fullscreenOnDesk(const Desk *desk, const base::Rect &output) const
{
    if (!desk)
        return false;
    WindowManager *manager = m_controller->windowManager();
    const auto onDesk = [&](const Window *candidate) {
        return candidate && candidate->role() == WindowRole::Normal && !candidate->isPopup()
                && m_controller->deskOf(candidate) == desk
                && manager->outputBoundsFor(candidate) == output;
    };
    const Window *topmost = nullptr;
    if (manager->mruWindowTracker()) {
        for (Window *candidate : manager->mruWindowTracker()->buildMruWindowList()) {
            if (onDesk(candidate)) {
                topmost = candidate;
                break;
            }
        }
    }
    if (!topmost) {
        const auto &windows = manager->windows();
        for (auto it = windows.rbegin(); it != windows.rend() && !topmost; ++it)
            if (onDesk(*it))
                topmost = *it;
    }
    for (const Window *candidate = topmost; candidate; candidate = candidate->transientParent())
        if (candidate->stateType() == WindowStateType::Fullscreen)
            return true;
    return false;
}

std::unique_ptr<render::Texture> DeskAnimationBase::captureMenuBarForDesk(int deskIndex,
                                                                          const base::Rect &bounds,
                                                                          render::Renderer &renderer)
{
    // Runs inside captureLiveDesktopWindows' takeScreenshots paint
    // callback, which is already capturing on this renderer.
    WindowManager *manager = m_controller->windowManager();
    Window *panel = nullptr;
    for (Window *candidate : manager->windows())
        if (candidate->role() == WindowRole::Panel && candidate->node()) {
            panel = candidate;
            break;
        }
    if (!panel)
        return nullptr;
    const auto *animation = dynamic_cast<scene::WindowAnimation *>(panel->node());
    if (!animation)
        return nullptr;

    Desk *target = m_controller->deskAt(deskIndex);
    Desk *previous = m_controller->activeDesk();
    const bool savedHidden = panel->isPresentationHidden();
    // Internal activation only: activateDesk would launch a new strip
    // animation mid-switch and clobber this one (its live desks would
    // be cleared and no clones would survive to be drawn).
    if (target && target != previous)
        activateDeskDuringAnimation(target, false);
    // The app-menu model rebuilds its rows on activation through a
    // posted, coalesced update: render the bar only once the event
    // loop has settled it for this desk, or the picture keeps the
    // previous desk's menus (the origin desk's comes out empty).
    core::mainLoop()->dispatch();
    panel->setPresentationHidden(false);
    std::unique_ptr<render::Texture> texture;
    const base::Rect targetRect(base::Point(), bounds.size());
    const bool drawn = renderer.renderToTexture(texture, targetRect, [&] {
        renderer.clear({0, 0, 0, 0});
        animation->renderPresented(renderer, {base::RectF(targetRect), 1, 0, 0});
    });
    if (previous && previous != target)
        activateDeskDuringAnimation(previous, false);
    panel->setPresentationHidden(savedHidden);
    if (!drawn) {
        texture.reset();
        return nullptr;
    }
    texture->label = "desk switch menu bar clone";
    return texture;
}

void DeskAnimationBase::applyLiveStrip(double position)
{
    if (!m_node || !m_node->isLive())
        return;
    m_liveDesks = m_node->stripDesks();
    if (m_overviewStrip) {
        if (OverviewController *overview = m_controller->windowManager()->overview())
            overview->applyDeskTransition(m_liveDesks, position);
        return;
    }
    WindowManager *manager = m_controller->windowManager();
    const auto offsetFor = [&](Window *window, int slot) {
        const int width = manager->outputBoundsFor(window).width();
        const double distance = m_node->slotDistance(width > 0 ? width : 1);
        return int(std::lround((slot - position) * distance));
    };
    const auto coversDesk = [&](int deskIndex, WindowStateType type, const base::Rect &output) {
        const Desk *desk = m_controller->deskAt(deskIndex);
        return desk && std::any_of(manager->windows().begin(), manager->windows().end(),
                                   [&](Window *candidate) {
                                       return candidate->stateType() == type
                                               && m_controller->deskOf(candidate) == desk
                                               && manager->outputBoundsFor(candidate) == output;
                                   });
    };
    // fullscreenOnDesk: see the method below.
    for (Window *window : std::vector<Window *>(manager->windows())) {
        if (!manager->hasWindow(window))
            continue;
        if (window->role() == WindowRole::Desktop || window->role() == WindowRole::Panel) {
            // The desktop icons slide out with the desk the strip started
            // on, and a captured copy slides in for every other desk on
            // the strip. The menu bar is the other way round: the real
            // bar slides in with the ending desk (live content, home at
            // the landing), and its captured copy slides out with the
            // starting desk. Both sides shown as captured pictures
            // instead (below) so no live backdrop blur smears the bar's
            // edge where it crosses the inter-desk gap.
            if (m_liveOriginDesk < 0)
                continue;
            const bool menuBar = window->role() == WindowRole::Panel;
            const int realDesk = menuBar && m_liveDesks.count(m_endingDesk) ? m_endingDesk
                                                                             : m_liveOriginDesk;
            int offset = offsetFor(window, m_node->slotOfDesk(realDesk));
            if (menuBar) {
                // Keep the glass shadow margins offscreen until the
                // landing: crossing the screen mid-slide they read as a
                // faint smudge at the bar's end. The extra inset fades
                // out as the strip arrives, so the landing is exact.
                const Insets insets = window->frameInsets();
                const double away =
                        std::clamp(std::abs(position - m_node->slotOfDesk(realDesk)), 0.0, 1.0);
                if (offset > 0)
                    offset += int(std::lround(insets.left * away));
                else if (offset < 0)
                    offset -= int(std::lround(insets.right * away));
            }
            if (window->presentationOffset() != base::Point(offset, 0))
                window->setPresentationOffset(base::Point(offset, 0));
            // A fullscreen ending desk has no menu bar at any point of
            // the approach, not just after landing.
            if (menuBar)
                window->setPresentationHidden(fullscreenOnDesk(
                        m_controller->deskAt(m_endingDesk), manager->outputBoundsFor(window)));
            const auto found = m_liveDesktopWindows.find(window);
            if (found == m_liveDesktopWindows.end() || !window->node() || !window->node()->parent()
                || (!menuBar && !found->second.texture) || (menuBar && found->second.deskTextures.empty()))
                continue;
            LiveDesktopWindow &live = found->second;
            // With a captured copy carrying every desk on the strip,
            // the live bar itself stays hidden until the landing: its
            // backdrop blur would otherwise darken its edge where it
            // crosses the gap between desks.
            if (menuBar)
                window->setPresentationHidden(true);
            scene::Node *container = window->node()->parent();
            const base::Rect output = manager->outputBoundsFor(window);
            for (int desk : m_liveDesks) {
                // The real window carries its own desk's slot; every
                // other desk on the strip gets the captured copy, so
                // fast bends through intermediate desks still show
                // their bars sliding past. The menu bar is hidden for
                // the whole strip, so every desk gets a copy.
                if (!menuBar && desk == realDesk)
                    continue;
                // A fullscreen desk has no menu bar of its own to fake.
                if (menuBar && fullscreenOnDesk(m_controller->deskAt(desk), output))
                    continue;
                auto [it, inserted] = live.clones.try_emplace(desk, nullptr);
                if (inserted) {
                    render::Texture *picture = live.texture.get();
                    if (menuBar) {
                        const auto pictureIt = live.deskTextures.find(desk);
                        picture = pictureIt != live.deskTextures.end() && pictureIt->second
                                ? pictureIt->second.get()
                                : picture;
                    }
                    auto clone = std::make_unique<scene::TextureNode>(picture,
                                                                      "desk switch desktop clone");
                    clone->setEventTargetingBlocked(true);
                    it->second = static_cast<scene::Node *>(container->addChild(std::move(clone)));
                    std::vector<scene::Node *> order = container->children();
                    order.erase(std::remove(order.begin(), order.end(), it->second), order.end());
                    const auto at = std::find(order.begin(), order.end(), window->node());
                    if (at != order.end())
                        order.insert(at, it->second);
                    container->reorderChildren(order);
                }
                const int cloneOffset = offsetFor(window, m_node->slotOfDesk(desk));
                const base::Rect geometry = live.bounds.translated(base::Point(cloneOffset, 0));
                if (it->second && it->second->geometry() != geometry)
                    it->second->setGeometry(geometry);
            }
            continue;
        }
        if (window->role() == WindowRole::Dock) {
            DockLayoutManager *layout = manager->dockLayoutManager();
            if (!layout || m_liveOriginDesk < 0 || !m_controller->deskAt(m_endingDesk))
                continue;
            // The bars take part in the strip only when their visibility
            // flips between the two desks: sunk under a fullscreen or
            // maximized window on one side, shown on the other. Leaving
            // such a desk they rise along with the strip; arriving at
            // one they sink along with it. Everywhere else they stay
            // where they are.
            const base::Rect output = manager->outputBoundsFor(window);
            if (window->role() == WindowRole::Dock && !output.isEmpty()) {
                // The pointer resting at the very bottom is already
                // holding the dock up: no rise or sink under it.
                const base::PointF pointer =
                        manager->seat() ? manager->seat()->pointerLocation() : base::PointF();
                const base::Rect bounds = window->bounds();
                const base::Rect dockZone(bounds.left(), bounds.top(), bounds.width(),
                                          output.bottom() - bounds.top());
                if (dockZone.contains(pointer.toPoint())
                    || pointer.y() >= output.bottom() - DockLayoutManager::kRevealStripPx) {
                    if (m_liveShellWindows.erase(window) != 0)
                        layout->endStripRise(window);
                    continue;
                }
            }
            const auto hidesAt = [&](int deskIndex) {
                const bool fullscreen = fullscreenOnDesk(m_controller->deskAt(deskIndex), output);
                return fullscreen
                        || layout->behavior() == DockAutoHideBehavior::Always
                        || (coversDesk(deskIndex, WindowStateType::Maximized, output)
                            && layout->behavior() != DockAutoHideBehavior::Never);
            };
            // The rise is a function of the strip position alone: fully
            // sunk over the slots of desks that hide the bar, fully home
            // over the others, interpolated between. Anchoring it to the
            // ending desk instead would re-sink the bars at every bend
            // of a held shortcut crossing several empty desks.
            if (!layout->hasStripRise(window)
                && hidesAt(m_liveOriginDesk) == hidesAt(m_endingDesk)) {
                if (m_liveShellWindows.erase(window) != 0)
                    layout->endStripRise(window);
                continue;
            }
            const int lastSlot = int(m_liveDesks.size()) - 1;
            if (lastSlot < 0)
                continue;
            const auto deskAtSlot = [&](int slot) {
                const int wanted = std::clamp(slot, 0, lastSlot);
                for (int desk : m_liveDesks)
                    if (m_node->slotOfDesk(desk) == wanted)
                        return desk;
                return -1;
            };
            const double clamped = std::clamp(position, 0.0, double(lastSlot));
            const int loSlot = int(std::floor(clamped));
            const int hiSlot = std::min(loSlot + 1, lastSlot);
            const double loRise = hidesAt(deskAtSlot(loSlot)) ? 0.0 : 1.0;
            const double hiRise = hidesAt(deskAtSlot(hiSlot)) ? 0.0 : 1.0;
            const double rise = loRise + (hiRise - loRise) * (clamped - loSlot);
            layout->setStripRise(window, rise);
            m_liveShellWindows.insert(window);
            continue;
        }
        Desk *desk = m_controller->deskOf(window);
        if (!desk || !m_liveDesks.count(m_controller->deskIndex(desk)))
            continue;
        if (window->isDeskHidden())
            window->setDeskHidden(false);
        const int width = manager->outputBoundsFor(window).width();
        const double distance = m_node->slotDistance(width > 0 ? width : 1);
        const int offset = int(std::lround((m_node->slotOfDesk(m_controller->deskIndex(desk)) - position)
                                           * distance));
        if (window->presentationOffset() != base::Point(offset, 0))
            window->setPresentationOffset(base::Point(offset, 0));
    }

    // The wallpaper slides with its desk too: the original layer follows
    // the starting desk, and a copy of the same picture slides in for every
    // other desk on the strip. The gap between the layers is the line
    // between the desks.
    for (scene::WallpaperNode *node : manager->wallpaperNodes()) {
        if (!node || !node->parent())
            continue;
        LiveWallpaper &live = m_liveWallpapers[node];
        if (live.geometry.isEmpty())
            live.geometry = node->geometry();
        const double distance =
                m_node->slotDistance(live.geometry.width() > 0 ? live.geometry.width() : 1);
        for (int desk : m_liveDesks) {
            scene::Node *target = node;
            if (desk != m_liveOriginDesk) {
                auto [it, inserted] = live.clones.try_emplace(desk, nullptr);
                if (inserted) {
                    auto clone = std::make_unique<scene::WallpaperNode>();
                    clone->setPicture(node->picture());
                    clone->setColor(node->color());
                    clone->setGradient(node->gradient());
                    scene::Node *container = node->parent();
                    it->second = static_cast<scene::Node *>(container->addChild(std::move(clone)));
                    container->lower(it->second);
                }
                target = it->second;
            }
            const int offset =
                    int(std::lround((m_node->slotOfDesk(desk) - position) * distance));
            const base::Rect geometry = live.geometry.translated(base::Point(offset, 0));
            if (target->geometry() != geometry)
                target->setGeometry(geometry);
        }
    }
}

void DeskAnimationBase::clearLiveStrip()
{
    m_liveSubscription.reset();
    if (m_overviewStrip) {
        if (OverviewController *overview = m_controller->windowManager()->overview())
            overview->endDeskTransition();
        m_overviewStrip = false;
    }
    if (DockLayoutManager *layout = m_controller->windowManager()->dockLayoutManager()) {
        for (Window *window : m_liveShellWindows)
            layout->endStripRise(window);
    }
    m_liveShellWindows.clear();
    for (auto &[window, live] : m_liveDesktopWindows) {
        for (const auto &[desk, clone] : live.clones) {
            if (clone && clone->parent())
                clone->parent()->removeChild(clone);
        }
        if (window->role() == WindowRole::Panel) {
            if (DockLayoutManager *layout = m_controller->windowManager()->dockLayoutManager()) {
                const bool shown = !fullscreenOnDesk(m_controller->deskAt(m_endingDesk),
                                                     m_controller->windowManager()->outputBoundsFor(window));
                layout->endStripDriven(window, shown);
            }
        }
    }
    m_liveDesktopWindows.clear();
    if (m_liveDesks.empty())
        return;
    for (auto &[node, live] : m_liveWallpapers) {
        for (const auto &[desk, clone] : live.clones) {
            if (clone && clone->parent())
                clone->parent()->removeChild(clone);
        }
        node->setGeometry(live.geometry);
    }
    m_liveWallpapers.clear();

    WindowManager *manager = m_controller->windowManager();
    for (Window *window : std::vector<Window *>(manager->windows())) {
        if (!manager->hasWindow(window))
            continue;
        if (window->role() == WindowRole::Desktop || window->role() == WindowRole::Panel) {
            if (window->presentationOffset() != base::Point())
                window->setPresentationOffset(base::Point());
            continue;
        }
        Desk *desk = m_controller->deskOf(window);
        if (!desk || !m_liveDesks.count(m_controller->deskIndex(desk)))
            continue;
        if (window->presentationOffset() != base::Point())
            window->setPresentationOffset(base::Point());
        window->setDeskHidden(desk && !desk->isActive());
    }
    m_liveDesks.clear();
    m_liveOriginDesk = -1;
    m_warmedDesks.clear();
}

void DeskAnimationBase::releaseNode()
{
    clearLiveStrip();
    m_screenshotTimeout.stop();
    if (m_node) {
        m_node->setEndingScreenshotCallback({});
        m_node->setFinishedCallback({});
        m_node->stop();
    }
    m_controller->notify([](DesksObserver *observer) {
        observer->onDeskSwitchAnimationFinished();
    });
}

void DeskAnimationBase::launch()
{
    m_controller->notify([](DesksObserver *observer) {
        observer->onDeskSwitchAnimationLaunching();
    });

    if (!m_node || !startNode()) {
        activateTargetDeskWithoutAnimation();
        return;
    }
    // Both run from inside a frame, which is no place to change the scene.
    m_node->setEndingScreenshotCallback([this] {
        core::mainLoop()->post([animation = m_weakFactory.getWeakPtr()] {
            if (animation)
                animation->onEndingDeskScreenshotTaken();
        });
    });
    m_node->setFinishedCallback([this] {
        core::mainLoop()->post([animation = m_weakFactory.getWeakPtr()] {
            // The fingers or another key press may have taken the strip on meanwhile.
            if (animation && !animation->m_node->isAnimating() && !animation->m_node->isTracking())
                animation->onDeskSwitchAnimationFinished();
        });
    });

    // The starting frames cover the desk content now, so the ending desk can be activated unseen.
    onStartingDeskScreenshotTakenInternal(m_endingDesk);
    takeEndingScreenshot(m_endingDesk);
}

void DeskAnimationBase::takeEndingScreenshot(int desk)
{
    m_node->takeEndingScreenshot(desk);
    m_screenshotTimeout.start();
    if (m_node->isLive() && !m_overviewStrip)
        warmDesk(desk);
}

void DeskAnimationBase::warmDesk(int deskIndex)
{
    if (deskIndex == m_liveOriginDesk || m_warmedDesks.count(deskIndex))
        return;
    m_warmedDesks.insert(deskIndex);
    Desk *desk = m_controller->deskAt(deskIndex);
    if (!desk || !m_controller->hasScreenshotter())
        return;
    WindowManager *manager = m_controller->windowManager();
    std::vector<Window *> incoming;
    for (Window *window : manager->windows()) {
        if (manager->hasWindow(window) && m_controller->deskOf(window) == desk && window->node())
            incoming.push_back(window);
    }
    if (incoming.empty())
        return;

    // Rendered presented at their real geometry, without unhiding them:
    // the capture warms each window's texture while the strip is at rest.
    std::vector<std::pair<Window *, base::Point>> saved;
    for (Window *window : incoming) {
        saved.emplace_back(window, window->presentationOffset());
        window->setPresentationOffset(base::Point());
    }
    m_controller->takeScreenshots([&](render::Renderer &renderer) {
        for (Window *window : incoming) {
            if (auto *animation = dynamic_cast<scene::WindowAnimation *>(window->node()))
                animation->renderPresented(
                        renderer, {base::RectF(window->bounds()), 1, 0, 0});
        }
    });
    for (auto &[window, offset] : saved)
        window->setPresentationOffset(offset);
}

void DeskAnimationBase::onEndingDeskScreenshotTaken()
{
    m_screenshotTimeout.stop();
    if (m_isContinuousGestureAnimation)
        return;
    m_node->startAnimation();
}

void DeskAnimationBase::onDeskSwitchAnimationFinished()
{
    if (std::exchange(m_finished, true))
        return;
    m_screenshotTimeout.stop();
    onDeskSwitchAnimationFinishedInternal();
    releaseNode();
    m_controller->onAnimationFinished(this);
}

void DeskAnimationBase::activateDeskDuringAnimation(Desk *desk, bool updateWindowActivation)
{
    m_controller->activateDeskInternal(desk, updateWindowActivation);
}

void DeskAnimationBase::activateTargetDeskWithoutAnimation()
{
    if (std::exchange(m_finished, true))
        return;
    releaseNode();
    onDeskSwitchAnimationFinishedInternal();
    m_controller->onAnimationFinished(this);
}

DeskActivationAnimation::DeskActivationAnimation(DesksController *controller, int startingDesk,
                                                 int endingDesk, DesksSwitchSource source,
                                                 bool updateWindowActivation, bool live)
    : DeskAnimationBase(controller, endingDesk, source == DesksSwitchSource::DeskSwitchTouchpad)
    , m_source(source)
    , m_updateWindowActivation(updateWindowActivation)
    , m_startingDesk(startingDesk)
    , m_type(live ? (source == DesksSwitchSource::MiniViewButton
                         ? scene::DeskSwitchNode::Type::Glide
                         : scene::DeskSwitchNode::Type::Continuous)
                  : source == DesksSwitchSource::DeskSwitchShortcut
                          || source == DesksSwitchSource::DeskSwitchTouchpad
                  ? scene::DeskSwitchNode::Type::Continuous
                  : source == DesksSwitchSource::MiniViewButton
                  ? scene::DeskSwitchNode::Type::Glide
                  : scene::DeskSwitchNode::Type::Quick)
    , m_live(live)
{
    if (m_isContinuousGestureAnimation)
        m_chosenDesk = startingDesk;
    // In the overview the bar outlines the ending desk from the first
    // frame on, so it flips before the slide gets moving.
    if (OverviewController *overview = controller->windowManager()->overview();
        overview && overview->isActive())
        m_chosenDesk = endingDesk;
}

bool DeskActivationAnimation::startNode()
{
    m_node->setGeometry(m_controller->windowManager()->outputBounds());
    if (m_live) {
        m_node->startLive(m_type, int(m_controller->desks().size()), m_startingDesk,
                          m_endingDesk, m_controller->referenceWidth());
        if (!m_node->isActive())
            return false;
        OverviewController *overview = m_controller->windowManager()->overview();
        // An overview that is already on its way out must not carry the
        // switch: finish it now and slide the real desks instead, or
        // the switch lands without any animation at all.
        if (overview && overview->state() == OverviewController::State::Exiting)
            overview->exitImmediately();
        beginLiveStrip(m_source != DesksSwitchSource::MiniViewButton && overview
                       && overview->isActive());
        return true;
    }
    auto frames = m_controller->takeScreenshots([this](render::Renderer &renderer) {
        m_node->paintCoveredContent(renderer);
    });
    if (frames.empty())
        return false;
    m_node->start(m_type, int(m_controller->desks().size()), m_startingDesk, m_endingDesk,
                  std::move(frames), m_controller->referenceWidth());
    return m_node->isActive();
}

bool DeskActivationAnimation::replace(bool movingLeft, DesksSwitchSource source)
{
    if (source != m_source)
        return false;
    const int chosenBefore = m_chosenDesk;
    OverviewController *overview = m_controller->windowManager()->overview();
    const bool overviewActive = overview && overview->isActive();
    if (m_isContinuousGestureAnimation) {
        if (overviewActive)
            m_chosenDesk = m_endingDesk;
        if (m_chosenDesk != chosenBefore)
            m_controller->notify([](DesksObserver *observer) { observer->onChosenDeskChanged(); });
        return true;
    }
    if (!m_node->endingScreenshotTaken())
        return false;

    const int ending = m_endingDesk + (movingLeft ? -1 : 1);
    if (ending < 0 || ending >= int(m_controller->desks().size()))
        return true;
    // Bend at most one desk past the one most of the strip is showing, so
    // a held shortcut steps desk by desk instead of whipping to the end
    // (and the presses past the last desk land softly instead of finishing
    // the slide on the spot).
    const int visible = m_node->mostVisibleDesk();
    if (movingLeft ? ending < visible - 1 : ending > visible + 1)
        return true;
    m_endingDesk = ending;
    if (overviewActive)
        m_chosenDesk = ending;
    if (m_chosenDesk != chosenBefore)
        m_controller->notify([](DesksObserver *observer) { observer->onChosenDeskChanged(); });

    if (!m_node->replaceAnimation(ending)) {
        onEndingDeskScreenshotTaken();
        return true;
    }
    prepareDeskForScreenshot(ending);
    takeEndingScreenshot(ending);
    return true;
}

bool DeskActivationAnimation::updateSwipeAnimation(double deskDelta, double timeMs)
{
    if (!m_isContinuousGestureAnimation)
        return false;
    const std::optional<int> ending = m_node->updateSwipeAnimation(deskDelta, timeMs);
    if (ending) {
        m_endingDesk = *ending;
        prepareDeskForScreenshot(*ending);
        takeEndingScreenshot(*ending);
    }
    // In the overview the outline follows the desk most of the strip is
    // showing, so it flips as the fingers cross halfway instead of only
    // on release.
    if (OverviewController *overview = m_controller->windowManager()->overview();
        overview && overview->isActive()) {
        const int visible = m_node->mostVisibleDesk();
        if (visible != m_chosenDesk) {
            m_chosenDesk = visible;
            m_controller->notify([](DesksObserver *observer) { observer->onChosenDeskChanged(); });
        }
    }
    return true;
}

bool DeskActivationAnimation::endSwipeAnimation(double timeMs)
{
    if (!m_isContinuousGestureAnimation)
        return false;
    m_endingDesk = m_node->endSwipeAnimation(timeMs);
    m_chosenDesk = -1;
    if (m_node->endingScreenshotTaken())
        stopScreenshotTimeout();
    if (Desk *desk = m_controller->deskAt(m_endingDesk))
        activateDeskDuringAnimation(desk, m_updateWindowActivation);
    return true;
}

void DeskActivationAnimation::onStartingDeskScreenshotTakenInternal(int endingDesk)
{
    prepareDeskForScreenshot(endingDesk);
}

void DeskActivationAnimation::onDeskSwitchAnimationFinishedInternal()
{
    if (Desk *desk = m_controller->deskAt(m_endingDesk)) {
        if (desk == m_controller->activeDesk()) {
            // Already activated at launch; activate again so its MRU window
            // holds focus even if activation was lost mid-slide (the desk
            // activation itself would short-circuit as unchanged).
            desk->activate(m_updateWindowActivation);
        } else {
            activateDeskDuringAnimation(desk, m_updateWindowActivation);
        }
    }
}

void DeskActivationAnimation::prepareDeskForScreenshot(int index)
{
    if (Desk *desk = m_controller->deskAt(index))
        activateDeskDuringAnimation(desk, m_updateWindowActivation);
}

DeskRemovalAnimation::DeskRemovalAnimation(DesksController *controller, int deskToRemove,
                                           int deskToActivate)
    : DeskAnimationBase(controller, deskToActivate, false)
    , m_deskToRemove(deskToRemove)
{
}

bool DeskRemovalAnimation::startNode()
{
    const Desk *removed = m_controller->deskAt(m_deskToRemove);
    auto still = m_controller->takeWindowScreenshots([this, removed](const Window *window) {
        return m_controller->deskOf(window) == removed;
    });
    if (still.empty())
        return false;
    std::set<std::string> outputs;
    for (const auto &[output, frame] : still)
        outputs.insert(output);
    m_node->setGeometry(m_controller->windowManager()->outputBounds());
    m_node->startRemoval(int(m_controller->desks().size()), m_deskToRemove, m_endingDesk,
                         std::move(still), std::move(outputs), m_controller->referenceWidth());
    return m_node->isActive();
}

void DeskRemovalAnimation::onStartingDeskScreenshotTakenInternal(int endingDesk)
{
    // The next phase copies the desk being activated before the removed desk's
    // windows move to it.
    if (Desk *desk = m_controller->deskAt(endingDesk))
        activateDeskDuringAnimation(desk, /*updateWindowActivation=*/false);
}

void DeskRemovalAnimation::onDeskSwitchAnimationFinishedInternal()
{
    Desk *removed = m_controller->deskAt(m_deskToRemove);
    if (!removed)
        return;
    if (removed == m_controller->activeDesk()) {
        m_controller->removeDeskInternal(removed, /*deskSwitched=*/false);
        return;
    }
    m_controller->removeDeskInternal(removed, /*deskSwitched=*/true);
}

} // namespace cutefish::wm

