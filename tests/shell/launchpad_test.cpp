// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "base/file.h"
#include "base/settings.h"
#include "base/strings.h"
#include "dbus_test_client.h"
#include "loop_test_util.h"
#include "shell/common/app_launcher.h"
#include "shell/common/file_thread.h"
#include "shell/common/task_manager.h"
#include "shell/dock/dock.h"
#include "shell/launchpad/launchpad.h"
#include "shell_test_util.h"
#include "temporary_directory.h"

using namespace cutefish;
namespace dbus = base::dbus;

namespace {

class LaunchpadTest : public testing::Test
{
protected:
    LaunchpadTest()
    {
        applications.addSimple("zeta", "Zeta");
        applications.addSimple("alpha", "Alpha", "", "GenericName=Web Browser\n");
        applications.addSimple("mid", "Middle", "", "Comment=\xc3\x89" "cran\n");
        applications.addSimple("console", "Console", "", "Terminal=true\n");
    }

    void start(const std::string &settings = {})
    {
        if (!settings.empty())
            directory.write("shell.conf", settings);
        launchpad = std::make_unique<shell::Launchpad>(dbus::Connection::session(core::mainLoop()), tasks, starter,
                                                       nullptr, directory.filePath("shell.conf"));
    }

    shell::LaunchpadModel &model() { return launchpad->applications(); }

    std::vector<std::string> ids()
    {
        std::vector<std::string> list;
        for (const auto &item : model().rows())
            list.push_back(item.id);
        return list;
    }

    test::TemporaryDirectory directory;
    test::FakeApplications applications;
    test::FakeTaskWindows windows;
    shell::TaskManager tasks{windows, applications, [](int64_t) { return shell::ProcessCommand(); }};
    shell::ApplicationLauncher starter{nullptr};
    std::unique_ptr<shell::Launchpad> launchpad;
};

} // namespace

TEST_F(LaunchpadTest, SortsTheFirstListAndKeepsTheUsersOrderAfter)
{
    start();
    applications.scan();
    ASSERT_TRUE(test::runUntil([&] { return model().count() == 3; }));
    EXPECT_EQ(ids(), (std::vector<std::string>{"alpha", "mid", "zeta"}));
    EXPECT_FALSE(model().rows()[0].newInstalled);

    model().move(2, 0);
    EXPECT_EQ(ids(), (std::vector<std::string>{"zeta", "alpha", "mid"}));
    model().save();
    shell::waitForFileThread();

    const base::Settings settings(directory.filePath("shell.conf"));
    EXPECT_EQ(settings.stringListValue("Launchpad/order"), (std::vector<std::string>{"zeta", "alpha", "mid"}));
    EXPECT_TRUE(settings.contains("Launchpad/newAppIds"));

    applications.addSimple("beta", "Beta");
    applications.scan();
    EXPECT_EQ(ids(), (std::vector<std::string>{"zeta", "alpha", "mid", "beta"}));
    EXPECT_TRUE(model().rows()[3].newInstalled);
    model().clearNewInstalled({"beta"});
    EXPECT_FALSE(model().rows()[3].newInstalled);
}

TEST_F(LaunchpadTest, ReadsTheStoredOrder)
{
    start("[Launchpad]\norder=zeta, gone, mid\nnewAppIds=mid\n");
    applications.scan();
    ASSERT_TRUE(test::runUntil([&] { return model().count() == 3; }));
    EXPECT_EQ(ids(), (std::vector<std::string>{"zeta", "mid", "alpha"}));
    EXPECT_TRUE(model().rows()[1].newInstalled);
    EXPECT_TRUE(model().rows()[2].newInstalled);
    EXPECT_EQ(model().rows()[2].name, "Alpha");
}

TEST_F(LaunchpadTest, AnUnknownListIsAFirstStart)
{
    start("[Launchpad]\nlist=@ByteArray(\\0\\0\\0\\x1)\n");
    applications.scan();
    ASSERT_TRUE(test::runUntil([&] { return model().count() == 3; }));
    EXPECT_EQ(ids(), (std::vector<std::string>{"alpha", "mid", "zeta"}));
    EXPECT_FALSE(model().rows()[0].newInstalled);
}

