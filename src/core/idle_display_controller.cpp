// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "core/idle_display_controller.h"

#include "backend/session/session.h"
#include "base/event_loop.h"
#include "core/logging.h"
#include "display/display_configuration_controller.h"
#include "display/display_manager.h"
#include "display/display_runtime.h"
#include "session/session_controller.h"
#include "wayland/idle_inhibition.h"

#include <algorithm>

namespace cutefish::core {

using Policy = display::IdlePowerPolicy;
using State = display::NativeDisplayDelegate::PowerState;

IdleDisplayController::IdleDisplayController(display::DisplayRuntime &runtime,
        display::DisplayConfigurationController &controller, display::DisplayManager &manager,
        backend::Session &seat, session::SessionController &session,
        wayland::IdleInhibition &inhibition, std::chrono::seconds timeout)
    : m_runtime(runtime), m_controller(controller), m_manager(manager), m_seat(seat),
      m_session(session), m_inhibition(inhibition),
      m_policy(session.state() == session::SessionState::Login ? std::chrono::seconds(0) : timeout,
               Policy::Clock::now())
{
    m_timer.setSingleShot(true);
    m_timer.onTimeout = [this] {
        m_timer.stop();
        evaluate();
    };
    m_runtime.setIdleActivityHandler([this] { activity(); });
    m_subscriptions.push_back(m_inhibition.inhibitedChanged.connect([this] {
        conditionsChanged();
    }));
    m_subscriptions.push_back(m_seat.activeChanged.connect([this](bool) {
        conditionsChanged();
    }));
    m_subscriptions.push_back(m_controller.operationFinished.connect([this](const auto &, const auto &) {
        environmentChanged(false);
    }));
    m_subscriptions.push_back(m_controller.previewChanged.connect([this](const auto &, int64_t) {
        environmentChanged(false);
    }));
    m_subscriptions.push_back(m_controller.powerAuthorityChanged.connect([this] {
        environmentChanged(false);
    }));
    m_subscriptions.push_back(m_manager.displaysChanged.connect([this](uint64_t, uint64_t) {
        environmentChanged(true);
    }));
    m_subscriptions.push_back(m_runtime.powerChanged.connect([this] {
        environmentChanged(m_policy.inFlight() == Policy::Action::None);
    }));
    m_session.addObserver(this);
    conditionsChanged();
}

IdleDisplayController::~IdleDisplayController()
{
    m_timer.stop();
    m_runtime.setIdleActivityHandler({});
    m_session.removeObserver(this);
    m_subscriptions.clear();
}

void IdleDisplayController::onSessionStateChanged(session::SessionState)
{
    conditionsChanged();
}

void IdleDisplayController::onSessionSleepingChanged(bool)
{
    conditionsChanged();
}

bool IdleDisplayController::ready() const
{
    return m_controller.powerLayoutStable() && m_runtime.hasAuthoritativePowerLayout()
            && m_seat.isActive()
            && !m_session.isSleeping();
}

void IdleDisplayController::activity()
{
    // Input delivered reentrantly while the last output locks and powers
    // down must still request a wake after that guarded transaction returns.
    m_policy.activity(Policy::Clock::now(), m_runtime.hasAutoWakeDestinations()
                      || m_policy.inFlight() == Policy::Action::Off);
    if (m_policy.wakeRequested() && !m_policy.waiting() && ready())
        scheduleEvaluation();
    arm();
}

void IdleDisplayController::conditionsChanged()
{
    m_policy.setConditions(ready(), m_inhibition.inhibited(), Policy::Clock::now());
    if (ready())
        scheduleEvaluation();
    arm();
}

void IdleDisplayController::environmentChanged(bool restart)
{
    const auto now = Policy::Clock::now();
    m_policy.setConditions(ready(), m_inhibition.inhibited(), now);
    m_policy.environmentChanged(now, restart);
    // A configuration completion may occur inside its own callback. Never
    // attempt another native commit in that stack.
    if (ready())
        scheduleEvaluation();
    arm();
}

void IdleDisplayController::scheduleEvaluation()
{
    // In wake-only mode unrelated signals never need a posted evaluation
    // or a timer. Positive idle timeouts keep their existing deadline.
    if (m_evaluationPosted || (!m_policy.wakeRequested() && !m_policy.deadline()))
        return;
    m_evaluationPosted = true;
    mainLoop()->post([weak = m_weakFactory.getWeakPtr()] {
        if (auto *self = weak.get()) {
            self->m_evaluationPosted = false;
            self->evaluate();
        }
    });
}

void IdleDisplayController::arm()
{
    const auto deadline = m_policy.deadline();
    if (!deadline) {
        if (m_timer.isActive())
            m_timer.stop();
        return;
    }
    // Motion extends the deadline without a timer syscall per event. An
    // earlier wakeup checks the current deadline and rearms if necessary.
    if (m_timer.isActive())
        return;
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(*deadline - Policy::Clock::now());
    m_timer.start(std::max(std::chrono::milliseconds(1), remaining));
}

void IdleDisplayController::evaluate()
{
    // A queued evaluation or timer can outlive the published layout. An
    // absent/placeholder layout gives no wake targets, not proof that the
    // requested wake's ownership was lost. Wait for displaysChanged.
    if (!ready()) {
        m_policy.setConditions(false, m_inhibition.inhibited(), Policy::Clock::now());
        arm();
        return;
    }
    const auto action = m_policy.next(Policy::Clock::now(),
            !m_runtime.poweredOnDestinations().empty(), !m_runtime.autoWakeDestinations().empty());
    if (action == Policy::Action::None) {
        arm();
        return;
    }
    m_timer.stop();
    m_policy.started(action);
    const bool wake = action == Policy::Action::Wake;
    const auto result = m_controller.tryInternalPower([&] {
        // Resolve ownership again inside the controller guard. Empty is
        // never submitted: it would request *every* display.
        const auto targets = wake ? m_runtime.autoWakeDestinations() : m_runtime.poweredOnDestinations();
        if (!ready() || targets.empty())
            return display::ConfigurationResult {false, false,
                    {display::DisplayErrorCode::Unavailable, "Idle power targets changed", {}},
                    std::nullopt};
        if (wake)
            return m_runtime.setPower(targets, State::On);
        return m_runtime.setPower(targets, State::Off, display::DisplayRuntime::PowerOrigin::Idle);
    });
    m_policy.finished(!result ? Policy::Result::Busy
                      : result->succeeded ? Policy::Result::Succeeded : Policy::Result::Failed,
                      Policy::Clock::now());
    if (result && !result->succeeded)
        CF_WARNING(base::LogCategory::defaultCategory()) << "Idle display power request failed:"
                                                         << result->error.message;
    // A busy wake stays pending. Only completion/preview/topology/seat
    // availability (or new input) invokes another attempt, never a poll.
    if (m_policy.wakeRequested() && !m_policy.waiting() && ready())
        scheduleEvaluation();
    arm();
}

} // namespace cutefish::core
