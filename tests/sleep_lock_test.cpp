// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "fake_logind.h"
#include "loop_test_util.h"
#include "scene/node.h"
#include "session/session_controller.h"
#include "session/sleep_lock.h"

#include <algorithm>
#include <optional>
#include <vector>

#include <gtest/gtest.h>

using namespace cutefish;

namespace {

class StateRecorder : public session::SessionObserver
{
public:
    explicit StateRecorder(session::SessionController *controller)
        : m_controller(controller)
    {
        m_controller->addObserver(this);
    }

    ~StateRecorder() override { m_controller->removeObserver(this); }

    void onSessionStateChanged(session::SessionState state) override { states.push_back(state); }

    std::vector<session::SessionState> states;

private:
    session::SessionController *m_controller;
};

class SleepLockTest : public testing::Test
{
protected:
    test::FakeLogind logind;
    // The service under test reaches logind on the session bus.
    base::dbus::Connection *bus = base::dbus::Connection::session(core::mainLoop());

    bool waitFor(const std::function<bool()> &done) { return test::runUntil(done); }
};

} // namespace

TEST_F(SleepLockTest, SleepWaitsForTheLockOnEveryOutput)
{
    ASSERT_TRUE(logind.isValid());
    scene::Node root;
    session::SecureContainer secure(&root);
    session::SessionController controller(&secure);
    controller.setOutputs({{"one", base::Rect(0, 0, 800, 600)},
                           {"two", base::Rect(800, 0, 800, 600)}});
    session::SleepLock lock(&controller, bus);
    ASSERT_TRUE(lock.start());
    ASSERT_TRUE(waitFor([&] { return lock.holdsInhibitor(); }));
    ASSERT_EQ(logind.lastInhibit.size(), 4u);
    EXPECT_EQ(logind.lastInhibit[0], "sleep");
    EXPECT_EQ(logind.lastInhibit[3], "delay");
    EXPECT_TRUE(logind.held());

    logind.prepareForSleep(true);
    EXPECT_TRUE(waitFor([&] { return controller.state() == session::SessionState::Locking; }));
    controller.notifyOutputPresented("one");
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_TRUE(lock.holdsInhibitor());
    EXPECT_TRUE(logind.held());
    controller.notifyOutputPresented("two");
    EXPECT_EQ(controller.state(), session::SessionState::Locked);
    EXPECT_FALSE(lock.holdsInhibitor());
    EXPECT_TRUE(waitFor([&] { return !logind.held(); }));

    const size_t inhibits = logind.readEnds.size();
    logind.prepareForSleep(false);
    EXPECT_TRUE(waitFor([&] { return lock.holdsInhibitor(); }));
    EXPECT_EQ(logind.readEnds.size(), inhibits + 1);
    EXPECT_TRUE(logind.held());
}

TEST_F(SleepLockTest, AnUnlockInProgressIsCancelledBeforeSleeping)
{
    ASSERT_TRUE(logind.isValid());
    scene::Node root;
    session::SecureContainer secure(&root);
    session::SessionController controller(&secure);
    controller.setOutputs({{"one", base::Rect(0, 0, 800, 600)}});
    session::SleepLock lock(&controller, bus);
    ASSERT_TRUE(lock.start());
    ASSERT_TRUE(waitFor([&] { return lock.holdsInhibitor(); }));
    StateRecorder recorder(&controller);
    EXPECT_TRUE(controller.requestLock());
    controller.notifyOutputPresented("one");
    EXPECT_TRUE(controller.requestUnlock());
    EXPECT_EQ(controller.state(), session::SessionState::Unlocking);

    logind.prepareForSleep(true);
    EXPECT_TRUE(waitFor([&] { return controller.state() == session::SessionState::Locking; }));
    EXPECT_TRUE(lock.holdsInhibitor());
    controller.notifyOutputPresented("one");
    EXPECT_EQ(controller.state(), session::SessionState::Locked);
    EXPECT_TRUE(waitFor([&] { return !logind.held(); }));
    EXPECT_EQ(std::count(recorder.states.begin(), recorder.states.end(),
                         session::SessionState::Active), 1);
    logind.prepareForSleep(false);
    EXPECT_TRUE(waitFor([&] { return lock.holdsInhibitor(); }));
}

TEST_F(SleepLockTest, SleepWaitsWhileTheDisplayLayoutIsRebuilt)
{
    ASSERT_TRUE(logind.isValid());
    scene::Node root;
    session::SecureContainer secure(&root);
    session::SessionController controller(&secure);
    controller.setOutputs({{"one", base::Rect(0, 0, 800, 600)}});
    session::SleepLock lock(&controller, bus);
    ASSERT_TRUE(lock.start());
    ASSERT_TRUE(waitFor([&] { return lock.holdsInhibitor(); }));

    logind.prepareForSleep(true);
    EXPECT_TRUE(waitFor([&] { return controller.state() == session::SessionState::Locking; }));
    controller.setOutputs({});
    controller.notifyFramePresented();
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_EQ(controller.state(), session::SessionState::Locking);
    EXPECT_TRUE(lock.holdsInhibitor());
    EXPECT_TRUE(logind.held());

    controller.setOutputs({{"one", base::Rect(0, 0, 800, 600)}});
    EXPECT_EQ(controller.state(), session::SessionState::Locking);
    controller.notifyOutputPresented("one");
    EXPECT_EQ(controller.state(), session::SessionState::Locked);
    EXPECT_TRUE(waitFor([&] { return !logind.held(); }));
}

