// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <filesystem>

#include <gtest/gtest.h>
#include <unistd.h>

#include "base/file.h"
#include "base/paths.h"
#include "base/settings.h"
#include "compositor/compositor.h"
#include "dbus_test_client.h"
#include "fake_renderer.h"
#include "input/input_manager.h"
#include "input/seat.h"
#include "loop_test_util.h"
#include "render/renderer.h"
#include "scene/node.h"
#include "scene/scene.h"
#include "shell/common/app_launcher.h"
#include "shell/common/file_thread.h"
#include "shell/common/task_manager.h"
#include "shell/dock/dock.h"
#include "shell/dock/dock_icon.h"
#include "shell/dock/dock_window.h"
#include "shell/shell.h"
#include "shell/shell_data.h"
#include "shell/shell_window.h"
#include "shell/wallpaper/wallpaper.h"
#include "shell_test_util.h"
#include "temporary_directory.h"
#include "ui/bitmap.h"
#include "ui/embedded_window.h"
#include "ui/theme.h"
#include "wm/window_manager.h"

using namespace cutefish;
namespace dbus = base::dbus;
using shell::DockModel;

namespace {

class FakeAppRuntime
{
public:
    explicit FakeAppRuntime(dbus::Connection *bus)
        : object(bus, "/AppRuntime", "org.cutefish.AppRuntime")
    {
        object.addMethod("launchApplication", [this](const std::string &id, const std::vector<std::string> &files,
                                                     const std::string &token) {
            launched.push_back(id);
            arguments.push_back(files);
            tokens.push_back(token);
            return uint32_t(1);
        });
        object.addMethod("launchCommand", [this](const std::string &id, const std::vector<std::string> &,
                                                 const std::string &, const std::string &token) {
            launched.push_back(id);
            tokens.push_back(token);
            return uint32_t(1);
        });
        object.addMethod("quitApplication", [this](const std::string &id) {
            quit.push_back(id);
            return true;
        });
        EXPECT_TRUE(object.publish());
        EXPECT_TRUE(bus->requestName("org.cutefish.AppRuntime"));
    }

    dbus::Object object;
    std::vector<std::string> launched;
    std::vector<std::vector<std::string>> arguments;
    std::vector<std::string> tokens;
    std::vector<std::string> quit;
};

class WindowlessApplication
{
public:
    WindowlessApplication(const std::string &name, const std::string &appId)
        : object(client.connection.get(), shell::RunningApplications::kPath, shell::RunningApplications::kInterface)
    {
        object.addProperty("AppId", [appId] { return appId; });
        object.addProperty("ShowsInDock", [this] { return showsInDock; });
        object.addMethod("Quit", [this] {
            ++quits;
            return true;
        });
        EXPECT_TRUE(object.publish());
        EXPECT_TRUE(client.connection->requestName(name));
    }

    void setShowsInDock(bool shows)
    {
        showsInDock = shows;
        object.emitPropertiesChanged({"ShowsInDock"});
    }

    test::DBusTestClient client;
    dbus::Object object;
    bool showsInDock = true;
    int quits = 0;
};

class DockTest : public testing::Test
{
protected:
    DockTest()
    {
        applications.addSimple("files", "Files", "files-icon");
        applications.addSimple("terminal", "Terminal", "terminal-icon");
        applications.addSimple("editor", "Editor", "editor-icon");
        applications.scan();
    }

    void start(const std::string &settings = {})
    {
        if (!settings.empty())
            directory.write("shell.conf", settings);
        trashHome = directory.filePath("Trash");
        dock = std::make_unique<shell::Dock>(
                dbus::Connection::session(core::mainLoop()), tasks, launcher, directory.filePath("shell.conf"),
                std::make_unique<shell::TrashMonitor>(directory.filePath("mountinfo"), trashHome));
        ASSERT_TRUE(test::runUntil([this] { return model().isLoaded() && dock->settings().isReady(); }));
    }

    DockModel &model() { return dock->applications(); }

    std::vector<std::string> ids()
    {
        std::vector<std::string> list;
        for (const auto &item : model().items())
            list.push_back(item->id);
        return list;
    }

    std::vector<std::string> savedPins()
    {
        shell::waitForFileThread();
        return base::Settings(directory.filePath("shell.conf")).stringListValue("Dock/Pinned");
    }

    uint64_t open(const std::string &appId, const std::string &title = "Window")
    {
        shell::TaskWindow window;
        window.appId = appId;
        window.title = title;
        window.pid = 4242;
        return windows.add(window);
    }

    test::TemporaryDirectory directory;
    std::string trashHome;
    test::FakeApplications applications;
    test::FakeTaskWindows windows;
    shell::TaskManager tasks{windows, applications, [](int64_t) { return shell::ProcessCommand(); }};
    test::DBusTestClient runtimeClient;
    FakeAppRuntime runtime{runtimeClient.connection.get()};
    shell::ApplicationLauncher launcher{dbus::Connection::session(core::mainLoop()),
                                        [] { return std::string("launch-token"); }};
    std::unique_ptr<shell::Dock> dock;
};

} // namespace

