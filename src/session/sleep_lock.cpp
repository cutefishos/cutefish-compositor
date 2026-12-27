// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "session/sleep_lock.h"
#include "core/main_loop.h"
#include "session/session_controller.h"
#include "base/logging.h"

#include <utility>

namespace cutefish::session {

namespace {

const base::LogCategory &logs()
{
    return base::LogCategory::defaultCategory();
}

// Preserve the existing maximum extra delay for the display/clock release,
// without blocking the event loop or allowing it to bypass the lock gate.
constexpr auto kDisplayPreparationTimeout = std::chrono::seconds(1);

const char *const service = "org.freedesktop.login1";
const char *const path = "/org/freedesktop/login1";
const char *const manager = "org.freedesktop.login1.Manager";
// logind resolves it to the caller's own session.
const char *const sessionPath = "/org/freedesktop/login1/session/auto";
const char *const sessionInterface = "org.freedesktop.login1.Session";
} // namespace

SleepLock::SleepLock(SessionController *session, base::dbus::Connection *bus)
    : m_session(session)
    , m_bus(bus ? bus : base::dbus::Connection::system(core::mainLoop()))
    , m_manager(m_bus, service, path, manager)
    , m_logindSession(m_bus, service, sessionPath, sessionInterface)
    , m_relock(core::mainLoop())
    , m_displayPreparationDeadline(core::mainLoop())
{
    m_relock.setSingleShot(true);
    m_relock.onTimeout = [this] {
        if (m_sleeping && !m_session->isBlocked())
            m_session->requestLock();
    };
    m_displayPreparationDeadline.setSingleShot(true);
    m_displayPreparationDeadline.onTimeout = [this] {
        if (!m_sleeping)
            return;
        if (!displayPreparationReady()) {
            m_displayPreparationTimedOut = true;
            CF_WARNING(logs()) << "Display clock release was not confirmed before sleep";
        }
        releaseWhenPrepared();
    };
    m_session->addObserver(this);
}

SleepLock::~SleepLock()
{
    m_session->removeObserver(this);
}

bool SleepLock::start(bool locks)
{
    if (m_started)
        return true;
    m_locks = locks;
    if (!m_bus) {
        CF_WARNING(logs()) << "Cannot follow logind's PrepareForSleep: no system bus";
        return false;
    }
    m_prepareForSleep =
            m_manager.onSignal("PrepareForSleep", [this](const base::dbus::Message &message) {
                bool sleeping = false;
                if (message.read(sleeping))
                    prepareForSleep(sleeping);
            });
    if (m_prepareForSleep.isNull()) {
        CF_WARNING(logs()) << "Cannot follow logind's PrepareForSleep";
        return false;
    }
    m_started = true;
    inhibit();
    updateLockedHint(m_session->state());
    return true;
}

void SleepLock::inhibit()
{
    if (!m_inhibiting.isNull() || m_inhibitor.isValid())
        return;
    m_inhibiting = m_manager.callAsync(
            "Inhibit",
            [this](const base::dbus::Reply &reply) {
                base::dbus::PendingCall done = std::move(m_inhibiting);
                if (reply.isError()) {
                    CF_WARNING(logs()) << "Cannot delay sleep:"
                               << reply.error().message;
                    return;
                }
                // Too late for this sleep; the next wake asks again.
                if (!m_sleeping)
                    m_inhibitor = reply.value<base::dbus::UnixFd>().value_or(base::dbus::UnixFd());
            },
            std::string("sleep"), std::string("Cutefish"),
            std::string(m_locks ? "Lock the screen before sleeping"
                                : "Prepare the display before sleeping"), std::string("delay"));
}

void SleepLock::setDisplayPreparationReady(std::function<bool()> ready)
{
    m_displayPreparationReady = std::move(ready);
}

bool SleepLock::displayPreparationReady() const
{
    return !m_displayPreparationReady || m_displayPreparationReady();
}

void SleepLock::displayPreparationChanged()
{
    if (!m_sleeping)
        return;
    if (displayPreparationReady())
        m_displayPreparationDeadline.stop();
    releaseWhenPrepared();
}

void SleepLock::prepareForSleep(bool sleeping)
{
    if (m_sleeping == sleeping) {
        if (!sleeping)
            inhibit();
        return;
    }
    m_sleeping = sleeping;
    m_displayPreparationDeadline.stop();
    m_displayPreparationTimedOut = false;
    // Mark sleeping before locking so the lock screen does not start the
    // fingerprint reader while the system is suspending. Observers initiate
    // display preparation without waiting for its worker.
    m_session->setSleeping(sleeping);
    if (!sleeping) {
        inhibit();
        return;
    }
    if (!displayPreparationReady())
        m_displayPreparationDeadline.start(kDisplayPreparationTimeout);
    // An unlock from the login screen finishes first; onSessionStateChanged
    // locks after it. The lock can now draw while the GPU release is pending.
    if (m_locks)
        m_session->requestLock();
    releaseWhenPrepared();
}

void SleepLock::onSessionStateChanged(SessionState state)
{
    updateLockedHint(state);
    if (!m_sleeping || !m_locks)
        return;
    if (state == SessionState::Active) {
        // Not from inside the controller's own state change.
        m_relock.start();
        return;
    }
    releaseWhenPrepared();
}

void SleepLock::releaseWhenPrepared()
{
    if (!m_sleeping)
        return;
    const SessionState state = m_session->state();
    if (m_locks && state != SessionState::Locked && state != SessionState::Login)
        return;
    if (!m_displayPreparationTimedOut && !displayPreparationReady())
        return;
    m_displayPreparationDeadline.stop();
    m_inhibitor = base::dbus::UnixFd();
}

void SleepLock::updateLockedHint(SessionState state)
{
    if (!m_started || !m_locks)
        return;
    // The hint turns on once the lock covers every output and off only when
    // the desktop is back.
    bool locked = m_lockedHint;
    if (state == SessionState::Locked)
        locked = true;
    else if (state == SessionState::Active)
        locked = false;
    if (locked == m_lockedHint)
        return;
    m_lockedHint = locked;
    if (!m_logindSession.send("SetLockedHint", locked))
        CF_WARNING(logs()) << "Cannot tell logind that the session is"
                           << (locked ? "locked" : "unlocked");
}
} // namespace cutefish::session