TEST_F(LaunchpadTest, SearchesNamesCommentsAndIds)
{
    start();
    applications.scan();
    ASSERT_TRUE(test::runUntil([&] { return model().count() == 3; }));
    model().search("  browser ");
    EXPECT_EQ(ids(), (std::vector<std::string>{"alpha"}));
    model().search("\xc3\xa9" "c");
    EXPECT_EQ(ids(), (std::vector<std::string>{"mid"}));
    model().move(0, 1);
    model().search("");
    EXPECT_EQ(ids(), (std::vector<std::string>{"alpha", "mid", "zeta"}));
}

TEST_F(LaunchpadTest, FoldersHoldApplicationsAndAreSaved)
{
    start();
    applications.scan();
    ASSERT_TRUE(test::runUntil([&] { return model().count() == 3; }));
    const auto children = [this](const std::string &folder) {
        std::vector<std::string> list;
        if (const shell::LaunchpadItem *item = model().item(folder)) {
            for (const auto &child : item->children)
                list.push_back(child.id);
        }
        return list;
    };

    const std::string folder = model().merge("zeta", "alpha", "Work");
    EXPECT_EQ(folder, "folder:1");
    EXPECT_EQ(ids(), (std::vector<std::string>{"folder:1", "mid"}));
    EXPECT_EQ(children(folder), (std::vector<std::string>{"alpha", "zeta"}));
    EXPECT_EQ(model().item(folder)->name, "Work");
    EXPECT_EQ(model().folderOf("zeta"), folder);
    EXPECT_EQ(model().findById("zeta"), -1);
    EXPECT_EQ(model().merge(folder, "mid", "Other"), "");
    EXPECT_EQ(model().merge("zeta", folder, {}), "");
    EXPECT_EQ(children(folder), (std::vector<std::string>{"alpha", "zeta"}));

    model().search("zeta");
    EXPECT_EQ(ids(), (std::vector<std::string>{"zeta"}));
    model().search("");

    model().renameFolder(folder, "Games");
    model().moveInFolder(folder, 1, 0);
    EXPECT_EQ(children(folder), (std::vector<std::string>{"zeta", "alpha"}));
    model().save();
    shell::waitForFileThread();
    {
        const base::Settings settings(directory.filePath("shell.conf"));
        EXPECT_EQ(settings.stringListValue("Launchpad/order"), (std::vector<std::string>{"folder:1", "mid"}));
        EXPECT_EQ(settings.stringValue("Launchpad/Folder1/name"), "Games");
        EXPECT_EQ(settings.stringListValue("Launchpad/Folder1/apps"), (std::vector<std::string>{"zeta", "alpha"}));
    }

    launchpad.reset();
    start();
    applications.scan();
    ASSERT_TRUE(test::runUntil([&] { return model().count() == 2; }));
    EXPECT_EQ(ids(), (std::vector<std::string>{"folder:1", "mid"}));
    EXPECT_EQ(children("folder:1"), (std::vector<std::string>{"zeta", "alpha"}));
    EXPECT_EQ(model().item("folder:1")->name, "Games");
    EXPECT_EQ(model().rows()[0].children[0].name, "Zeta");
}

TEST_F(LaunchpadTest, AFolderLeftWithOneApplicationGivesWayToIt)
{
    start("[Launchpad]\norder=folder:4, mid\nFolder4/name=Tools\nFolder4/apps=alpha, gone, zeta\n");
    applications.scan();
    ASSERT_TRUE(test::runUntil([&] { return model().count() == 2; }));
    ASSERT_EQ(model().item("folder:4")->children.size(), 2u);

    model().removeFromFolder("alpha");
    EXPECT_EQ(ids(), (std::vector<std::string>{"zeta", "alpha", "mid"}));
    EXPECT_EQ(model().item("folder:4"), nullptr);

    EXPECT_EQ(model().createFolder("alpha", "Folder"), "folder:1");
    model().merge("mid", "folder:1", {});
    EXPECT_EQ(ids(), (std::vector<std::string>{"zeta", "folder:1"}));
    EXPECT_EQ(model().merge("zeta", "folder:1", {}), "folder:1");
    EXPECT_EQ(model().createFolder("folder:1", "Inner"), "");
    model().ungroupFolder("folder:1");
    EXPECT_EQ(ids(), (std::vector<std::string>{"alpha", "mid", "zeta"}));

    model().merge("zeta", "mid", "Pair");
    EXPECT_EQ(ids(), (std::vector<std::string>{"alpha", "folder:1"}));
    applications.remove("zeta");
    applications.scan();
    EXPECT_EQ(ids(), (std::vector<std::string>{"alpha", "folder:1"}));
    ASSERT_EQ(model().item("folder:1")->children.size(), 1u);
    model().save();
    shell::waitForFileThread();
    launchpad.reset();
    start();
    applications.scan();
    ASSERT_TRUE(test::runUntil([&] { return model().count() == 2; }));
    EXPECT_EQ(ids(), (std::vector<std::string>{"alpha", "mid"}));
}