TEST_F(DockTest, LoadsThePinsAndForgetsUninstalledOnes)
{
    start("[Dock]\nPinned=terminal, gone, files\n");
    EXPECT_EQ(ids(), (std::vector<std::string>{DockModel::kLaunchpadId, "terminal", "files"}));
    EXPECT_TRUE(model().at(0).fixed);
    EXPECT_EQ(model().at(1).iconName, "terminal-icon");
    EXPECT_EQ(model().pinnedCount(), 3);
    EXPECT_EQ(savedPins(), (std::vector<std::string>{"terminal", "files"}));

    base::Settings settings(directory.filePath("shell.conf"));
    EXPECT_EQ(settings.intValue("Dock/IconSize"), 54);
    EXPECT_EQ(settings.intValue("Dock/Direction"), 1);
    EXPECT_EQ(settings.intValue("Dock/Style"), 0);
    EXPECT_TRUE(settings.boolValue("Dock/MinimizedArea"));
    EXPECT_EQ(settings.intValue("Dock/MinimizeEffect"), 0);
}

TEST_F(DockTest, KeepsAPinnedBundleWhileItIsGone)
{
    const std::string bundle = "/run/media/Image/Editor.app";
    const std::string icon = bundle + "/Contents/Resources/AppIcon.icns";
    start("[Dock]\nPinned=" + bundle + ", files\n");
    EXPECT_EQ(ids(), (std::vector<std::string>{DockModel::kLaunchpadId, bundle, "files"}));
    EXPECT_TRUE(model().at(1).missing);
    EXPECT_EQ(model().at(1).visibleName, "Editor");
    EXPECT_EQ(savedPins(), (std::vector<std::string>{bundle, "files"}));

    applications.addBundle(bundle, "Editor", icon);
    applications.scan();
    ASSERT_TRUE(test::runUntil([this] { return !model().at(1).missing; }));
    EXPECT_FALSE(model().at(1).uninstalled);
    EXPECT_EQ(model().at(1).iconName, icon);

    applications.remove(bundle);
    applications.scan();
    ASSERT_TRUE(test::runUntil([this] { return model().at(1).missing; }));
    EXPECT_TRUE(model().at(1).isPinned);
    EXPECT_EQ(model().at(1).iconName, icon);
    EXPECT_EQ(savedPins(), (std::vector<std::string>{bundle, "files"}));

    std::vector<std::string> launched;
    model().launched = [&launched](const std::string &id) { launched.push_back(id); };
    model().clicked(bundle);
    ASSERT_TRUE(test::runUntil([&] { return !runtime.launched.empty(); }));
    EXPECT_EQ(runtime.launched.front(), bundle);
    EXPECT_EQ(launched, (std::vector<std::string>{bundle}));
    model().clicked(DockModel::kLaunchpadId);
    EXPECT_EQ(launched.size(), 1u);
}

TEST_F(DockTest, ShowsTheWindowsOwnIconWithoutADesktopEntry)
{
    start("[Dock]\nPinned=files\n");
    const uint64_t window = open("test.NoThemedIcon", "Tool");
    EXPECT_EQ(model().at(2).iconName, "application-x-executable");

    windows.change(window, [](shell::TaskWindow &info) { info.iconFile = "/run/icon.png"; }, shell::kIconChange);
    EXPECT_EQ(model().at(2).iconName, "/run/icon.png");

    windows.change(window, [](shell::TaskWindow &info) { info.iconFile.clear(); }, shell::kIconChange);
    EXPECT_EQ(model().at(2).iconName, "application-x-executable");
}

TEST_F(DockTest, FollowsTheIconThemeWithoutADesktopEntry)
{
    const std::string icons = base::paths::dataHome() + "/icons";
    std::filesystem::create_directories(icons);
    base::file::TemporaryDirectory theme(icons);
    ASSERT_TRUE(theme.isValid());
    ASSERT_TRUE(base::file::writeAtomically(theme.path() + "/index.theme",
                                           "[Icon Theme]\nDirectories=apps\n[apps]\nSize=54\nContext=Applications\n"));
    ASSERT_TRUE(base::file::writeAtomically(theme.path() + "/apps/test.portable.svg",
                                           R"(<svg xmlns="http://www.w3.org/2000/svg" width="54" height="54">)"
                                           R"(<rect width="54" height="54"/></svg>)"));

    start("[Dock]\nPinned=files\n");
    open("test.Portable", "Tool");
    EXPECT_EQ(model().at(2).iconName, "application-x-executable");

    const ui::Theme original = ui::Theme::current();
    ui::Theme themed = original;
    themed.iconTheme = std::filesystem::path(theme.path()).filename().string();
    ui::Theme::setCurrent(themed);
    EXPECT_EQ(model().at(2).iconName, "test.portable");

    ui::Theme::setCurrent(original);
    EXPECT_EQ(model().at(2).iconName, "application-x-executable");
}

