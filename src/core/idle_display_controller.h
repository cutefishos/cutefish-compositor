// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <vector>

#include "base/signal.h"
#include "base/timer.h"
#include "base/weak_ptr.h"
#include "core/main_loop.h"
#include "display/idle_power_policy.h"
#include "session/session_state.h"

namespace cutefish::backend {
class Session;
}
namespace cutefish::display {
class DisplayConfigurationController;
class DisplayManager;
class DisplayRuntime;
}
namespace cutefish::session {
class SessionController;
}
namespace cutefish::wayland {
class IdleInhibition;
}

namespace cutefish::core {

// Guarded wake-on-input, with optional internal idle blanking. A zero
// timeout (including the greeter) retains wake intent without an idle timer.
// Native transactions remain in the display runtime/controller.
class IdleDisplayController final : public session::SessionObserver
{
public:
    IdleDisplayController(display::DisplayRuntime &runtime,
                          display::DisplayConfigurationController &controller,
                          display::DisplayManager &manager, backend::Session &seat,
                          session::SessionController &session, wayland::IdleInhibition &inhibition,
                          std::chrono::seconds timeout);
    ~IdleDisplayController() override;

    IdleDisplayController(const IdleDisplayController &) = delete;
    IdleDisplayController &operator=(const IdleDisplayController &) = delete;

    void onSessionStateChanged(session::SessionState) override;
    void onSessionSleepingChanged(bool) override;

private:
    bool ready() const;
    void activity();
    void conditionsChanged();
    void environmentChanged(bool restart);
    void scheduleEvaluation();
    void evaluate();
    void arm();

    display::DisplayRuntime &m_runtime;
    display::DisplayConfigurationController &m_controller;
    display::DisplayManager &m_manager;
    backend::Session &m_seat;
    session::SessionController &m_session;
    wayland::IdleInhibition &m_inhibition;
    display::IdlePowerPolicy m_policy;
    base::Timer m_timer {mainLoop()};
    bool m_evaluationPosted = false;
    std::vector<base::Subscription> m_subscriptions;
    base::WeakPtrFactory<IdleDisplayController> m_weakFactory {this};
};

} // namespace cutefish::core