TEST_F(LaunchpadTest, AnEntryGoneForAMomentKeepsItsPlace)
{
    applications.addSimple("beta", "Beta");
    applications.addSimple("gamma", "Gamma");
    start("[Launchpad]\norder=zeta, folder:1, mid, folder:2\nFolder1/name=Games\nFolder1/apps=alpha, beta\n"
          "Folder2/name=Tools\nFolder2/apps=gamma\n");
    applications.scan();
    ASSERT_TRUE(test::runUntil([&] { return model().count() == 4; }));
    const auto children = [this](const std::string &folder) {
        std::vector<std::string> list;
        if (const shell::LaunchpadItem *item = model().item(folder)) {
            for (const auto &child : item->children)
                list.push_back(child.id);
        }
        return list;
    };

    applications.remove("alpha");
    applications.remove("zeta");
    applications.remove("gamma");
    applications.scan();
    EXPECT_EQ(ids(), (std::vector<std::string>{"folder:1", "mid"}));
    EXPECT_EQ(children("folder:1"), (std::vector<std::string>{"beta"}));

    model().save();
    shell::waitForFileThread();
    {
        const base::Settings settings(directory.filePath("shell.conf"));
        EXPECT_EQ(settings.stringListValue("Launchpad/order"),
                  (std::vector<std::string>{"zeta", "folder:1", "mid", "folder:2"}));
        EXPECT_EQ(settings.stringListValue("Launchpad/Folder1/apps"), (std::vector<std::string>{"alpha", "beta"}));
        EXPECT_EQ(settings.stringListValue("Launchpad/Folder2/apps"), (std::vector<std::string>{"gamma"}));
    }

    EXPECT_EQ(model().createFolder("mid", "New"), "folder:3");
    model().ungroupFolder("folder:3");

    applications.addSimple("gamma", "Gamma");
    applications.addSimple("zeta", "Zeta");
    applications.scan();
    applications.addSimple("alpha", "Alpha");
    applications.scan();
    EXPECT_EQ(ids(), (std::vector<std::string>{"zeta", "folder:1", "mid", "folder:2"}));
    EXPECT_EQ(children("folder:1"), (std::vector<std::string>{"alpha", "beta"}));
    EXPECT_EQ(children("folder:2"), (std::vector<std::string>{"gamma"}));
    EXPECT_EQ(model().item("folder:2")->name, "Tools");
    for (const shell::LaunchpadItem &item : model().allItems()) {
        EXPECT_FALSE(item.newInstalled) << item.id;
        for (const shell::LaunchpadItem &child : item.children)
            EXPECT_FALSE(child.newInstalled) << child.id;
    }
}

TEST_F(LaunchpadTest, NeighboursGoneTogetherComeBackInOrder)
{
    applications.addSimple("beta", "Beta");
    start("[Launchpad]\norder=alpha, beta, mid, zeta\n");
    applications.scan();
    ASSERT_TRUE(test::runUntil([&] { return model().count() == 4; }));

    applications.remove("beta");
    applications.scan();
    applications.remove("mid");
    applications.scan();
    EXPECT_EQ(ids(), (std::vector<std::string>{"alpha", "zeta"}));
    model().move(0, 1);
    applications.addSimple("mid", "Middle");
    applications.scan();
    EXPECT_EQ(ids(), (std::vector<std::string>{"zeta", "alpha", "mid"}));
    applications.addSimple("beta", "Beta");
    applications.scan();
    EXPECT_EQ(ids(), (std::vector<std::string>{"zeta", "alpha", "beta", "mid"}));
}

TEST_F(LaunchpadTest, PagesFollowTheList)
{
    start();
    applications.scan();
    ASSERT_TRUE(test::runUntil([&] { return model().count() == 3; }));
    shell::LaunchpadPageModel page(model());
    page.setLimitCount(2);
    EXPECT_EQ(page.count(), 2);
    EXPECT_EQ(page.item(0)->id, "alpha");
    page.setStartIndex(2);
    EXPECT_EQ(page.count(), 1);
    EXPECT_EQ(page.item(0)->id, "zeta");
    EXPECT_EQ(page.sourceRow(0), 2);

    page.setStartIndex(0);
    int moves = 0;
    auto subscription = page.rowMoved.connect([&](int, int) { ++moves; });
    model().move(1, 0);
    EXPECT_EQ(page.item(0)->id, "mid");
    EXPECT_EQ(moves, 1);
}

