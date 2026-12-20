// SPDX-License-Identifier: BSD-3-Clause

#include "wm/gestures/touchscreen_gesture_handler.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <utility>

#include "input/hit_test.h"
#include "input/seat.h"
#include "wm/activation.h"
#include "wm/desks/desks_controller.h"
#include "wm/overview/overview_controller.h"
#include "wm/show_desktop_controller.h"
#include "wm/toplevel_event_handler.h"
#include "wm/window.h"
#include "wm/window_cycle_controller.h"
#include "wm/window_manager.h"

namespace cutefish::wm {

namespace {

using namespace std::chrono_literals;
using Contacts = input::TouchscreenGestureFilter::Contacts;

// Match in logical output coordinates, after scale and rotation.
constexpr auto kJoinTime = 210ms;
constexpr auto kDecisionTime = 500ms;
constexpr double kSlop = 0.02; // Fraction of the shorter output dimension.

double milliseconds(input::Timestamp time)
{
    return std::chrono::duration<double, std::milli>(time.time_since_epoch()).count();
}

double distance(base::PointF offset)
{
    return std::hypot(offset.x(), offset.y());
}

base::PointF centroid(const Contacts &contacts)
{
    base::PointF sum;
    for (const auto &[id, point] : contacts)
        sum = sum + point;
    return sum / double(contacts.size());
}

// Resolve translation and expansion separately. A stationary thumb should
// rule out both a swipe and a two-finger pinch with unrelated contacts.
struct Travel {
    base::PointF translation;
    double radius = 0;
    double expansion = 0;
    double deviation = 0;
    double leastExpansion = std::numeric_limits<double>::max();
    double mostExpansion = std::numeric_limits<double>::lowest();
    double shortestTravel = std::numeric_limits<double>::max();

    Travel(const Contacts &origin, const Contacts &current)
    {
        const auto from = centroid(origin);
        const auto to = centroid(current);
        translation = to - from;
        for (const auto &[id, point] : origin) {
            const auto offset = point - from;
            const auto now = current.at(id) - to;
            const double r = distance(offset);
            const double change = distance(now) - r;
            radius += r;
            expansion += change;
            deviation = std::max(deviation, distance(now - offset));
            shortestTravel = std::min(shortestTravel, distance(current.at(id) - point));
            leastExpansion = std::min(leastExpansion, change);
            mostExpansion = std::max(mostExpansion, change);
        }
        radius /= origin.size();
        expansion /= origin.size();
    }