TEST_F(SleepLockTest, AnAlreadyLockedSessionSleepsAtOnce)
{
    ASSERT_TRUE(logind.isValid());
    scene::Node root;
    session::SecureContainer secure(&root);
    session::SessionController controller(&secure);
    controller.setOutputs({{"one", base::Rect(0, 0, 800, 600)}});
    session::SleepLock lock(&controller, bus);
    ASSERT_TRUE(lock.start());
    ASSERT_TRUE(waitFor([&] { return lock.holdsInhibitor(); }));
    EXPECT_TRUE(controller.requestLock());
    controller.notifyOutputPresented("one");
    EXPECT_EQ(controller.state(), session::SessionState::Locked);

    logind.prepareForSleep(true);
    EXPECT_TRUE(waitFor([&] { return !logind.held(); }));
    EXPECT_FALSE(lock.holdsInhibitor());
    logind.prepareForSleep(false);
    EXPECT_TRUE(waitFor([&] { return lock.holdsInhibitor(); }));
}

TEST_F(SleepLockTest, LockedHintFollowsTheLock)
{
    ASSERT_TRUE(logind.isValid());
    scene::Node root;
    session::SecureContainer secure(&root);
    session::SessionController controller(&secure);
    controller.setOutputs({{"one", base::Rect(0, 0, 800, 600)}});
    session::SleepLock lock(&controller, bus);
    ASSERT_TRUE(lock.start());

    EXPECT_TRUE(controller.requestLock());
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_TRUE(logind.lockedHints.empty());
    controller.notifyOutputPresented("one");
    ASSERT_TRUE(waitFor([&] { return logind.lockedHints.size() == 1; }));
    EXPECT_TRUE(logind.lockedHints[0]);

    EXPECT_TRUE(controller.requestUnlock());
    test::runFor(std::chrono::milliseconds(20));
    EXPECT_EQ(logind.lockedHints.size(), 1u);
    controller.notifyOutputPresented("one");
    ASSERT_TRUE(waitFor([&] { return logind.lockedHints.size() == 2; }));
    EXPECT_FALSE(logind.lockedHints[1]);

    test::runFor(std::chrono::milliseconds(20));
    EXPECT_EQ(logind.lockedHints.size(), 2u);
}

TEST_F(SleepLockTest, SleepMarksSessionSleepingBeforeLocking)
{
    ASSERT_TRUE(logind.isValid());
    scene::Node root;
    session::SecureContainer secure(&root);
    session::SessionController controller(&secure);
    controller.setOutputs({{"one", base::Rect(0, 0, 800, 600)}});

    bool sleepingWhenLocking = false;
    class SleepStateObserver : public session::SessionObserver
    {
    public:
        SleepStateObserver(session::SessionController *c, bool *out)
            : m_controller(c)
            , m_out(out)
        {
            m_controller->addObserver(this);
        }
        ~SleepStateObserver() override { m_controller->removeObserver(this); }
        void onSessionStateChanged(session::SessionState state) override
        {
            if (state == session::SessionState::Locking)
                *m_out = m_controller->isSleeping();
        }
        void onSessionSleepingChanged(bool sleeping) override { events.push_back(sleeping); }
        std::vector<bool> events;

    private:
        session::SessionController *m_controller;
        bool *m_out;
    };

    SleepStateObserver observer(&controller, &sleepingWhenLocking);
    session::SleepLock lock(&controller, bus);
    ASSERT_TRUE(lock.start());
    ASSERT_TRUE(waitFor([&] { return lock.holdsInhibitor(); }));

    logind.prepareForSleep(true);
    ASSERT_TRUE(waitFor([&] { return controller.state() == session::SessionState::Locking; }));
    EXPECT_TRUE(sleepingWhenLocking);
    EXPECT_TRUE(controller.isSleeping());

    controller.notifyOutputPresented("one");
    ASSERT_TRUE(waitFor([&] { return !logind.held(); }));

    logind.prepareForSleep(false);
    ASSERT_TRUE(waitFor([&] { return !controller.isSleeping(); }));
    EXPECT_EQ(observer.events, (std::vector<bool> {true, false}));
}