TEST_F(LaunchpadTest, HandsABundleNothingRunsToTheFileManager)
{
    test::DBusTestClient fileManagerClient;
    std::vector<std::vector<std::string>> opened;
    dbus::Object fileManager(fileManagerClient.connection.get(), "/FileManager", "org.cutefish.FileManager");
    fileManager.addMethod("openFiles", [&opened](const std::vector<std::string> &paths) { opened.push_back(paths); });
    ASSERT_TRUE(fileManager.publish());
    ASSERT_TRUE(fileManagerClient.connection->requestName("org.cutefish.FileManager"));

    const std::string bundle = "/Applications/Editor.app";
    applications.addUnhandledBundle(bundle, "Editor");
    start();
    applications.scan();
    ASSERT_TRUE(test::runUntil([&] { return model().count() == 4; }));
    EXPECT_EQ(ids(), (std::vector<std::string>{"alpha", bundle, "mid", "zeta"}));

    int launched = 0;
    const base::Subscription subscription = model().applicationLaunched.connect([&launched] { ++launched; });
    EXPECT_TRUE(model().launch(bundle));
    EXPECT_EQ(launched, 1);
    ASSERT_TRUE(test::runUntil([&opened] { return !opened.empty(); }));
    EXPECT_EQ(opened, (std::vector<std::vector<std::string>>{{bundle}}));
}

TEST_F(LaunchpadTest, ShowsHidesAndRemembersOpenedApplications)
{
    applications.scan();
    start();
    ASSERT_TRUE(launchpad->registerService());
    int shown = 0;
    launchpad->showWindow = [&] { ++shown; };
    launchpad->hideWindow = [&] { --shown; };

    test::DBusTestClient session;
    session.call("org.cutefish.Launchpad", "/Launchpad", "org.cutefish.Launchpad", "toggle");
    EXPECT_TRUE(launchpad->isShown());
    EXPECT_EQ(shown, 1);
    launchpad->setDragging(true);
    launchpad->deactivated();
    EXPECT_TRUE(launchpad->isShown());
    launchpad->setDragging(false);
    launchpad->deactivated();
    EXPECT_FALSE(launchpad->isShown());

    shell::TaskWindow window;
    window.appId = "zeta";
    windows.add(window);
    EXPECT_EQ(launchpad->takeOpenedApplications(), (std::vector<std::string>{"zeta"}));
    EXPECT_TRUE(launchpad->takeOpenedApplications().empty());
}

class LaunchpadDockTest : public testing::Test
{
protected:
    LaunchpadDockTest()
    {
        applications.addSimple("zeta", "Zeta");
        applications.addSimple("alpha", "Alpha");
        applications.addSimple("mid", "Middle");
    }

    void start(const std::string &pins = {})
    {
        if (!pins.empty())
            directory.write("shell.conf", "[Dock]\nPinned=" + pins + "\n");
        dock = std::make_unique<shell::Dock>(
                nullptr, tasks, starter, directory.filePath("shell.conf"),
                std::make_unique<shell::TrashMonitor>(directory.filePath("mountinfo"),
                                                      directory.filePath("Trash")));
        launchpad = std::make_unique<shell::Launchpad>(nullptr, tasks, starter, dock.get(),
                                                       directory.filePath("shell.conf"));
        applications.scan();
    }

    shell::LaunchpadModel &model() { return launchpad->applications(); }

    std::vector<std::string> ids()
    {
        std::vector<std::string> list;
        for (const auto &item : model().rows())
            list.push_back(item.id);
        return list;
    }

    std::vector<std::string> children(const std::string &folder)
    {
        std::vector<std::string> list;
        if (const shell::LaunchpadItem *item = model().visibleItem(folder)) {
            for (const auto &child : item->children)
                list.push_back(child.id);
        }
        return list;
    }

    test::TemporaryDirectory directory;
    test::FakeApplications applications;
    test::FakeTaskWindows windows;
    shell::TaskManager tasks{windows, applications, [](int64_t) { return shell::ProcessCommand(); }};
    shell::ApplicationLauncher starter{nullptr};
    std::unique_ptr<shell::Dock> dock;
    std::unique_ptr<shell::Launchpad> launchpad;
};

