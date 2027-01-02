// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <filesystem>
#include <vector>

#include <gtest/gtest.h>

#include "base/settings.h"
#include "loop_test_util.h"
#include "shell/common/file_thread.h"
#include "shell/dock/dock_folders.h"
#include "temporary_directory.h"

using namespace cutefish;
using shell::DockFolder;
using shell::DockFolders;
using shell::FolderEntry;
using shell::FolderOrder;

namespace {

class DockFoldersTest : public testing::Test
{
protected:
    void SetUp() override
    {
        folder = directory.filePath("Things");
        directory.write("Things/b.txt", "b");
        directory.write("Things/a.png", "a");
        directory.write("Things/.hidden", "h");
        std::filesystem::create_directories(folder + "/sub");
    }

    void TearDown() override
    {
        folders.reset();
        shell::waitForFileThread();
    }

    void start(const std::string &settings)
    {
        directory.write("shell.conf", settings);
        folders = std::make_unique<DockFolders>(directory.filePath("shell.conf"));
        ASSERT_TRUE(test::runUntil([this] { return folders->isLoaded(); }));
    }

    bool listed(int row)
    {
        return test::runUntil([this, row] { return folders->count() > row && folders->at(row).listed; });
    }

    static std::vector<std::string> names(const DockFolder &folder)
    {
        std::vector<std::string> list;
        for (const FolderEntry &entry : folder.entries)
            list.push_back(entry.name);
        return list;
    }

    std::vector<std::string> saved(const char *key)
    {
        shell::waitForFileThread();
        return base::Settings(directory.filePath("shell.conf")).stringListValue(key);
    }

    test::TemporaryDirectory directory;
    std::string folder;
    std::unique_ptr<DockFolders> folders;
};

FolderEntry entry(const std::string &name, double added, double modified, double created, const std::string &icon,
                  bool directory = false)
{
    FolderEntry result;
    result.name = name;
    result.added = added;
    result.modified = modified;
    result.created = created;
    result.iconName = icon;
    result.directory = directory;
    return result;
}

} // namespace

TEST(FolderListingTest, SortsByNameDatesAndKind)
{
    std::vector<FolderEntry> entries = {
            entry("gamma.txt", 3, 1, 2, "text-plain"),
            entry("Beta.txt", 1, 3, 3, "text-plain"),
            entry("alpha.png", 2, 2, 1, "image-png"),
            entry("zeta", 0, 0, 0, "folder", true),
    };
    const auto names = [&entries] {
        std::vector<std::string> list;
        for (const FolderEntry &item : entries)
            list.push_back(item.name);
        return list;
    };

    shell::sortFolder(entries, FolderOrder::Name);
    EXPECT_EQ(names(), (std::vector<std::string> {"alpha.png", "Beta.txt", "gamma.txt", "zeta"}));
    shell::sortFolder(entries, FolderOrder::DateAdded);
    EXPECT_EQ(names(), (std::vector<std::string> {"gamma.txt", "alpha.png", "Beta.txt", "zeta"}));
    shell::sortFolder(entries, FolderOrder::DateModified);
    EXPECT_EQ(names(), (std::vector<std::string> {"Beta.txt", "alpha.png", "gamma.txt", "zeta"}));
    shell::sortFolder(entries, FolderOrder::DateCreated);
    EXPECT_EQ(names(), (std::vector<std::string> {"Beta.txt", "gamma.txt", "alpha.png", "zeta"}));
    shell::sortFolder(entries, FolderOrder::Kind);
    EXPECT_EQ(names(), (std::vector<std::string> {"zeta", "alpha.png", "Beta.txt", "gamma.txt"}));
}

TEST(FolderListingTest, OptionsSurviveTheirText)
{
    DockFolder folder;
    folder.display = DockFolder::Display::Folder;
    folder.view = DockFolder::View::List;
    folder.order = FolderOrder::DateModified;
    EXPECT_EQ("folder:list:modified", DockFolders::encodeOptions(folder));

    DockFolder read;
    DockFolders::decodeOptions("folder:list:modified", read);
    EXPECT_EQ(DockFolder::Display::Folder, read.display);
    EXPECT_EQ(DockFolder::View::List, read.view);
    EXPECT_EQ(FolderOrder::DateModified, read.order);

    DockFolder unknown;
    DockFolders::decodeOptions("pile:carousel", unknown);
    EXPECT_EQ(DockFolder::Display::Stack, unknown.display);
    EXPECT_EQ(DockFolder::View::Automatic, unknown.view);
    EXPECT_EQ(FolderOrder::Name, unknown.order);
}