    bool pinching(double threshold) const
    {
        if (radius < 4 * threshold || std::abs(expansion) < threshold
            || shortestTravel < std::abs(expansion) / 4
            || std::abs(expansion) < 1.5 * distance(translation))
            return false;
        return expansion > 0 ? leastExpansion > expansion / 4 : mostExpansion < expansion / 4;
    }
};

} // namespace

TouchscreenGestureHandler::TouchscreenGestureHandler(WindowManager *manager,
                                                     WindowCycleController *cycle)
    : m_manager(manager)
    , m_cycle(cycle)
{
}

bool TouchscreenGestureHandler::available() const
{
    return m_manager->allowsActivation() && !m_manager->keyboardGrab()
            && m_manager->popupGrabs().empty() && !m_manager->eventHandler()->isDragging()
            && !m_manager->seat()->drag()->busy();
}

bool TouchscreenGestureHandler::moved(const Contacts &contacts, double limit) const
{
    return std::any_of(m_origin.begin(), m_origin.end(), [&](const auto &contact) {
        return distance(contacts.at(contact.first) - contact.second) > limit;
    });
}

bool TouchscreenGestureHandler::observeContact(input::Timestamp time, int32_t id,
                                               const Contacts &contacts, const void *device)
{
    if (!available() || contacts.size() > 5 || m_cycle->isCycling()
        || m_manager->desks()->animation() || m_manager->overview()->isTransitioning())
        return false;
    const auto point = contacts.at(id);
    if (contacts.size() == 1) {
        m_output = {};
        for (const auto &area : m_manager->outputAreas()) {
            if (base::RectF(area.bounds).contains(point)) {
                m_output = area.bounds;
                break;
            }
        }
        if (m_output.isEmpty())
            return false;
        m_span = std::clamp(std::min(m_output.width(), m_output.height()), 600, 1600);
        m_device = device;
        m_firstDown = time;
        auto *active = m_manager->activation()->activeWindow();
        m_focus = active ? active->id() : 0;
    } else if (device != m_device || time - m_firstDown > kJoinTime
               || !base::RectF(m_output).contains(point) || moved(contacts, kSlop * m_span)) {
        return false;
    }
    compositor::Surface *hit = nullptr;
    const auto *window = m_manager->windowAt(point, &hit);
    if (input::isInputMethodSurface(m_manager->compositor(), hit))
        return false;
    if (window && (window->isPopup()
                   || (window->isShellWindow() && window->role() != WindowRole::Desktop)))
        return false;
    if (!m_manager->overview()->isActive() && m_manager->frameAt(point))
        return false;
    m_origin = contacts;
    return true;
}

void TouchscreenGestureHandler::restoreFocus(uint64_t id)
{
    auto *window = m_manager->windowById(id);
    if (window && !window->isActive() && window->isVisible() && !window->isHidden()
        && !window->isShellWindow() && m_manager->activation()->canActivate(window))
        m_manager->activation()->activate(window);
}

bool TouchscreenGestureHandler::start(Action action, double distance)
{
    auto *overview = m_manager->overview();
    auto *desktop = m_manager->showDesktop();
    if (m_cycle->isCycling() || m_manager->desks()->animation() || overview->isTransitioning())
        return false;
    if ((action != Action::Overview && overview->isActive())
        || (action != Action::Desktop && desktop->isActive()))
        return false;

    // Initial presses may have focused a window beneath a different finger.
    m_reversing = false;
    switch (action) {
    case Action::Overview:
        m_reversing = overview->isActive();
        if ((distance > 0) != m_reversing)
            return false;
        if (!m_reversing)
            restoreFocus(m_focus);
        if (!overview->startSwipe(!m_reversing, /*touchscreen=*/true))
            return false;
        break;
    case Action::Applications:
        restoreFocus(m_focus);
        if (!m_cycle->startSwipe())
            return false;
        break;
    case Action::Desks:
        if (m_manager->desks()->desks().size() < 2)
            return false;
        restoreFocus(m_focus);
        if (!m_manager->desks()->startSwipeAnimation(distance > 0, /*touchscreen=*/true))
            return false;
        break;
    case Action::Desktop:
        m_reversing = desktop->isActive();
        if ((distance > 0) != m_reversing)
            return false;
        if (!m_reversing) {
            restoreFocus(m_focus);
            m_beforeDesktop = m_focus;
            desktop->enter();
            if (!desktop->isActive())
                return false;
        }
        break;
    case Action::None:
        return false;
    }
    m_action = action;
    m_progress = 0;
    return true;
}

TouchscreenGestureHandler::Decision TouchscreenGestureHandler::update(input::Timestamp time,
                                                                      const Contacts &contacts)
{
    const double threshold = kSlop * m_span;
    if (!available() || contacts.size() != m_origin.size())
        return Decision::Pass;
    if (contacts.size() < 3)
        return time - m_firstDown > kJoinTime || moved(contacts, threshold)
                ? Decision::Pass : Decision::Observe;

    const Travel travel(m_origin, contacts);
    const double x = travel.translation.x();
    const double y = travel.translation.y();
    if (m_action == Action::None) {
        if (time - m_firstDown > kDecisionTime)
            return Decision::Pass;
        if (contacts.size() >= 4 && travel.pinching(threshold)) {
            if (!start(Action::Desktop, travel.expansion))
                return Decision::Pass;
        } else if (std::max(std::abs(x), std::abs(y)) >= threshold
                   && travel.deviation < 0.65 * distance(travel.translation)) {
            if (contacts.size() == 3 && std::abs(y) > 1.4 * std::abs(x)) {
                if (!start(Action::Overview, y))
                    return Decision::Pass;
            } else if (contacts.size() <= 4 && std::abs(x) > 1.4 * std::abs(y)) {
                if (!start(contacts.size() == 3 ? Action::Applications : Action::Desks, x))
                    return Decision::Pass;
            }
        }
        if (m_action == Action::None)
            return moved(contacts, 3 * threshold) ? Decision::Pass : Decision::Observe;
    }

    // Derive progress from the original contact positions so overshooting
    // and returning to the origin does not accumulate error.
    switch (m_action) {
    case Action::Overview: {
        const double progress = std::clamp(-3 * y / m_span, m_reversing ? -1.0 : 0.0,
                                           m_reversing ? 0.0 : 1.0);
        m_manager->overview()->updateSwipe(progress - m_progress, milliseconds(time));
        m_progress = progress;
        break;
    }
    case Action::Applications: {
        if (!m_cycle->isViewShown())
            return Decision::Pass;
        const int steps = int(std::floor(0.65 + std::abs(x) * 6 / m_span));
        m_cycle->updateSwipe(x > 0 ? -steps : steps);
        m_progress = steps;
        break;
    }
    case Action::Desks: {
        const double progress = std::clamp(2 * x / m_span, -1.0, 1.0);
        m_manager->desks()->updateSwipeAnimation(progress - m_progress, milliseconds(time));
        m_progress = progress;
        break;
    }
    case Action::Desktop: {
        const double range = std::clamp(travel.radius / 2, m_span * 0.08, m_span * 0.16);
        m_progress = (m_reversing ? 1 : 0) - travel.expansion / range;
        m_manager->showDesktop()->updatePinch(m_progress);
        break;
    }
    case Action::None:
        return Decision::Pass;
    }
    return Decision::Claim;
}

void TouchscreenGestureHandler::finish(input::Timestamp time, bool cancelled)
{
    cancelled = cancelled || !available();
    switch (std::exchange(m_action, Action::None)) {
    case Action::Overview: {
        auto *overview = m_manager->overview();
        if (!m_manager->allowsActivation())
            overview->exitImmediately();
        else if (!cancelled)
            overview->endSwipe(milliseconds(time));
        else if (m_reversing && overview->node())
            overview->node()->animateTo(1);
        else
            overview->exit();
        break;
    }
    case Action::Applications:
        if (cancelled || m_progress == 0)
            m_cycle->cancelCycling();
        else
            m_cycle->completeCycling();
        break;
    case Action::Desks:
        m_manager->desks()->endSwipeAnimation(milliseconds(time), cancelled);
        break;
    case Action::Desktop: {
        auto *desktop = m_manager->showDesktop();
        if (!m_manager->allowsActivation()) {
            desktop->exitImmediately();
            break;
        }
        const bool show = cancelled ? m_reversing : m_progress >= 0.5;
        auto *window = m_manager->windowById(m_beforeDesktop);
        const bool restore = window && window->isVisible() && !window->isHidden()
                && m_manager->activation()->canActivate(window);
        desktop->endPinch(show, restore ? window : nullptr);
        break;
    }
    case Action::None:
        break;
    }
}

} // namespace cutefish::wm