TEST_F(DockTest, StartsFromTheDefaultPinsWithoutAList)
{
    applications.addSimple("cutefish-terminal", "Terminal");
    applications.scan();
    start();
    EXPECT_EQ(ids(), (std::vector<std::string>{DockModel::kLaunchpadId, "cutefish-terminal"}));
    shell::waitForFileThread();
    EXPECT_FALSE(base::Settings(directory.filePath("shell.conf")).contains("Dock/Pinned"));
}

TEST_F(DockTest, FollowsRunningApplications)
{
    start("[Dock]\nPinned=files\n");
    const uint64_t first = open("files", "Home");
    const uint64_t second = open("files", "Documents");
    const uint64_t loose = open("test.NoThemedIcon", "Tool");
    EXPECT_EQ(ids(), (std::vector<std::string>{DockModel::kLaunchpadId, "files", "test.NoThemedIcon"}));
    EXPECT_EQ(model().at(1).windows, (std::vector<uint64_t>{first, second}));
    EXPECT_EQ(model().at(2).visibleName, "Tool");
    EXPECT_EQ(model().at(2).iconName, "application-x-executable");
    EXPECT_FALSE(model().at(2).pinnable());

    windows.setActive(second);
    EXPECT_TRUE(model().at(1).isActive);

    windows.requests.clear();
    model().clicked("files");
    model().clicked("files");
    EXPECT_EQ(windows.requests,
              (std::vector<std::string>{"activate " + std::to_string(first), "activate " + std::to_string(second)}));

    windows.change(first, [](shell::TaskWindow &w) { w.hidden = true; }, shell::kStateChange);
    windows.requests.clear();
    model().clicked("files");
    EXPECT_EQ(windows.requests.front(), "unhide " + std::to_string(first));

    windows.remove(loose);
    windows.remove(first);
    windows.remove(second);
    EXPECT_EQ(ids(), (std::vector<std::string>{DockModel::kLaunchpadId, "files"}));
    EXPECT_TRUE(model().at(1).windows.empty());
}

TEST_F(DockTest, KeepsApplicationsThatRunWithoutWindows)
{
    start("[Dock]\nPinned=files\n");
    auto editor = std::make_unique<WindowlessApplication>("org.cutefish.Application.editor", "editor");
    ASSERT_TRUE(test::runUntil([&] { return model().indexOf("editor") >= 0; }));
    auto item = [&]() -> const shell::DockItem & { return model().at(model().indexOf("editor")); };
    EXPECT_TRUE(item().running);
    EXPECT_TRUE(item().windows.empty());
    EXPECT_EQ(item().visibleName, "Editor");

    const uint64_t window = open("editor");
    ASSERT_TRUE(test::runUntil([&] { return item().windows.size() == 1; }));
    windows.remove(window);
    ASSERT_TRUE(test::runUntil([&] { return item().windows.empty(); }));
    EXPECT_TRUE(item().running);

    std::vector<std::string> launched;
    model().launched = [&launched](const std::string &id) { launched.push_back(id); };
    model().clicked("editor");
    ASSERT_TRUE(test::runUntil([&] { return !runtime.launched.empty(); }));
    EXPECT_EQ(runtime.launched.front(), "editor");
    EXPECT_TRUE(launched.empty());
    model().quit("editor");
    ASSERT_TRUE(test::runUntil([&] { return editor->quits == 1; }));
    EXPECT_FALSE(dock->running().quit("terminal"));
    test::processPendingEvents();
    EXPECT_EQ(editor->quits, 1);

    model().pin("editor");
    EXPECT_TRUE(item().isPinned);
    model().unPin("editor");
    EXPECT_GE(model().indexOf("editor"), 0);

    editor->setShowsInDock(false);
    ASSERT_TRUE(test::runUntil([&] { return model().indexOf("editor") < 0; }));
    editor->setShowsInDock(true);
    ASSERT_TRUE(test::runUntil([&] { return model().indexOf("editor") >= 0; }));
    editor.reset();
    ASSERT_TRUE(test::runUntil([&] { return model().indexOf("editor") < 0; }));
}

TEST_F(DockTest, LaunchesAndQuitsThroughTheRuntime)
{
    applications.addSimple("capture", "Capture", {}, "StartupNotify=false\n");
    start("[Dock]\nPinned=editor, capture\n");
    bool hidden = false;
    model().hideLaunchpad = [&] { hidden = true; };
    std::vector<std::string> launched;
    model().launched = [&launched](const std::string &id) { launched.push_back(id); };
    model().clicked("editor");
    EXPECT_TRUE(hidden);
    ASSERT_TRUE(test::runUntil([&] { return !runtime.launched.empty(); }));
    EXPECT_EQ(runtime.launched.front(), "editor");
    EXPECT_EQ(launched, std::vector<std::string>{"editor"});
    EXPECT_EQ(runtime.tokens.front(), "launch-token");

    bool toggled = false;
    model().toggleLaunchpad = [&] { toggled = true; };
    model().clicked(DockModel::kLaunchpadId);
    EXPECT_TRUE(toggled);

    const uint64_t window = open("editor");
    model().quit("editor");
    EXPECT_EQ(windows.requests.back(), "quit " + std::to_string(window));

    model().clicked("capture");
    ASSERT_TRUE(test::runUntil([&] { return runtime.launched.size() == 2; }));
    EXPECT_EQ(runtime.launched.back(), "capture");
    EXPECT_EQ(launched, std::vector<std::string>{"editor"});
}

