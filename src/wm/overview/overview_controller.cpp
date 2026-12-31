// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "wm/overview/overview_controller.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <utility>

#include "base/i18n.h"
#include "input/cursor_shape.h"
#include "input/seat.h"
#include "scene/window_animation.h"
#include "wm/desks/desk.h"
#include "wm/desks/desk_animation.h"
#include "wm/mru_window_tracker.h"
#include "wm/overview/overview_layout.h"
#include "wm/show_desktop_controller.h"
#include "wm/stacking.h"
#include "wm/toplevel_event_handler.h"
#include "wm/window.h"
#include "wm/window_manager.h"
#include "wm/window_state.h"

using cutefish::i18n::format;
using cutefish::i18n::tr;

namespace cutefish::wm {

namespace {

const scene::WindowAnimation *animationOf(const Window *window)
{
    return window ? dynamic_cast<const scene::WindowAnimation *>(window->node()) : nullptr;
}

Window *transientRoot(Window *window)
{
    while (window && window->transientParent())
        window = window->transientParent();
    return window;
}

} // namespace

OverviewController::OverviewController(WindowManager *manager)
    : m_manager(manager)
{
    m_manager->activation()->addObserver(this);
    m_manager->desks()->addObserver(this);
    m_windowAdded = m_manager->windowAdded.connect([this](Window *) {
        if (isActive())
            rebuild(true);
    });
    // The window is out of the window manager's lists by now.
    m_windowRemoved = m_manager->windowRemoved.connect([this](Window *window) {
        m_faded.erase(window);
        if (!isActive())
            return;
        if (window == m_swipeTarget)
            m_swipeTarget = nullptr;
        rebuild(true);
    });
    m_outputsChanged = m_manager->outputsChanged.connect([this] {
        onOutputsChanged();
    });
}

OverviewController::~OverviewController()
{
    m_windowAdded.reset();
    m_windowRemoved.reset();
    m_outputsChanged.reset();
    m_manager->desks()->removeObserver(this);
    m_manager->activation()->removeObserver(this);
}

void OverviewController::setNodes(scene::OverviewNode *node, scene::OverviewDeskBarNode *bar)
{
    m_node = node;
    m_bar = bar;
    if (m_node) {
        m_node->setFinishedCallback([this](double target) {
            // From inside a frame, which is no place to change the scene.
            m_manager->runLater(std::chrono::milliseconds(0), [this, target] {
                onNodeFinished(target);
            });
        });
    }
}

bool OverviewController::isOverviewWindow(const Window *window) const
{
    if (!window || window->isShellWindow() || layerFor(window) != StackingLayer::Normal
        || !canIncludeWindowInMruList(window) || window->state()->isMinimized()
        || window->isHidden() || window->isDragPreview()
        || !animationOf(window) || window->bounds().isEmpty())
        return false;
    return m_manager->desks()->belongsToActiveDesk(window);
}

std::string OverviewController::deskName(const Desk *desk, int index) const
{
    if (desk && !desk->name().empty())
        return desk->name();
    // TRANSLATORS: the name of a desk that has none of its own, such as "Desktop 2".
    return format(tr("Desktop {number}"), {{"number", std::to_string(index + 1)}});
}

bool OverviewController::canCloseDesks(int bar) const
{
    return bar >= 0 && bar < int(m_barDesks.size()) && m_barDesks[bar].size() > 1;
}

double OverviewController::shownProgress(double timeMs) const
{
    if (!m_node || !m_node->isActive())
        return 0;
    return std::clamp(m_node->progress(timeMs), 0.0, 1.0);
}

void OverviewController::advance(double timeMs)
{
    const double shown = shownProgress(timeMs);
    std::set<Window *> faded;
    if (shown > 0) {
        for (Window *window : m_manager->windows()) {
            if (layerFor(window) == StackingLayer::AlwaysOnTop
                || layerFor(window) == StackingLayer::AboveDock)
                faded.insert(window);
        }
    }
    for (Window *window : m_faded) {
        if (!faded.contains(window))
            window->setOpacity(1);
    }
    for (Window *window : faded)
        window->setOpacity(float(1 - shown));
    m_faded = std::move(faded);
}

void OverviewController::buildBars()
{
    DesksController *desks = m_manager->desks();
    m_bars.clear();
    m_barDesks.clear();
    for (const auto &output : m_manager->outputAreas()) {
        const auto &items = desks->desksForOutput(output.bounds);
        const int count = int(items.size());
        const bool canAdd = count < DesksController::kMaxDesks;
        const base::Rect work = output.workArea.isEmpty() ? output.bounds : output.workArea;
        const int top = output.bounds.top();
        const double margin = std::round((work.top() - top + kBarPadding) / 2.0);
        scene::OverviewDeskBarNode::Bar bar;
        bar.output = output.bounds;
        std::vector<Desk *> barDesks;
        double height = std::clamp(std::round(work.height() * 0.1), 56.0, 96.0);
        const double aspect = output.bounds.width() / double(std::max(1, output.bounds.height()));
        double width = std::round(height * aspect);
        double newDesk = canAdd ? std::round(width / 2) : 0;
        const auto total = [&] {
            return count * width + (count - 1) * kBarSpacing
                    + (canAdd ? kBarSpacing + newDesk : 0);
        };
        const double room = work.width() - 2 * kMargin;
        if (total() > room && total() > 0) {
            const double shrink = room / total();
            height = std::floor(height * shrink);
            width = std::floor(width * shrink);
            newDesk = canAdd ? std::floor(width / 2) : 0;
        }
        double x = std::round(centerPixel(work).x() + 0.5 - total() / 2);
        const double y = top + margin;
        for (int index = 0; index < count; ++index) {
            scene::OverviewDeskBarNode::Desk desk;
            desk.bounds = base::RectF(x, y, width, height);
            Desk *item = items[index].get();
            desk.name = deskName(item, index);
            desk.active = desks->independent() ? item->isActive() : item == desks->chosenDesk();
            desk.id = uintptr_t(item);
            bar.desks.push_back(std::move(desk));
            barDesks.push_back(item);
            x += width + kBarSpacing;
        }
        if (canAdd)
            bar.newDesk = base::RectF(x, y, newDesk, height);
        bar.bounds = base::RectF(work.left(), top, work.width(),
                                 margin + height + kLabelHeight + kBarPadding / 2);
        m_bars.push_back(std::move(bar));
        m_barDesks.push_back(std::move(barDesks));
    }
    if (m_deskDrag)
        arrangeDraggedDesk();
}

void OverviewController::rebuild(bool animate, bool keepPlaces)
{
    if (!m_node)
        return;
    std::map<Window *, base::RectF> kept;
    if (keepPlaces) {
        for (const Item &item : m_items)
            kept[item.window] = item.bounds;
    }
    Window *pressedWindow = nullptr;
    Desk *pressedDesk = nullptr;
    if (m_press) {
        const Hit &hit = m_press->hit;
        if (hit.type == Hit::Type::Item && hit.index >= 0 && hit.index < int(m_items.size())) {
            pressedWindow = m_items[hit.index].window;
        } else if ((hit.type == Hit::Type::Desk || hit.type == Hit::Type::DeskClose)
                   && hit.bar >= 0 && hit.bar < int(m_barDesks.size()) && hit.index >= 0
                   && hit.index < int(m_barDesks[hit.bar].size())) {
            pressedDesk = m_barDesks[hit.bar][hit.index];
        }
    }

    const std::vector<Window *> &windows = m_manager->windows();
    std::vector<Window *> roots;
    for (Window *window : windows) {
        if (isOverviewWindow(window))
            roots.push_back(window);
    }

    buildBars();
    if (pressedDesk) {
        int index = -1;
        if (m_press->hit.bar < int(m_barDesks.size())) {
            const std::vector<Desk *> &desks = m_barDesks[m_press->hit.bar];
            const auto it = std::find(desks.begin(), desks.end(), pressedDesk);
            if (it != desks.end())
                index = int(it - desks.begin());
        }
        if (index < 0)
            m_press.reset();
        else
            m_press->hit.index = index;
    }
    const auto outputs = m_manager->outputAreas();
    std::map<Window *, base::RectF> places;
    for (size_t index = 0; index < outputs.size(); ++index) {
        const auto &output = outputs[index];
        std::vector<Window *> onOutput;
        std::vector<base::Rect> rects;
        for (Window *window : roots) {
            const base::Point centre = centerPixel(window->bounds());
            const bool here = output.bounds.contains(centre)
                    || (std::none_of(outputs.begin(), outputs.end(),
                                     [centre](const auto &other) {
                                         return other.bounds.contains(centre);
                                     })
                        && m_manager->outputBoundsFor(window) == output.bounds);
            if (!here)
                continue;
            onOutput.push_back(window);
            rects.push_back(window->bounds());
        }
        const base::Rect work = output.workArea.isEmpty() ? output.bounds : output.workArea;
        const int top = index < m_bars.size() ? int(std::ceil(m_bars[index].bounds.bottom()))
                                              : work.top();
        const base::Rect area = base::Rect::fromEdges(work.left() + kMargin, top + kMargin,
                                                      work.right() - kMargin, work.bottom() - kMargin);
        const auto spread = overview::spreadLayout(rects, area, kWindowGap, output.scale);
        for (size_t i = 0; i < onOutput.size() && i < spread.size(); ++i) {
            const auto it = kept.find(onOutput[i]);
            places[onOutput[i]] = it != kept.end() ? it->second : spread[i];
        }
    }

    Window *hovered = m_hovered >= 0 && m_hovered < int(m_items.size())
            ? m_items[m_hovered].window
            : nullptr;
    Window *selected = m_selected >= 0 && m_selected < int(m_items.size())
            ? m_items[m_selected].window
            : nullptr;
    Window *dragged = m_dragged >= 0 && m_dragged < int(m_items.size())
            ? m_items[m_dragged].window
            : nullptr;
    m_items.clear();
    m_hovered = m_selected = m_dragged = -1;
    int pressedIndex = -1;
    for (Window *window : roots) {
        const auto place = places.find(window);
        if (place == places.end())
            continue;
        if (window == pressedWindow)
            pressedIndex = int(m_items.size());
        if (window == hovered)
            m_hovered = int(m_items.size());
        if (window == selected)
            m_selected = int(m_items.size());
        if (window == dragged)
            m_dragged = int(m_items.size());
        m_items.push_back({window, place->second});
    }
    if (pressedWindow && pressedIndex < 0)
        m_press.reset();
    else if (pressedWindow)
        m_press->hit.index = pressedIndex;
    updateNodes(animate);
}

void OverviewController::setWallpaperNodes(std::vector<const scene::Node *> nodes)
{
    m_wallpapers = std::move(nodes);
}

void OverviewController::updateNodes(bool animate)
{
    const std::vector<Window *> &windows = m_manager->windows();
    std::vector<const scene::Node *> wallpapers;
    for (const scene::Node *wallpaper : m_wallpapers) {
        if (wallpaper->isVisible())
            wallpapers.push_back(wallpaper);
    }
    std::vector<const scene::Node *> desktops;
    for (Window *window : windows) {
        if (layerFor(window) == StackingLayer::Desktop && window->isVisible() && window->node())
            desktops.push_back(window->node());
    }
    std::vector<const scene::Node *> backdrop = wallpapers;
    backdrop.insert(backdrop.end(), desktops.begin(), desktops.end());

    std::vector<scene::OverviewNode::Item> items;
    for (const Item &item : m_items) {
        scene::OverviewNode::Item node;
        node.windows.push_back(animationOf(item.window));
        for (Window *window : windows) {
            if (window != item.window && window->isVisible() && transientRoot(window) == item.window
                && animationOf(window))
                node.windows.push_back(animationOf(window));
        }
        node.to = item.bounds;
        node.title = item.window->title();
        items.push_back(std::move(node));
    }
    m_node->setBackdrop(wallpapers);
    m_node->setFadingBackdrop(desktops);
    m_node->setItems(std::move(items), animate);
    int raised = -1;
    for (size_t index = 0; index < m_items.size(); ++index) {
        if (m_swipeTarget && m_items[index].window == m_swipeTarget)
            raised = int(index);
    }
    m_node->setRaised(raised);
    if (m_dragged >= 0)
        m_node->setDragged(m_dragged, draggedBounds(m_pointer));

    if (m_bar) {
        DesksController *desks = m_manager->desks();
        std::vector<scene::OverviewDeskBarNode::DeskContent> contents;
        for (const auto &bar : m_barDesks) {
            for (const Desk *desk : bar) {
                const auto id = uintptr_t(desk);
                if (std::none_of(contents.begin(), contents.end(), [id](const auto &item) { return item.id == id; }))
                    contents.push_back({id, {}});
            }
        }
        for (Window *window : windows) {
            if (window->isShellWindow() || layerFor(window) != StackingLayer::Normal
                || window->state()->isMinimized() || window->isHidden() || !animationOf(window)
                || !window->targetVisibility())
                continue;
            const Desk *desk = desks->deskOf(transientRoot(window));
            for (auto &item : contents) {
                if (!desk || item.id == uintptr_t(desk))
                    item.windows.push_back(animationOf(window));
            }
        }
        m_bar->setContent(backdrop, std::move(contents));
    }
    updateChrome();
}

void OverviewController::updateChrome()
{
    if (!m_node)
        return;
    const int count = int(m_items.size());
    if (m_hovered >= count)
        m_hovered = -1;
    if (m_selected >= count)
        m_selected = -1;
    m_node->setChrome({m_hovered, m_selected});
    if (!m_bar)
        return;
    const Hit target = m_dragged >= 0 ? windowDropTarget(m_pointer) : m_barHover;
    const Hit pressedOn = m_press && m_dragged < 0 && !m_deskDrag
                    && (m_press->hit.type == Hit::Type::Desk || m_press->hit.type == Hit::Type::DeskClose
                        || m_press->hit.type == Hit::Type::NewDesk)
            ? hitTest(m_press->touch ? m_touchLocation : m_pointer)
            : Hit();
    for (size_t index = 0; index < m_bars.size(); ++index) {
        auto &bar = m_bars[index];
        const bool closable = m_dragged < 0 && canCloseDesks(int(index));
        for (size_t desk = 0; desk < bar.desks.size(); ++desk) {
            const bool on = (target.type == Hit::Type::Desk || target.type == Hit::Type::DeskClose)
                    && target.bar == int(index) && target.index == int(desk);
            bar.desks[desk].highlighted = on && m_dragged >= 0;
            const bool stillOn = m_press && pressedOn.type == m_press->hit.type
                    && pressedOn.bar == m_press->hit.bar && pressedOn.index == m_press->hit.index
                    && pressedOn.bar == int(index) && pressedOn.index == int(desk);
            bar.desks[desk].pressed = stillOn && pressedOn.type == Hit::Type::Desk;
            bar.desks[desk].closeShown = on && closable;
            bar.desks[desk].closeHovered =
                    bar.desks[desk].closeShown && target.type == Hit::Type::DeskClose;
            bar.desks[desk].closePressed =
                    bar.desks[desk].closeShown && stillOn && pressedOn.type == Hit::Type::DeskClose;
        }
        bar.newDeskHighlighted = target.type == Hit::Type::NewDesk && target.bar == int(index);
        bar.newDeskPressed = m_press && m_press->hit.type == Hit::Type::NewDesk
                && m_press->hit.bar == int(index) && pressedOn.type == Hit::Type::NewDesk
                && pressedOn.bar == int(index);
    }
    m_bar->setBars(m_bars);
}

bool OverviewController::capturesInput() const
{
    return m_state == State::Entering || m_state == State::Shown;
}

void OverviewController::takePointer()
{
    if (std::exchange(m_pointerTaken, true))
        return;
    if (input::Seat *seat = m_manager->seat()) {
        seat->clearPointerFocus();
        seat->setCompositorCursorShape(input::CursorShape::Default);
    }
}

void OverviewController::releasePointer()
{
    m_pointerTaken = false;
}

void OverviewController::completeTransition()
{
    if (!m_node || m_node->isTracking())
        return;
    if (m_state == State::Entering) {
        m_node->jumpTo(1);
        m_state = State::Shown;
        setHover(hitTest(m_pointer));
    } else if (m_state == State::Exiting) {
        finish();
    }
}

bool OverviewController::acceptsPresses() const
{
    return m_node
            && (m_state == State::Shown || (m_state == State::Entering && !m_node->isTracking()));
}

void OverviewController::landDeskSwitch()
{
    if (DeskAnimationBase *animation = m_manager->desks()->animation())
        animation->finishNow();
    if (m_node)
        m_node->setContentHidden(false);
}

void OverviewController::onOutputsChanged()
{
    if (!isActive() || !m_node)
        return;
    m_press.reset();
    m_dragged = -1;
    m_deskDrag.reset();
    m_node->setGeometry(m_manager->outputBounds());
    if (m_bar)
        m_bar->setGeometry(m_manager->outputBounds());
    rebuild(false);
    if (m_bar)
        m_bar->invalidatePreviews();
    m_manager->pointerTargetsChanged();
}

void OverviewController::activateForExit(Window *window)
{
    if (!window || !m_manager->hasWindow(window))
        return;
    m_activating = true;
    if (window->isHidden())
        m_manager->unhideApplication(window);
    if (m_manager->hasWindow(window))
        m_manager->activation()->activate(window);
    m_activating = false;
    rebuild(true, true);
}

void OverviewController::begin()
{
    if (ShowDesktopController *showDesktop = m_manager->showDesktop())
        showDesktop->exitImmediately();
    m_hovered = m_selected = m_dragged = -1;
    m_barHover = {};
    m_press.reset();
    m_deskDrag.reset();
    m_node->setGeometry(m_manager->outputBounds());
    if (m_bar)
        m_bar->setGeometry(m_manager->outputBounds());
    rebuild(false);
    m_node->jumpTo(0);
    if (m_bar)
        m_bar->invalidatePreviews();
    takePointer();
    if (input::Seat *seat = m_manager->seat()) {
        seat->setCursorOverride(input::CursorShape::Default);
        m_cursorOverridden = true;
    }
}

void OverviewController::finish()
{
    m_state = State::Hidden;
    m_items.clear();
    m_bars.clear();
    m_barDesks.clear();
    m_hovered = m_selected = m_dragged = -1;
    m_swipeTarget = nullptr;
    m_press.reset();
    m_deskDrag.reset();
    m_buttons.clear();
    m_keys.clear();
    m_touches.clear();
    if (std::exchange(m_cursorOverridden, false)) {
        if (input::Seat *seat = m_manager->seat())
            seat->setCursorOverride(std::nullopt);
    }
    if (m_node) {
        m_node->jumpTo(0);
        m_node->setContentHidden(false);
        m_node->setItems({}, false);
        m_node->setBackdrop({});
        m_node->setFadingBackdrop({});
    }
    if (m_bar) {
        m_bar->setBars({});
        m_bar->setContent({}, {});
    }
    releasePointer();
    m_manager->pointerTargetsChanged();
}

void OverviewController::onNodeFinished(double target)
{
    if (!m_node || !m_node->isSettled() || m_node->target() != target)
        return;
    if (target >= 1 && m_state == State::Entering) {
        m_state = State::Shown;
        setHover(hitTest(m_pointer));
    } else if (target <= 0 && m_state == State::Exiting) {
        finish();
    }
}

void OverviewController::toggle()
{
    if (m_state == State::Entering || m_state == State::Shown)
        exit();
    else
        enter();
}

bool OverviewController::enter()
{
    if (!m_node || !m_manager->allowsActivation())
        return false;
    if (m_state == State::Entering || m_state == State::Shown)
        return true;
    // Taking the pointer from under a window drag would leave the drag without a held button.
    if (m_manager->eventHandler()->draggedWindow())
        return false;
    m_manager->dismissPopupGrabs();
    landDeskSwitch();
    if (m_state == State::Hidden)
        begin();
    takePointer();
    m_state = State::Entering;
    m_node->animateTo(1);
    return true;
}

void OverviewController::exit(Window *window)
{
    if (m_state == State::Hidden || (m_state == State::Exiting && !window))
        return;
    landDeskSwitch();
    leave(window);
}

void OverviewController::leave(Window *window)
{
    cancelPress();
    m_swipeTarget = nullptr;
    activateForExit(window);
    m_hovered = m_selected = -1;
    m_barHover = {};
    updateChrome();
    m_state = State::Exiting;
    m_node->animateTo(0);
    releasePointer();
}

void OverviewController::exitImmediately()
{
    if (m_state == State::Hidden)
        return;
    finish();
}

bool OverviewController::startSwipe(bool upward)
{
    if (!m_node || !m_manager->allowsActivation())
        return false;
    if (m_state == State::Hidden && !upward)
        return false;
    m_manager->dismissPopupGrabs();
    landDeskSwitch();
    if (m_state == State::Hidden)
        begin();
    cancelPress();
    const int target = m_hovered >= 0 ? m_hovered : m_selected;
    m_swipeTarget = !upward && m_state == State::Shown && target >= 0
            ? m_items[target].window
            : nullptr;
    m_node->setRaised(m_swipeTarget ? target : -1);
    m_hovered = m_selected = -1;
    updateChrome();
    takePointer();
    m_state = State::Entering;
    m_node->startTracking();
    return true;
}

void OverviewController::updateSwipe(double delta, double timeMs)
{
    if (m_node && m_node->isTracking())
        m_node->updateTracking(delta, timeMs);
}

void OverviewController::endSwipe(double timeMs)
{
    if (!m_node || !m_node->isTracking())
        return;
    const double target = m_node->endTracking(timeMs);
    Window *window = std::exchange(m_swipeTarget, nullptr);
    if (target >= 1) {
        m_state = State::Entering;
        m_node->setRaised(-1);
    } else {
        m_state = State::Exiting;
        activateForExit(window);
        releasePointer();
    }
}

void OverviewController::onWindowActivated(Window *gainedActive, Window *lostActive)
{
    if (m_state == State::Hidden || m_activating || !gainedActive)
        return;
    if (lostActive && !m_manager->hasWindow(lostActive))
        return;
    if (m_manager->desks()->areDesksBeingModified())
        return;
    exit();
}

void OverviewController::onDeskModeChanged()
{
    cancelPress();
    if (isActive())
        rebuild(true);
}

void OverviewController::onDeskAdded(const Desk *)
{
    if (isActive())
        rebuild(true);
}

void OverviewController::onDeskRemoved(const Desk *)
{
    if (isActive())
        rebuild(true);
}

void OverviewController::onDeskReordered(int, int)
{
    if (isActive())
        rebuild(true);
}

void OverviewController::onDeskActivationChanged(const Desk *, const Desk *)
{
    if (isActive())
        rebuild(false);
}

void OverviewController::onDeskNameChanged(const Desk *)
{
    if (!isActive())
        return;
    buildBars();
    updateChrome();
}

void OverviewController::retranslate()
{
    onDeskNameChanged(nullptr);
}

void OverviewController::onChosenDeskChanged()
{
    if (!isActive())
        return;
    buildBars();
    updateChrome();
}

void OverviewController::onWindowDeskChanged(Window *)
{
    if (isActive())
        rebuild(true);
}

} // namespace cutefish::wm