TEST_F(LaunchpadDockTest, PinnedApplicationsAreHiddenAndReturnOnUnpin)
{
    start("zeta");
    ASSERT_TRUE(test::runUntil([&] { return dock->applications().isLoaded() && model().count() == 2; }));
    EXPECT_EQ(ids(), (std::vector<std::string>{"alpha", "mid"}));

    model().search("zeta");
    EXPECT_TRUE(ids().empty());
    model().search("");

    dock->applications().addItem("alpha");
    ASSERT_TRUE(test::runUntil([&] { return model().count() == 1; }));
    EXPECT_EQ(ids(), (std::vector<std::string>{"mid"}));

    dock->applications().removeItem("alpha");
    dock->applications().removeItem("zeta");
    ASSERT_TRUE(test::runUntil([&] { return model().count() == 3; }));
    EXPECT_EQ(ids(), (std::vector<std::string>{"alpha", "mid", "zeta"}));
    shell::waitForFileThread();
}

TEST_F(LaunchpadDockTest, PinnedApplicationsKeepTheirPlaceInFolders)
{
    start();
    ASSERT_TRUE(test::runUntil([&] { return dock->applications().isLoaded() && model().count() == 3; }));
    const std::string folder = model().merge("zeta", "alpha", "Work");
    ASSERT_EQ(folder, "folder:1");
    EXPECT_EQ(ids(), (std::vector<std::string>{"folder:1", "mid"}));
    EXPECT_EQ(children(folder), (std::vector<std::string>{"alpha", "zeta"}));

    dock->applications().addItem("zeta");
    ASSERT_TRUE(test::runUntil([&] { return children(folder) == std::vector<std::string>{"alpha"}; }));
    EXPECT_EQ(ids(), (std::vector<std::string>{"folder:1", "mid"}));
    model().search("zeta");
    EXPECT_TRUE(ids().empty());
    model().search("");

    dock->applications().addItem("alpha");
    ASSERT_TRUE(test::runUntil([&] { return model().count() == 1; }));
    EXPECT_EQ(ids(), (std::vector<std::string>{"mid"}));
    EXPECT_EQ(model().visibleItem(folder), nullptr);

    dock->applications().removeItem("zeta");
    ASSERT_TRUE(test::runUntil([&] { return model().visibleItem(folder) != nullptr; }));
    EXPECT_EQ(ids(), (std::vector<std::string>{"folder:1", "mid"}));
    EXPECT_EQ(children(folder), (std::vector<std::string>{"zeta"}));

    dock->applications().removeItem("alpha");
    ASSERT_TRUE(test::runUntil([&] { return children(folder).size() == 2; }));
    EXPECT_EQ(ids(), (std::vector<std::string>{"folder:1", "mid"}));
    EXPECT_EQ(children(folder), (std::vector<std::string>{"alpha", "zeta"}));
    shell::waitForFileThread();
}

TEST_F(LaunchpadDockTest, ReorderingAroundPinnedApplicationsKeepsTheOrder)
{
    start("alpha");
    ASSERT_TRUE(test::runUntil([&] { return dock->applications().isLoaded() && model().count() == 2; }));
    EXPECT_EQ(ids(), (std::vector<std::string>{"mid", "zeta"}));

    model().move(1, 0);
    EXPECT_EQ(ids(), (std::vector<std::string>{"zeta", "mid"}));

    dock->applications().removeItem("alpha");
    ASSERT_TRUE(test::runUntil([&] { return model().count() == 3; }));
    EXPECT_EQ(ids(), (std::vector<std::string>{"alpha", "zeta", "mid"}));
    shell::waitForFileThread();
}