TEST_F(DockTest, BundleWildcardsOnlyApplyToExplicitFileDrops)
{
    const std::string path = directory.filePath("Archive.app");
    const auto declare = [&](const std::string &types) {
        return directory.write("Archive.app/Contents/Info.plist",
                               "<plist version=\"1.0\"><dict><key>CFBundleDocumentTypes</key><array><dict>"
                                       + types + "</dict></array></dict></plist>");
    };
    ASSERT_TRUE(declare("<key>CFBundleTypeExtensions</key><array><string>*</string></array>"));
    applications.addBundle(path, "Archive", {});
    start("[Dock]\nPinned=" + path + "\n");
    ASSERT_TRUE(test::runUntil([&] { return model().opensFiles(path, {"text/plain", "inode/directory"}); }));
    EXPECT_TRUE(applications.byId(path)->mimeTypes.empty());
    EXPECT_FALSE(model().opensFiles(path, {}));
    EXPECT_TRUE(model().openFiles(path, {"/srv/a", "/srv/folder"}));
    ASSERT_TRUE(test::runUntil([&] { return !runtime.arguments.empty() && !runtime.launched.empty(); }));
    EXPECT_EQ(runtime.arguments.back(), (std::vector<std::string>{"/srv/a", "/srv/folder"}));

    ASSERT_TRUE(declare("<key>LSItemContentTypes</key><string>public.data</string>"));
    applications.scan();
    ASSERT_TRUE(test::runUntil([&] { return model().opensFiles(path, {"text/plain"}); }));
    EXPECT_FALSE(model().opensFiles(path, {"text/plain", "inode/directory"}));

    ASSERT_TRUE(declare("<key>LSHandlerRank</key><string>None</string>"
                        "<key>CFBundleTypeExtensions</key><string>*</string>"));
    applications.scan();
    ASSERT_TRUE(test::runUntil([&] { return !model().at(model().indexOf(path)).dropClaimJob.isPending(); }));
    EXPECT_FALSE(model().opensFiles(path, {"text/plain"}));
}

TEST_F(DockTest, OpensDroppedFilesWithAnApplicationThatTakesTheirTypes)
{
    applications.addSimple("viewer", "Viewer", {}, "MimeType=image/*;text/plain;inode/directory;\n");
    start("[Dock]\nPinned=viewer, editor\n");
    EXPECT_TRUE(model().opensFiles("viewer", {"image/png", "inode/directory"}));
    EXPECT_TRUE(model().opensFiles("viewer", {"text/x-csrc"}));
    EXPECT_FALSE(model().opensFiles("viewer", {"image/png", "audio/mpeg"}));
    EXPECT_FALSE(model().opensFiles("editor", {"image/png"}));
    EXPECT_FALSE(model().opensFiles(DockModel::kLaunchpadId, {"image/png"}));

    EXPECT_TRUE(model().openFiles("viewer", {"/srv/a.png", "/srv/b"}));
    ASSERT_TRUE(test::runUntil([&] { return !runtime.arguments.empty() && !runtime.launched.empty(); }));
    EXPECT_EQ(runtime.launched.back(), "viewer");
    EXPECT_EQ(runtime.arguments.back(), (std::vector<std::string>{"/srv/a.png", "/srv/b"}));
}

TEST_F(DockTest, PinsMovesAndDrops)
{
    start("[Dock]\nPinned=files\n");
    open("terminal");
    open("editor");
    EXPECT_EQ(ids(), (std::vector<std::string>{DockModel::kLaunchpadId, "files", "terminal", "editor"}));

    model().pin("editor");
    EXPECT_EQ(ids(), (std::vector<std::string>{DockModel::kLaunchpadId, "files", "editor", "terminal"}));
    EXPECT_EQ(savedPins(), (std::vector<std::string>{"files", "editor"}));

    model().move(2, 1);
    EXPECT_EQ(ids(), (std::vector<std::string>{DockModel::kLaunchpadId, "editor", "files", "terminal"}));
    model().move(1, 0);
    EXPECT_EQ(ids()[0], DockModel::kLaunchpadId);
    model().move(1, 3, true);
    EXPECT_EQ(ids(), (std::vector<std::string>{DockModel::kLaunchpadId, "editor", "files", "terminal"}));

    EXPECT_TRUE(model().dropApplication("terminal", 1, true));
    EXPECT_EQ(ids(), (std::vector<std::string>{DockModel::kLaunchpadId, "terminal", "editor", "files"}));
    EXPECT_EQ(savedPins(), (std::vector<std::string>{"terminal", "editor", "files"}));

    model().unPin("terminal");
    EXPECT_EQ(ids(), (std::vector<std::string>{DockModel::kLaunchpadId, "editor", "files", "terminal"}));
    EXPECT_FALSE(model().at(3).isPinned);

    EXPECT_TRUE(model().insert("/usr/share/applications/terminal.desktop", 1));
    EXPECT_EQ(ids(), (std::vector<std::string>{DockModel::kLaunchpadId, "terminal", "editor", "files"}));
}