TEST(FolderListingTest, AutomaticFansAFewAndGridsMany)
{
    DockFolder folder;
    folder.entries.resize(DockFolders::kFanLimit);
    EXPECT_EQ(DockFolder::View::Fan, DockFolders::shownView(folder, true));
    EXPECT_EQ(DockFolder::View::Grid, DockFolders::shownView(folder, false));
    folder.entries.resize(DockFolders::kFanLimit + 1);
    EXPECT_EQ(DockFolder::View::Grid, DockFolders::shownView(folder, true));
    folder.view = DockFolder::View::Fan;
    EXPECT_EQ(DockFolder::View::Fan, DockFolders::shownView(folder, true));
    EXPECT_EQ(DockFolder::View::Grid, DockFolders::shownView(folder, false));
    folder.view = DockFolder::View::List;
    EXPECT_EQ(DockFolder::View::List, DockFolders::shownView(folder, false));
    folder.entries.clear();
    folder.view = DockFolder::View::Fan;
    EXPECT_EQ(DockFolder::View::Grid, DockFolders::shownView(folder, true));
}

TEST_F(DockFoldersTest, ReadsTheSavedFoldersAndWhatIsInThem)
{
    start("[Dock]\nFolders=" + folder + "\nFolderOptions=folder:grid:name\n");
    ASSERT_EQ(1, folders->count());
    ASSERT_TRUE(listed(0));
    const DockFolder &things = folders->at(0);
    EXPECT_EQ("Things", things.name);
    EXPECT_EQ("folder", things.iconName);
    EXPECT_EQ(DockFolder::Display::Folder, things.display);
    EXPECT_EQ(DockFolder::View::Grid, things.view);
    EXPECT_FALSE(things.missing);
    EXPECT_EQ(names(things), (std::vector<std::string> {"a.png", "b.txt", "sub"}));
    EXPECT_TRUE(things.entries[2].directory);
    EXPECT_EQ("folder", things.entries[2].iconName);
    EXPECT_FALSE(things.entries[0].directory);
}

TEST_F(DockFoldersTest, AnEmptyListStaysEmpty)
{
    start("[Dock]\nFolders=@Invalid()\n");
    EXPECT_EQ(0, folders->count());
}

TEST_F(DockFoldersTest, FollowsTheFolderAsItChanges)
{
    start("[Dock]\nFolders=" + folder + "\n");
    ASSERT_TRUE(listed(0));
    std::vector<std::string> added;
    const base::Subscription subscription =
            folders->entryAdded.connect([&added](const std::string &path) { added.push_back(path); });

    directory.write("Things/c.txt", "c");
    ASSERT_TRUE(test::runUntil([this] { return folders->at(0).entries.size() == 4; }));
    EXPECT_EQ(added, (std::vector<std::string> {folder}));

    std::filesystem::remove(folder + "/a.png");
    ASSERT_TRUE(test::runUntil([this] { return folders->at(0).entries.size() == 3; }));
    EXPECT_EQ(names(folders->at(0)), (std::vector<std::string> {"b.txt", "c.txt", "sub"}));
    EXPECT_EQ(1u, added.size());

    std::filesystem::remove_all(folder);
    ASSERT_TRUE(test::runUntil([this] { return folders->at(0).missing; }));
    EXPECT_TRUE(folders->at(0).entries.empty());

    directory.write("Things/back.txt", "b");
    ASSERT_TRUE(test::runUntil([this] { return !folders->at(0).missing && folders->at(0).entries.size() == 1; }));
}

TEST(FolderListingTest, AnEntryWithoutAnIconOfItsOwnTakesThePlainOne)
{
    FolderEntry file;
    file.iconName = "application-x-no-such-kind-anywhere";
    FolderEntry directory = file;
    directory.directory = true;
    std::vector<FolderEntry> entries {file, directory};
    resolveFolderIcons(entries);
    EXPECT_EQ("unknown", entries[0].iconName);
    EXPECT_EQ("folder", entries[1].iconName);
}