TEST(LaunchpadSearchTest, MatchesTheQtLauncherOnTheReferenceApplications)
{
    struct App {
        const char *id;
        const char *name;
        const char *genericName;
        const char *comment;
    };
    const App apps[] = {
        {"io.bassi.Amberol", "Amberol", "Music Player", ""},
        {"chromium", "Chromium Web Browser", "Web Browser", "Access the Internet"},
        {"org.gnome.dfeet", "D-Feet", "D-Bus Debugger", "Debug D-Bus applications"},
        {"cutefish-filemanager", "Files", "File Manager", "Browse and manage your files"},
        {"com.mitchellh.ghostty", "Ghostty", "", "A terminal emulator"},
        {"google-chrome", "Google Chrome", "Web Browser", "Access the Internet"},
        {"org.gnome.Loupe", "Image Viewer", "", ""},
        {"libreoffice-startcenter", "LibreOffice", "Office",
         "Launch applications to create text documents, spreadsheets, presentations, drawings, formulas, and "
         "databases, or open recently used documents."},
        {"libreoffice-calc", "LibreOffice Calc", "Spreadsheet",
         "Perform calculations, analyze information and manage lists in spreadsheets."},
        {"libreoffice-draw", "LibreOffice Draw", "Drawing Program", "Create and edit drawings, flow charts and logos."},
        {"libreoffice-impress", "LibreOffice Impress", "Presentation",
         "Create and edit presentations for slideshows, meetings and Web pages."},
        {"libreoffice-math", "LibreOffice Math", "Formula Editor", "Create and edit scientific formulas and equations."},
        {"libreoffice-writer", "LibreOffice Writer", "Word Processor",
         "Create and edit text and graphics in letters, reports, documents and Web pages."},
        {"com.obsproject.Studio", "OBS Studio", "Streaming/Recording Software",
         "Free and Open Source Streaming/Recording Software"},
        {"cutefish-screenshot", "Screenshot", "", "Capture or record the screen, a window or a selected portion"},
        {"cutefish-settings", "Settings", "", ""},
        {"dev.lizardbyte.app.Sunshine", "Sunshine", "", "Self-hosted game stream host for Moonlight"},
        {"cutefish-terminal", "Terminal", "", ""},
        {"org.gnome.TextEditor", "Text Editor", "Text Editor", "View and edit text files"},
        {"vlc", "VLC media player", "Media player", "Read, capture, broadcast your multimedia streams"},
        {"cutefish-system-monitor", "System Monitor", "", "View resource usage and manage running processes"},
        {"cutefish-video-player", "Video Player", "", "Play videos and other media files"},
        {"cutefish-text-editor", "Text Editor", "", "Edit plain text files"},
        {"org.keepassxc.KeePassXC", "KeePassXC", "Password Manager",
         "Community-driven port of the Windows application \xe2\x80\x9cKeePass Password Safe\xe2\x80\x9d"},
        {"cutefish-calendar", "Calendar", "", "Keep track of events and appointments"},
        {"org.gnome.Cheese", "Cheese", "Webcam Booth", "Take photos and videos with your webcam, with fun graphical effects"},
        {"org.gnome.SoundRecorder", "Sound Recorder", "", "Record sound via the microphone and play it back"},
        {"ai.storyteller.photocraft", "PhotoCraft", "Image Editor", "Edit photos and layered PSD documents"},
        {"firefox", "Firefox", "Web Browser", "Fast and private browser"},
    };
    test::TemporaryDirectory directory;
    test::FakeApplications applications;
    std::string order;
    for (const App &app : apps) {
        std::string extra;
        if (*app.genericName)
            extra += std::string("GenericName=") + app.genericName + "\n";
        if (*app.comment)
            extra += std::string("Comment=") + app.comment + "\n";
        applications.addSimple(app.id, app.name, "", extra);
        order += std::string(order.empty() ? "" : ", ") + app.id;
    }
    directory.write("shell.conf", "[Launchpad]\norder=" + order + "\n");
    test::FakeTaskWindows windows;
    shell::TaskManager tasks{windows, applications, [](int64_t) { return shell::ProcessCommand(); }};
    shell::ApplicationLauncher starter{nullptr};
    shell::Launchpad launchpad(nullptr, tasks, starter, nullptr, directory.filePath("shell.conf"));
    applications.scan();
    ASSERT_TRUE(test::runUntil([&] { return launchpad.applications().count() == int(std::size(apps)); }));

    launchpad.applications().search("te");
    std::vector<std::string> found;
    for (const auto &item : launchpad.applications().rows())
        found.push_back(item.id);
    EXPECT_EQ(found, (std::vector<std::string>{
                             "chromium", "cutefish-filemanager", "com.mitchellh.ghostty", "google-chrome",
                             "libreoffice-startcenter", "libreoffice-draw", "libreoffice-impress", "libreoffice-math",
                             "libreoffice-writer", "cutefish-screenshot", "cutefish-settings",
                             "dev.lizardbyte.app.Sunshine", "cutefish-terminal", "org.gnome.TextEditor",
                             "cutefish-system-monitor", "cutefish-video-player", "cutefish-text-editor",
                             "cutefish-calendar", "ai.storyteller.photocraft", "firefox"}));
}