TEST_F(DockTest, ServesOrgCutefishDock)
{
    start("[Dock]\nPinned=files\n");
    ASSERT_TRUE(dock->registerService());

    test::DBusTestClient settings;
    settings.call("org.cutefish.Dock", "/Dock", "org.cutefish.Dock", "setDirection", int32_t(0));
    settings.call("org.cutefish.Dock", "/Dock", "org.cutefish.Dock", "setGlassTint", 3.0);
    EXPECT_EQ(dock->settings().direction(), shell::DockSettings::Left);
    EXPECT_EQ(dock->settings().glassTint(), 1.0);

    const std::string xml = settings.introspect("org.cutefish.Dock", "/Dock");
    EXPECT_NE(xml.find("name=\"direction\""), std::string::npos);

    shell::waitForFileThread();
    base::Settings saved(directory.filePath("shell.conf"));
    EXPECT_EQ(saved.intValue("Dock/Direction", -1), 0);
    EXPECT_EQ(saved.doubleValue("Dock/GlassTint"), 1.0);
}

TEST_F(DockTest, MagnificationIsOnWithASizeAndItIsSaved)
{
    start("[Dock]\nPinned=files\n");
    ASSERT_TRUE(dock->registerService());
    EXPECT_EQ(0, dock->settings().magnifiedIconSize());
    EXPECT_FALSE(dock->settings().magnification());
    shell::waitForFileThread();
    EXPECT_EQ(0, base::Settings(directory.filePath("shell.conf")).intValue("Dock/MagnifiedIconSize", -1));

    int changes = 0;
    const base::Subscription subscription = dock->settings().magnifiedIconSizeChanged.connect([&] { ++changes; });
    test::DBusTestClient settings;
    settings.call("org.cutefish.Dock", "/Dock", "org.cutefish.Dock", "setMagnifiedIconSize", int32_t(110));
    EXPECT_EQ(110, dock->settings().magnifiedIconSize());
    EXPECT_TRUE(dock->settings().magnification());
    EXPECT_EQ(1, changes);
    dock->settings().setIconSize(110);
    EXPECT_TRUE(dock->settings().magnification());
    dock->settings().setIconSize(54);

    test::runFor(std::chrono::milliseconds(400));
    shell::waitForFileThread();
    EXPECT_EQ(110, base::Settings(directory.filePath("shell.conf")).intValue("Dock/MagnifiedIconSize"));
    const std::string xml = settings.introspect("org.cutefish.Dock", "/Dock");
    EXPECT_EQ(std::string::npos, xml.find("\"setMagnification\""));
}

TEST_F(DockTest, KeepsMinimizedWindowsBesideTheTrash)
{
    start();
    shell::MinimizedWindows &minimized = dock->minimizedWindows();
    const uint64_t window = open("editor", "Notes");
    windows.change(window, [](shell::TaskWindow &w) {
        w.minimized = true;
        w.geometry = base::Rect(0, 0, 400, 200);
    }, shell::kStateChange);
    ASSERT_EQ(minimized.count(), 1);
    EXPECT_FALSE(minimized.entries()[0].landed);
    EXPECT_TRUE(minimized.entries()[0].flownIn);
    EXPECT_EQ(minimized.title(0), "Notes");
    EXPECT_EQ(minimized.iconName(0), "editor-icon");
    EXPECT_DOUBLE_EQ(minimized.aspect(0), 2.0);
    windows.minimizeLanded(window);
    EXPECT_TRUE(minimized.entries()[0].landed);

    windows.requests.clear();
    minimized.restore(window);
    EXPECT_EQ(windows.requests, (std::vector<std::string>{"activate " + std::to_string(window)}));
    std::vector<uint64_t> restored;
    minimized.onRestore = [&restored](uint64_t id) { restored.push_back(id); };
    windows.change(window, [](shell::TaskWindow &w) { w.minimized = false; }, shell::kStateChange);
    EXPECT_EQ(minimized.count(), 0);
    EXPECT_EQ(restored, std::vector<uint64_t> {window});
    minimized.onRestore = nullptr;

    windows.change(window, [](shell::TaskWindow &w) { w.minimized = true; }, shell::kStateChange);
    EXPECT_TRUE(test::runUntil([&] { return minimized.entries()[0].landed; }));

    dock->settings().setMinimizedArea(false);
    EXPECT_EQ(minimized.count(), 0);
    dock->settings().setMinimizedArea(true);
    ASSERT_EQ(minimized.count(), 1);
    EXPECT_TRUE(minimized.entries()[0].landed);
    EXPECT_FALSE(minimized.entries()[0].flownIn);
}