TEST(FolderListingTest, AFolderTakesNeitherItselfNorWhatIsInItAlready)
{
    EXPECT_EQ(shell::DockFolders::takenBy("/a/b", {"/a/b/", "/a/b/in.txt", "/a", "/a/bc", "/a/b/c/deep.txt", "/x.txt"}),
              (std::vector<std::string> {"/a/bc", "/a/b/c/deep.txt", "/x.txt"}));
}

TEST_F(DockFoldersTest, AFileIsKeptByItselfAndTakesNoFiles)
{
    start("[Dock]\nFolders=@Invalid()\n");
    directory.write("Things/notes.txt", "n");
    const std::string file = folder + "/notes.txt";
    EXPECT_TRUE(folders->add(folder));
    EXPECT_TRUE(folders->add(file));
    ASSERT_TRUE(test::runUntil([this] { return folders->at(0).listed && folders->at(1).listed; }));
    EXPECT_FALSE(folders->at(0).file);
    EXPECT_TRUE(folders->takesFiles(folder));
    EXPECT_TRUE(folders->at(1).file);
    EXPECT_FALSE(folders->at(1).missing);
    EXPECT_EQ("notes.txt", folders->at(1).name);
    EXPECT_EQ(file, folders->at(1).self.path);
    EXPECT_TRUE(folders->at(1).entries.empty());
    EXPECT_FALSE(folders->takesFiles(file));
    EXPECT_EQ(saved("Dock/Folders"), (std::vector<std::string> {folder, file}));

    std::filesystem::remove(file);
    ASSERT_TRUE(test::runUntil([this] { return folders->at(1).missing; }));
    EXPECT_TRUE(folders->at(1).file);
}

TEST_F(DockFoldersTest, KeepsNoMoreThanTheMost)
{
    start("[Dock]\nFolders=@Invalid()\n");
    const auto path = [this](int i) { return directory.filePath("kept " + std::to_string(i)); };
    for (int i = 0; i < DockFolders::kMost - 1; ++i)
        EXPECT_TRUE(folders->add(path(i)));
    EXPECT_TRUE(folders->canAdd({path(100)}));
    EXPECT_FALSE(folders->canAdd({path(100), path(101)}));
    EXPECT_FALSE(folders->canAdd({path(0)}));
    EXPECT_TRUE(folders->add(path(100)));
    EXPECT_FALSE(folders->canAdd({path(101)}));
    EXPECT_FALSE(folders->add(path(101)));
    EXPECT_EQ(DockFolders::kMost, folders->count());
}

TEST_F(DockFoldersTest, AddsMovesChangesAndRemovesAndSavesEachTime)
{
    start("[Dock]\nFolders=@Invalid()\n");
    const std::string other = directory.filePath("Other");
    std::filesystem::create_directories(other);

    EXPECT_TRUE(folders->add(folder + "/"));
    EXPECT_FALSE(folders->add(folder));
    EXPECT_TRUE(folders->add(other, 0));
    ASSERT_EQ(2, folders->count());
    EXPECT_EQ(other, folders->at(0).path);
    EXPECT_EQ(folder, folders->at(1).path);
    EXPECT_EQ(saved("Dock/Folders"), (std::vector<std::string> {other, folder}));

    folders->move(0, 1);
    EXPECT_EQ(folder, folders->at(0).path);
    folders->setView(folder, DockFolder::View::List);
    folders->setDisplay(folder, DockFolder::Display::Folder);
    folders->setOrder(folder, FolderOrder::Kind);
    EXPECT_EQ(saved("Dock/Folders"), (std::vector<std::string> {folder, other}));
    EXPECT_EQ(saved("Dock/FolderOptions"),
              (std::vector<std::string> {"folder:list:kind", "stack:automatic:name"}));

    ASSERT_TRUE(listed(0));
    EXPECT_EQ(names(folders->at(0)), (std::vector<std::string> {"sub", "a.png", "b.txt"}));

    folders->remove(folder);
    ASSERT_EQ(1, folders->count());
    EXPECT_EQ(-1, folders->indexOf(folder));
    EXPECT_EQ(saved("Dock/Folders"), (std::vector<std::string> {other}));
}
