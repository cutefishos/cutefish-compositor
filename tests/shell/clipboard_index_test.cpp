// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <filesystem>
#include <string>
#include <sys/stat.h>

#include <gtest/gtest.h>

#include "base/file.h"
#include "base/json.h"
#include "loop_test_util.h"
#include "shell/clipboard/clipboard_store.h"
#include "shell/common/file_thread.h"
#include "temporary_directory.h"

using namespace cutefish;

TEST(ClipboardIndex, StoreDestructionDrainsTheIndexAndKeepsUnicodeAndPrivateModes)
{
    test::TemporaryDirectory directory;
    const std::string path = directory.filePath("history");
    const std::string fish = "\xf0\x9f\x90\xa0"; // Two UTF-16 units.
    const std::string preview = std::string(shell::ClipboardStore::kIndexedTextLength - 2, 'a') + fish;
    const shell::ClipboardPayload payload {{"text/plain", preview + " body tail"}};
    const std::string key = shell::ClipboardStore::keyFor(payload);
    {
        shell::ClipboardStore store(path);
        ASSERT_TRUE(test::runUntil([&] { return store.isLoaded(); }));
        ASSERT_TRUE(store.add(payload, 42));
        ASSERT_TRUE(test::runUntil([&] { return !store.entries().empty(); }));
        // No explicit synchronization between observing the entry and destruction.
    }
    struct stat mode {};
    ASSERT_EQ(stat((path + "/index.json").c_str(), &mode), 0);
    EXPECT_EQ(mode.st_mode & 0777, 0600u);
    ASSERT_EQ(stat(path.c_str(), &mode), 0);
    EXPECT_EQ(mode.st_mode & 0777, 0700u);
    shell::ClipboardStore reopened(path);
    ASSERT_TRUE(test::runUntil([&] { return reopened.isLoaded(); }));
    ASSERT_EQ(reopened.entries().size(), 1u);
    EXPECT_EQ(reopened.entries()[0].text, preview);
    EXPECT_EQ(reopened.entries()[0].copied, 42);
    EXPECT_EQ(shell::ClipboardStore::readBody(reopened.bodyPath(key)), payload);
}

TEST(ClipboardIndex, OrderedSnapshotsDoNotRestoreRemovedEntries)
{
    test::TemporaryDirectory directory;
    const std::string path = directory.filePath("history");
    const shell::ClipboardPayload first {{"text/plain", "first"}};
    const shell::ClipboardPayload second {{"text/plain", "second"}};
    {
        shell::ClipboardStore store(path);
        ASSERT_TRUE(test::runUntil([&] { return store.isLoaded(); }));
        ASSERT_TRUE(store.add(first));
        ASSERT_TRUE(test::runUntil([&] { return store.entries().size() == 1; }));
        ASSERT_TRUE(store.add(second));
        ASSERT_TRUE(test::runUntil([&] { return store.entries().size() == 2; }));
        store.moveToTop(shell::ClipboardStore::keyFor(first));
        store.remove(shell::ClipboardStore::keyFor(second));
    }
    shell::ClipboardStore reopened(path);
    ASSERT_TRUE(test::runUntil([&] { return reopened.isLoaded(); }));
    ASSERT_EQ(reopened.entries().size(), 1u);
    EXPECT_EQ(reopened.entries()[0].key, shell::ClipboardStore::keyFor(first));
    EXPECT_FALSE(std::filesystem::exists(reopened.bodyPath(shell::ClipboardStore::keyFor(second))));
}

TEST(ClipboardIndex, FailedAtomicIndexWriteDoesNotLoseTheBodyOrPoisonLaterSnapshots)
{
    test::TemporaryDirectory directory;
    const std::string path = directory.filePath("history");
    const std::string index = path + "/index.json";
    shell::ClipboardStore store(path);
    ASSERT_TRUE(test::runUntil([&] { return store.isLoaded(); }));
    // A directory cannot be replaced by the worker's atomic rename.
    ASSERT_TRUE(std::filesystem::create_directories(index));
    const shell::ClipboardPayload payload {{"text/plain", "preserve this"}};
    ASSERT_TRUE(store.add(payload));
    ASSERT_TRUE(test::runUntil([&] { return store.entries().size() == 1; }));
    shell::waitForFileThread();
    EXPECT_TRUE(std::filesystem::is_directory(index));
    EXPECT_EQ(shell::ClipboardStore::readBody(store.bodyPath(shell::ClipboardStore::keyFor(payload))), payload);
    ASSERT_TRUE(std::filesystem::remove(index));
    ASSERT_TRUE(store.add({{"text/plain", "next"}}));
    ASSERT_TRUE(test::runUntil([&] { return store.entries().size() == 2; }));
    shell::waitForFileThread();
    const auto records = base::json::Value::parse(base::file::read(index).value_or(""));
    ASSERT_TRUE(records && records->isArray());
    ASSERT_EQ(records->size(), 2u);
    EXPECT_EQ((*records)[1]["text"].toString(), "preserve this");
}