TEST_F(DockTest, SeesSomethingInAnyTrash)
{
    // A volume mounted at <directory>/volume with the user's trash on it.
    const std::string volume = directory.filePath("volume");
    std::filesystem::create_directories(volume);
    directory.write("mountinfo", "36 35 98:0 / " + volume + " rw,noatime - ext4 /dev/sda1 rw\n"
                                 "37 35 0:5 / /proc rw - proc proc rw\n");
    start();
    shell::TrashMonitor &trash = dock->trash();
    test::runFor(std::chrono::milliseconds(50));
    EXPECT_TRUE(trash.isEmpty());

    const std::string files = volume + "/.Trash-" + std::to_string(getuid()) + "/files";
    std::filesystem::create_directories(files);
    directory.write("volume/.Trash-" + std::to_string(getuid()) + "/files/note.txt", "x");
    EXPECT_TRUE(test::runUntil([&] { return !trash.isEmpty(); }));

    std::filesystem::remove(files + "/note.txt");
    EXPECT_TRUE(test::runUntil([&] { return trash.isEmpty(); }));

    std::filesystem::create_directories(trashHome + "/files");
    test::runFor(std::chrono::milliseconds(100));
    directory.write("Trash/files/old.txt", "x");
    EXPECT_TRUE(test::runUntil([&] { return !trash.isEmpty(); }));
}

TEST_F(DockTest, LeavesVolumesTheUserCannotRead)
{
    if (getuid() == 0)
        GTEST_SKIP() << "permissions do not apply to root";

    const std::string uid = std::to_string(getuid());
    const std::string locked = directory.filePath("credentials");
    const std::string hidden = directory.filePath("hidden");
    std::filesystem::create_directories(locked);
    std::filesystem::create_directories(hidden + "/.Trash-" + uid + "/files");
    directory.write("hidden/.Trash-" + uid + "/files/note.txt", "x");
    std::filesystem::permissions(locked, std::filesystem::perms::none);
    std::filesystem::permissions(hidden, std::filesystem::perms::owner_exec);
    directory.write("mountinfo", "36 35 0:40 / " + locked + " ro,nosuid - ramfs none rw\n"
                                 "37 35 98:0 / " + hidden + " rw,noatime - ext4 /dev/sda1 rw\n");
    start();
    shell::TrashMonitor &trash = dock->trash();
    EXPECT_TRUE(test::runUntil([&] { return !trash.isEmpty(); }));
    test::runFor(std::chrono::milliseconds(50));
    EXPECT_FALSE(trash.isRetrying());

    std::filesystem::remove(hidden + "/.Trash-" + uid + "/files/note.txt");
    EXPECT_TRUE(test::runUntil([&] { return trash.isEmpty(); }));
    EXPECT_FALSE(trash.isRetrying());

    std::filesystem::permissions(locked, std::filesystem::perms::owner_all);
    std::filesystem::permissions(hidden, std::filesystem::perms::owner_all);
}

TEST_F(DockTest, WatchesOnlyVolumesThatCanHoldATrash)
{
    if (getuid() == 0)
        GTEST_SKIP() << "permissions do not apply to root";

    // Every file made in a memory-backed folder or a system place would wake
    // the compositor, and none of them holds a trash.
    const std::string memory = directory.filePath("tmp");
    const std::string stick = directory.filePath("media/u/stick");
    const std::string data = directory.filePath("mnt/data");
    const std::string runtime = "/run/user/" + std::to_string(getuid());
    for (const std::string &path : {memory, stick, data})
        std::filesystem::create_directories(path);
    const std::string table = "21 1 8:2 / / rw,relatime - ext4 /dev/sda2 rw\n"
                              "22 21 0:21 / /proc rw,nosuid - proc proc rw\n"
                              "23 21 0:30 / " + memory + " rw,nosuid - tmpfs tmpfs rw\n"
                              "24 21 0:31 / " + runtime + " rw,nosuid - fuse.app app rw\n"
                              "25 21 8:17 / " + stick + " rw,nosuid - vfat /dev/sdb1 rw\n"
                              "26 21 8:33 / " + data + " rw,relatime - ext4 /dev/sdc1 rw\n";
    directory.write("mountinfo", table);

    const shell::TrashMonitor::State state =
            shell::TrashMonitor::look(directory.filePath("mountinfo"), directory.filePath("Trash"));
    EXPECT_FALSE(state.entries.contains("/"));
    EXPECT_FALSE(state.entries.contains("/proc"));
    EXPECT_FALSE(state.entries.contains(memory));
    EXPECT_FALSE(state.entries.contains(runtime));
    EXPECT_TRUE(state.entries.contains(stick));
    EXPECT_TRUE(state.entries.contains(data));
}

namespace {

class DockForegroundTest : public testing::Test
{
protected:
    const base::Rect kOutput {0, 0, 1440, 960};

