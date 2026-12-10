// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>
#include <filesystem>

#include "temporary_directory.h"
#include "xwayland/runtime_directory.h"

using namespace cutefish;
using xwayland::RuntimeDirectory;

TEST(XwaylandRuntimeDirectory, CreatesALockedDirectoryAndRemovesItAfterUse)
{
    test::TemporaryDirectory parent;
    std::string path;
    {
        RuntimeDirectory directory;
        ASSERT_TRUE(directory.create(parent.path()));
        path = directory.path();
        EXPECT_TRUE(std::filesystem::path(path).filename().string().starts_with(RuntimeDirectory::prefix));
        EXPECT_EQ(std::filesystem::status(path).permissions(), std::filesystem::perms::owner_all);
    }
    EXPECT_FALSE(std::filesystem::exists(path));
}

TEST(XwaylandRuntimeDirectory, RemovesWhatACrashedCompositorLeftBehind)
{
    test::TemporaryDirectory parent;
    ASSERT_TRUE(parent.write("cutefish-xwayland-crashed/Xauthority", "cookie"));
    ASSERT_TRUE(parent.write("cutefish-session-x11-kept/Xauthority", "cookie"));
    RuntimeDirectory directory;
    ASSERT_TRUE(directory.create(parent.path()));
    EXPECT_FALSE(std::filesystem::exists(parent.filePath("cutefish-xwayland-crashed")));
    EXPECT_TRUE(std::filesystem::exists(parent.filePath("cutefish-session-x11-kept")));
}

TEST(XwaylandRuntimeDirectory, KeepsTheDirectoryOfARunningCompositor)
{
    test::TemporaryDirectory parent;
    RuntimeDirectory running;
    ASSERT_TRUE(running.create(parent.path()));
    ASSERT_TRUE(parent.write(running.path().substr(parent.path().size() + 1) + "/Xauthority", "cookie"));
    RuntimeDirectory next;
    ASSERT_TRUE(next.create(parent.path()));
    EXPECT_TRUE(std::filesystem::exists(running.path() + "/Xauthority"));
    EXPECT_NE(next.path(), running.path());
}

TEST(XwaylandRuntimeDirectory, KeepsADirectoryNotYetLocked)
{
    test::TemporaryDirectory parent;
    ASSERT_TRUE(std::filesystem::create_directory(parent.filePath("cutefish-xwayland-starting")));
    RuntimeDirectory directory;
    ASSERT_TRUE(directory.create(parent.path()));
    EXPECT_TRUE(std::filesystem::exists(parent.filePath("cutefish-xwayland-starting")));
}
