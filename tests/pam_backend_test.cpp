// SPDX-FileCopyrightText: 2026 Reion Wong <reionwong@gmail.com>
// SPDX-License-Identifier: BSD-3-Clause

#include "auth/auth_helper_status.h"
#include "auth/pam_backend.h"
#include "fake_logind.h"
#include "loop_test_util.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include <gtest/gtest.h>

using namespace cutefish;

namespace {

class ReaderBackend : public auth::PamBackend
{
public:
    bool fingerprintAvailable(const std::string &) const override { return true; }
};

class PamBackendTest : public testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        // The backend reaches logind on the system bus.
        setenv("DBUS_SYSTEM_BUS_ADDRESS", getenv("DBUS_SESSION_BUS_ADDRESS"), 1);
    }

    void SetUp() override
    {
        ASSERT_TRUE(logind.isValid());
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);
        std::ofstream(CUTEFISH_AUTH_HELPER) << "#!/bin/sh\n"
                                               "cd \"${0%/*}\" || exit 9\n"
                                               "echo started >> starts\n"
                                               "while [ ! -e status ]; do sleep 0.02; done\n"
                                               "read -r code < status\n"
                                               "rm status\n"
                                               "exit \"$code\"\n";
        std::filesystem::permissions(CUTEFISH_AUTH_HELPER, std::filesystem::perms::owner_all);
        backend.emplace();
        matched = backend->fingerprintSucceeded.connect([this] { ++matches; });
        woke = backend->systemWoke.connect([this] {
            ++wakes;
            backend->startFingerprint("tester");
        });
        backend->startFingerprint("tester");
        ASSERT_TRUE(waitForStarts(1));
    }

    int starts() const
    {
        std::ifstream file(directory / "starts");
        int count = 0;
        for (std::string line; std::getline(file, line);)
            ++count;
        return count;
    }

    bool waitForStarts(int count)
    {
        return test::runUntil([&] { return starts() == count; });
    }

    // Makes the running helper exit, and waits until it has.
    void finish(int code)
    {
        std::ofstream(directory / "status.new") << code << "\n";
        std::filesystem::rename(directory / "status.new", directory / "status");
        ASSERT_TRUE(test::runUntil([&] { return !std::filesystem::exists(directory / "status"); }));
        test::runFor(std::chrono::milliseconds(100));
    }

    void sleep()
    {
        logind.prepareForSleep(true);
        test::runFor(std::chrono::milliseconds(100));
    }

    void wake()
    {
        const int before = wakes;
        logind.prepareForSleep(false);
        ASSERT_TRUE(test::runUntil([&] { return wakes > before; }));
    }

    const std::filesystem::path directory =
            std::filesystem::path(CUTEFISH_AUTH_HELPER).parent_path();
    test::FakeLogind logind;
    std::optional<ReaderBackend> backend;
    base::Subscription matched;
    base::Subscription woke;
    int matches = 0;
    int wakes = 0;
};

} // namespace

TEST_F(PamBackendTest, AnAttemptOutlivesSleepAndItsMatchCounts)
{
    sleep();
    wake();
    test::runFor(std::chrono::milliseconds(1100));
    EXPECT_EQ(starts(), 1);
    finish(auth::Authenticated);
    EXPECT_EQ(matches, 1);
}

TEST_F(PamBackendTest, AMatchDeliveredRightAfterWakingIsAskedForAgain)
{
    sleep();
    wake();
    finish(auth::Authenticated);
    EXPECT_EQ(matches, 0);
    ASSERT_TRUE(waitForStarts(2));
    finish(auth::Authenticated);
    EXPECT_EQ(matches, 1);
}

TEST_F(PamBackendTest, AnAttemptCutShortBySleepIsRetriedSoon)
{
    sleep();
    wake();
    // Silent, as when there is no reader.
    finish(auth::Rejected);
    EXPECT_TRUE(waitForStarts(2));
}

TEST_F(PamBackendTest, NothingStartsWhileSleeping)
{
    sleep();
    finish(auth::FingerprintNoMatch);
    test::runFor(std::chrono::milliseconds(700));
    EXPECT_EQ(starts(), 1);
    wake();
    EXPECT_TRUE(waitForStarts(2));
}