    scene::Scene scene;
    scene::Node *surfaceContainer = scene.root()->addChild(std::make_unique<scene::Node>("surfaces"));
    compositor::Compositor compositor {surfaceContainer};
    testsupport::FakeRenderer renderer;
    input::Seat seat {&compositor};
    input::InputManager input {&seat};
    wm::WindowManager manager {&compositor, &seat};
    test::TemporaryDirectory directory;
    test::FakeApplications *applications = nullptr;
    test::FakeTaskWindows *windows = nullptr;
    std::unique_ptr<shell::Shell> shell;
    shell::Wallpaper *wallpaper = nullptr;
    ui::Theme savedTheme;

    void SetUp() override
    {
        savedTheme = ui::Theme::current();
        render::setOpaqueBackdrop(std::nullopt);
        shell::setShellDataDirectoryForTesting(CUTEFISH_SOURCE_DIR "/data/shell");
        scene.setSize(kOutput.size());
        manager.setOutputBounds(kOutput);
        input.setBounds(kOutput.size());
        input.setEventSink(&manager);
        shell::ShellEnvironment environment {&compositor, &manager, &seat, nullptr};
        environment.servicesSettings = directory.filePath("services.conf");
        shell = std::make_unique<shell::Shell>(environment);
        auto apps = std::make_unique<test::FakeApplications>();
        applications = apps.get();
        applications->addSimple("files", "Files", "folder");
        applications->addSimple("terminal", "Terminal", "utilities-terminal");
        applications->scan();
        shell->setApplications(std::move(apps));
        auto tasks = std::make_unique<test::FakeTaskWindows>();
        windows = tasks.get();
        shell->setTaskWindows(std::move(tasks));
        wallpaper = shell->addComponent(
                std::make_unique<shell::Wallpaper>(shell.get(), directory.filePath("cache")));
    }

    void TearDown() override
    {
        render::setOpaqueBackdrop(std::nullopt);
        ui::Theme::setCurrent(savedTheme);
        shell.reset();
        seat.shutdown();
    }

    shell::DockWindow *openDock(shell::Wallpaper *backdrop, const std::string &settings = "[Dock]\nPinned=files\n")
    {
        directory.write("shell.conf", settings);
        auto dock = std::make_unique<shell::Dock>(
                nullptr, shell->tasks(), shell->launcher(), directory.filePath("shell.conf"),
                std::make_unique<shell::TrashMonitor>(directory.filePath("mountinfo"), directory.filePath("Trash")));
        auto *window = shell->addComponent(std::make_unique<shell::DockWindow>(shell.get(), std::move(dock), backdrop));
        EXPECT_TRUE(test::runUntil([&] {
            return window->dock().applications().isLoaded() && window->dock().settings().isReady()
                    && !window->primaryGeometry().isEmpty();
        }));
        return window;
    }

    std::string writePicture(const std::string &name, const std::function<uint32_t(int, int)> &pixel)
    {
        ui::Bitmap image(128, 128, ui::Bitmap::Format::Argb32Premultiplied);
        for (int y = 0; y < 128; ++y) {
            for (int x = 0; x < 128; ++x)
                image.setPixel(x, y, pixel(x, y));
        }
        const std::string path = directory.filePath(name);
        EXPECT_TRUE(image.savePng(path));
        return path;
    }

    void showPicture(const std::string &path)
    {
        shell::Wallpaper::Background background;
        background.path = path;
        wallpaper->setBackground(background);
        ASSERT_TRUE(test::runUntil([&] { return wallpaper->isReady(); }, std::chrono::seconds(10)));
    }

    static uint32_t dividerPixel(shell::DockWindow *dock)
    {
        const ui::Bitmap grabbed = dock->window()->window()->contentView()->grab(1.0);
        const base::Rect panel = dock->panelRect();
        const base::RectF div = dock->divider();
        const int x = int(std::floor(panel.x() + div.x() + div.width() / 2));
        const int y = int(std::floor(panel.y() + div.y() + div.height() / 2));
        return grabbed.pixel(x, y);
    }

    static uint32_t runningDotPixel(shell::DockIcon *icon)
    {
        const ui::Bitmap grabbed = icon->grab(1.0);
        const ui::RectF iconRect = icon->iconRect();
        const int startY = int(std::ceil(iconRect.y + iconRect.height)) + 1;
        uint32_t best = 0;
        uint32_t bestAlpha = 0;
        for (int y = startY; y < grabbed.height(); ++y) {
            for (int x = 0; x < grabbed.width(); ++x) {
                const uint32_t p = grabbed.pixel(x, y);
                const uint32_t a = (p >> 24) & 0xff;
                if (a > bestAlpha) {
                    bestAlpha = a;
                    best = p;
                }
            }
        }
        return best;
    }

    static int channelRed(uint32_t premulArgb)
    {
        const uint32_t a = (premulArgb >> 24) & 0xff;
        if (a == 0)
            return -1;
        const uint32_t r = (premulArgb >> 16) & 0xff;
        return int(std::lround(double(r) * 255.0 / a));
    }
};

} // namespace

