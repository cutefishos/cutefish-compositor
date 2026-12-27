// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <functional>

#include "base/dbus.h"
#include "base/timer.h"
#include "session/session_state.h"

namespace cutefish::session {
class SessionController;

// A logind delay inhibitor holds sleep back until the lock is on every output
// and the optional display preparation is ready (or its bounded timeout).
// The preparation deadline never bypasses the lock.
class SleepLock : public SessionObserver
{
public:
    // The system bus when no connection is given.
    explicit SleepLock(SessionController *session, base::dbus::Connection *bus = nullptr);
    SleepLock(const SleepLock &) = delete;
    SleepLock &operator=(const SleepLock &) = delete;
    ~SleepLock() override;

    // The login screen has nothing to lock and only prepares for sleep.
    bool start(bool locks = true);

    bool holdsInhibitor() const { return m_inhibitor.isValid(); }

    // Set before start(). Preparation readiness is always queried on the main
    // loop, never trusted from a possibly stale worker completion.
    void setDisplayPreparationReady(std::function<bool()> ready);
    void displayPreparationChanged();

    void onSessionStateChanged(SessionState state) override;

private:
    void prepareForSleep(bool sleeping);
    void inhibit();
    bool displayPreparationReady() const;
    void releaseWhenPrepared();
    void updateLockedHint(SessionState state);

    SessionController *m_session;
    base::dbus::Connection *m_bus;
    base::dbus::Proxy m_manager;
    base::dbus::Proxy m_logindSession;
    base::dbus::Match m_prepareForSleep;
    base::dbus::PendingCall m_inhibiting;
    base::dbus::UnixFd m_inhibitor;
    // Not from inside the controller's own state change.
    base::Timer m_relock;
    base::Timer m_displayPreparationDeadline;
    std::function<bool()> m_displayPreparationReady;
    bool m_displayPreparationTimedOut = false;
    bool m_sleeping = false;
    bool m_lockedHint = false;
    bool m_started = false;
    bool m_locks = true;
};
} // namespace cutefish::session