TEST_F(SleepLockTest, ObserversPrepareBeforeSleepIsAllowed)
{
    class Recorder : public session::SessionObserver
    {
    public:
        void onSessionStateChanged(session::SessionState) override { }
        void onSessionSleepingChanged(bool sleeping) override
        {
            if (sleeping)
                heldWhilePreparing = lock->holdsInhibitor();
        }

        session::SleepLock *lock = nullptr;
        std::optional<bool> heldWhilePreparing;
    };

    ASSERT_TRUE(logind.isValid());
    for (const bool login : {false, true}) {
        scene::Node root;
        session::SecureContainer secure(&root);
        session::SessionController controller(
                &secure, nullptr,
                login ? session::SessionState::Login : session::SessionState::Active);
        controller.setOutputs({{"one", base::Rect(0, 0, 800, 600)}});
        session::SleepLock lock(&controller, bus);
        Recorder recorder;
        recorder.lock = &lock;
        controller.addObserver(&recorder);
        ASSERT_TRUE(lock.start(!login));
        ASSERT_TRUE(waitFor([&] { return lock.holdsInhibitor(); }));
        if (!login) {
            controller.requestLock();
            controller.notifyOutputPresented("one");
        }
        const session::SessionState before = controller.state();

        logind.prepareForSleep(true);
        EXPECT_TRUE(waitFor([&] { return !lock.holdsInhibitor(); }));
        EXPECT_EQ(recorder.heldWhilePreparing, true);
        EXPECT_EQ(controller.state(), before);
        logind.prepareForSleep(false);
        EXPECT_TRUE(waitFor([&] { return lock.holdsInhibitor(); }));
        controller.removeObserver(&recorder);
    }
}


TEST_F(SleepLockTest, InhibitorWaitsForBothSecureLockAndDisplayPreparation)
{
    ASSERT_TRUE(logind.isValid());
    scene::Node root;
    session::SecureContainer secure(&root);
    session::SessionController controller(&secure);
    controller.setOutputs({{"one", base::Rect(0, 0, 800, 600)}});
    session::SleepLock lock(&controller, bus);
    bool ready = false;
    lock.setDisplayPreparationReady([&] { return ready; });
    ASSERT_TRUE(lock.start());
    ASSERT_TRUE(waitFor([&] { return lock.holdsInhibitor(); }));
    logind.prepareForSleep(true);
    ASSERT_TRUE(waitFor([&] { return controller.state() == session::SessionState::Locking; }));
    controller.notifyOutputPresented("one");
    EXPECT_EQ(controller.state(), session::SessionState::Locked);
    EXPECT_TRUE(lock.holdsInhibitor());
    EXPECT_TRUE(logind.held());
    ready = true;
    lock.displayPreparationChanged();
    EXPECT_FALSE(lock.holdsInhibitor());
    EXPECT_TRUE(waitFor([&] { return !logind.held(); }));
}

TEST_F(SleepLockTest, DisplayPreparationDeadlineNeverBypassesSecureLock)
{
    ASSERT_TRUE(logind.isValid());
    scene::Node root;
    session::SecureContainer secure(&root);
    session::SessionController controller(&secure);
    controller.setOutputs({{"one", base::Rect(0, 0, 800, 600)}});
    session::SleepLock lock(&controller, bus);
    lock.setDisplayPreparationReady([] { return false; });
    ASSERT_TRUE(lock.start());
    ASSERT_TRUE(waitFor([&] { return lock.holdsInhibitor(); }));
    logind.prepareForSleep(true);
    ASSERT_TRUE(waitFor([&] { return controller.state() == session::SessionState::Locking; }));
    test::runFor(std::chrono::milliseconds(1100));
    EXPECT_TRUE(lock.holdsInhibitor());
    EXPECT_TRUE(logind.held());
    controller.notifyOutputPresented("one");
    EXPECT_EQ(controller.state(), session::SessionState::Locked);
    EXPECT_FALSE(lock.holdsInhibitor());
    EXPECT_TRUE(waitFor([&] { return !logind.held(); }));
}

TEST_F(SleepLockTest, ReadinessNotificationFromOldSleepCannotReleaseNewInhibitor)
{
    ASSERT_TRUE(logind.isValid());
    scene::Node root;
    session::SecureContainer secure(&root);
    session::SessionController controller(&secure);
    session::SleepLock lock(&controller, bus);
    bool ready = false;
    lock.setDisplayPreparationReady([&] { return ready; });
    ASSERT_TRUE(lock.start(false)); // Login: no lock gate, still prepare display.
    ASSERT_TRUE(waitFor([&] { return lock.holdsInhibitor(); }));

    logind.prepareForSleep(true);
    ASSERT_TRUE(waitFor([&] { return controller.isSleeping(); }));
    EXPECT_TRUE(lock.holdsInhibitor());
    logind.prepareForSleep(false);
    ASSERT_TRUE(waitFor([&] { return !controller.isSleeping(); }));
    // A late notification while awake cannot release our inhibitor.
    ready = true;
    lock.displayPreparationChanged();
    EXPECT_TRUE(lock.holdsInhibitor());

    ready = false;
    logind.prepareForSleep(true);
    ASSERT_TRUE(waitFor([&] { return controller.isSleeping(); }));
    // A completion signal carries no stale boolean proof; the current
    // preparation condition is still false.
    lock.displayPreparationChanged();
    EXPECT_TRUE(lock.holdsInhibitor());
    ready = true;
    lock.displayPreparationChanged();
    EXPECT_FALSE(lock.holdsInhibitor());
    EXPECT_TRUE(waitFor([&] { return !logind.held(); }));
}