TEST_F(DockForegroundTest, AdaptsDividersAndRunningDotsToRenderedGlassLuminance)
{
    ui::Theme::setCurrent(ui::Theme::light());
    auto *dock = openDock(wallpaper);

    // Before a wallpaper is committed, fall back to the current theme mode.
    EXPECT_FALSE(dock->useLightForeground());

    shell::TaskWindow task;
    task.appId = "files";
    task.title = "Files";
    windows->add(task);
    shell::DockIcon *filesIcon = dock->applicationIcon("files");
    ASSERT_NE(nullptr, filesIcon);
    ASSERT_TRUE(filesIcon->isDotShown());

    // Light Mode over a black wallpaper: rendered glass body is dark -> light divider and dot.
    showPicture(writePicture("black.png", [](int, int) { return 0xff000000u; }));
    EXPECT_TRUE(dock->useLightForeground());
    const uint32_t lightDiv = dividerPixel(dock);
    EXPECT_NEAR(204, int((lightDiv >> 24) & 0xff), 2);
    EXPECT_GT(channelRed(lightDiv), 240);
    const uint32_t lightDot = runningDotPixel(filesIcon);
    EXPECT_GT((lightDot >> 24) & 0xff, 200u);
    EXPECT_GT(channelRed(lightDot), 240);

    // Dark Mode over a white wallpaper (Reduce Transparency off): glass body is bright -> dark divider and dot.
    ui::Theme::setCurrent(ui::Theme::dark());
    showPicture(writePicture("white.png", [](int, int) { return 0xffffffffu; }));
    EXPECT_FALSE(dock->useLightForeground());
    const uint32_t darkDiv = dividerPixel(dock);
    EXPECT_NEAR(204, int((darkDiv >> 24) & 0xff), 2);
    EXPECT_LT(channelRed(darkDiv), 15);
    const uint32_t darkDot = runningDotPixel(filesIcon);
    EXPECT_GT((darkDot >> 24) & 0xff, 200u);
    EXPECT_LT(channelRed(darkDot), 80);

    // Light Mode over a black wallpaper with Reduce Transparency ON: 70% light glass body -> dark foreground.
    ui::Theme::setCurrent(ui::Theme::light());
    showPicture(directory.filePath("black.png"));
    EXPECT_TRUE(dock->useLightForeground());
    render::setOpaqueBackdrop(render::Color {0.9f, 0.9f, 0.9f, 1.0f});
    ui::Theme::setCurrent(ui::Theme::light());
    EXPECT_FALSE(dock->useLightForeground());
    EXPECT_LT(channelRed(dividerPixel(dock)), 15);
    EXPECT_LT(channelRed(runningDotPixel(filesIcon)), 80);
    render::setOpaqueBackdrop(std::nullopt);
    ui::Theme::setCurrent(ui::Theme::light());
    EXPECT_TRUE(dock->useLightForeground());
}

TEST_F(DockForegroundTest, UpdatesOnBottomWallpaperChangeAndDirectionMove)
{
    ui::Theme::setCurrent(ui::Theme::light());
    auto *dock = openDock(wallpaper);

    // Both wallpapers have a black top strip so the menu bar verdict never changes,
    // while the bottom switches from white to black.
    const std::string blackTopWhiteBottom =
            writePicture("bt-wb.png", [](int, int y) { return y < 64 ? 0xff000000u : 0xffffffffu; });
    const std::string blackTopBlackBottom =
            writePicture("bt-bb.png", [](int, int) { return 0xff000000u; });

    showPicture(blackTopWhiteBottom);
    EXPECT_FALSE(dock->useLightForeground());
    showPicture(blackTopBlackBottom);
    EXPECT_TRUE(dock->useLightForeground());

    // Split left-black / right-white wallpaper: moving the dock between Left and Right flips foreground.
    const std::string leftBlackRightWhite =
            writePicture("lb-rw.png", [](int x, int) { return x < 64 ? 0xff000000u : 0xffffffffu; });
    showPicture(leftBlackRightWhite);

    dock->dock().settings().setDirection(shell::DockSettings::Left);
    EXPECT_TRUE(dock->useLightForeground());
    dock->dock().settings().setDirection(shell::DockSettings::Right);
    EXPECT_FALSE(dock->useLightForeground());
    dock->dock().settings().setDirection(shell::DockSettings::Bottom);
}

TEST_F(DockForegroundTest, FallsBackToThemeModeWithoutWallpaper)
{
    ui::Theme::setCurrent(ui::Theme::light());
    auto *dock = openDock(nullptr);
    EXPECT_FALSE(dock->useLightForeground());

    ui::Theme::setCurrent(ui::Theme::dark());
    EXPECT_TRUE(dock->useLightForeground());

    ui::Theme::setCurrent(ui::Theme::light());
    EXPECT_FALSE(dock->useLightForeground());
}
