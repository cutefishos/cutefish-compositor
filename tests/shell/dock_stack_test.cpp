// Copyright 2026 Jordi Gomez <gnugomez@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <chrono>
#include <cmath>
#include <filesystem>
#include <map>
#include <numbers>

#include <linux/input-event-codes.h>

#include <gtest/gtest.h>

#include "base/file.h"
#include "base/settings.h"
#include "base/transform.h"
#include "base/url.h"
#include "compositor/compositor.h"
#include "compositor/surface.h"
#include "fake_renderer.h"
#include "input/drag.h"
#include "input/input_manager.h"
#include "input/seat.h"
#include "loop_test_util.h"
#include "scene/node.h"
#include "scene/scene.h"
#include "shell/common/app_launcher.h"
#include "shell/common/file_thread.h"
#include "shell/common/task_manager.h"
#include "shell/dock/dock.h"
#include "shell/dock/dock_icon.h"
#include "shell/dock/dock_presentation.h"
#include "shell/dock/dock_stack.h"
#include "shell/dock/dock_stack_layout.h"
#include "shell/dock/dock_window.h"
#include "shell/dock/folder_thumbnails.h"
#include "shell/shell.h"
#include "shell/shell_data.h"
#include "shell/shell_host.h"
#include "shell/shell_window.h"
#include "shell_test_util.h"
#include "temporary_directory.h"
#include "ui/drag.h"
#include "ui/embedded_window.h"
#include "ui/image.h"
#include "ui/menu.h"
#include "ui/path.h"
#include "ui/view.h"
#include "wm/window_manager.h"

using namespace cutefish;
using shell::DockFolder;
using shell::DockIcon;
using shell::DockStack;
using shell::FanLayout;
using shell::GridLayout;

namespace {

input::Timestamp at(int ms)
{
    return input::Timestamp(std::chrono::milliseconds(ms));
}

const ui::Color kBlue {30, 90, 200, 255};

ui::Image filled(int width, int height)
{
    ui::Image image(width, height);
    std::fill_n(image.bits(), size_t(width) * size_t(height), kBlue.argb());
    return image;
}

const base::Rect kOutput(0, 0, 1440, 960);
constexpr int kMenuBar = 32;

class DragSourceView final : public ui::View
{
public:
    explicit DragSourceView(std::string data)
        : m_data(std::move(data))
    {
    }

    bool acceptsPointer() const override { return true; }

    std::vector<ui::DropAction> finished;
    uint32_t actions = ui::CopyAction | ui::MoveAction;

protected:
    void pointerPress(const ui::PointerEvent &) override
    {
        ui::DragSource source;
        source.mimeTypes = {"text/uri-list"};
        source.data = [data = m_data](const std::string &) { return data; };
        source.actions = actions;
        source.icon = ui::Bitmap(base::Size(8, 8), ui::Bitmap::Format::Rgba8888Premultiplied);
        source.icon.fill(0xff3366cc);
        source.hotSpot = {4, 4};
        source.onFinished = [this](ui::DropAction action) { finished.push_back(action); };
        startDrag(std::move(source));
    }

private:
    std::string m_data;
};

// Takes any drop, as the desktop does files.
class DropView final : public ui::View
{
public:
    bool acceptsPointer() const override { return true; }
    bool canDrop(const ui::DropOffer &) const override { return true; }

    int drops = 0;

protected:
    uint32_t dragUpdate(const ui::DragEvent &) override
    {
        return ui::dropActions(ui::CopyAction | ui::MoveAction, ui::MoveAction);
    }
    uint32_t drop(const ui::DragEvent &) override
    {
        ++drops;
        return ui::MoveAction;
    }
};

class DockStackTest : public testing::Test
{
protected:
    scene::Scene scene;
    scene::Node *surfaceContainer = scene.root()->addChild(std::make_unique<scene::Node>("surfaces"));
    compositor::Compositor compositor {surfaceContainer};
    testsupport::FakeRenderer renderer;
    input::Seat seat {&compositor};
    input::InputManager input {&seat};
    wm::WindowManager manager {&compositor, &seat};
    test::TemporaryDirectory directory;
    std::unique_ptr<shell::Shell> shell;
    int menuBar = 0;
    std::string folder;

    void SetUp() override
    {
        shell::setShellDataDirectoryForTesting(CUTEFISH_SOURCE_DIR "/data/shell");
        scene.setSize(kOutput.size());
        manager.setOutputBounds(kOutput);
        manager.setExclusiveZone(&menuBar, wm::ScreenEdge::Top, kMenuBar);
        input.setBounds(kOutput.size());
        input.setEventSink(&manager);
        shell::ShellEnvironment environment {&compositor, &manager, &seat};
        environment.servicesSettings = directory.filePath("services.conf");
        shell = std::make_unique<shell::Shell>(environment);
        auto apps = std::make_unique<test::FakeApplications>();
        apps->addSimple("files", "Files", "folder");
        apps->scan();
        shell->setApplications(std::move(apps));
        shell->setTaskWindows(std::make_unique<test::FakeTaskWindows>());
        folder = directory.filePath("Things");
        std::filesystem::create_directories(folder);
    }

    void TearDown() override
    {
        shell.reset();
        seat.shutdown();
        shell::waitForFileThread();
    }

    void fill(int count)
    {
        for (int i = 0; i < count; ++i)
            directory.write("Things/file " + std::to_string(i + 1) + ".txt", "x");
    }

    void frame() { compositor.updateTextures(renderer); }

    void move(int ms, double x, double y) { input.onPointerMotionAbsolute(at(ms), {x, y}); }

    void click(int ms, double x, double y)
    {
        move(ms, x, y);
        input.onPointerButton(at(ms), BTN_LEFT, true);
        input.onPointerButton(at(ms + 1), BTN_LEFT, false);
    }

    void beginDrag(int ms, const base::PointF &from, const base::PointF &to)
    {
        move(ms, from.x(), from.y());
        input.onPointerButton(at(ms + 1), BTN_LEFT, true);
        move(ms + 2, from.x() + (to.x() - from.x()) / 2, from.y() + (to.y() - from.y()) / 2);
        test::processPendingEvents();
        move(ms + 3, to.x(), to.y());
    }

    void release(int ms) { input.onPointerButton(at(ms), BTN_LEFT, false); }

    static base::PointF centreOf(shell::DockWindow *dock, DockIcon *icon)
    {
        const base::Rect window = dock->window()->geometry();
        const ui::RectF rect = icon->iconRect();
        return base::PointF(window.x() + icon->geometry().x + rect.x + rect.width / 2,
                            window.y() + icon->geometry().y + rect.y + rect.height / 2);
    }

    shell::DockWindow *openDock(const std::string &settings)
    {
        directory.write("shell.conf", settings);
        auto dock = std::make_unique<shell::Dock>(nullptr, shell->tasks(), shell->launcher(),
                                                  directory.filePath("shell.conf"),
                                                  std::make_unique<shell::TrashMonitor>(
                                                          directory.filePath("mountinfo"),
                                                          directory.filePath("Trash")));
        shell::Dock *backend = dock.get();
        auto *view = shell->addComponent(std::make_unique<shell::DockWindow>(shell.get(), std::move(dock)));
        EXPECT_TRUE(test::runUntil([backend] {
            const shell::DockFolders &folders = backend->folders();
            if (!backend->applications().isLoaded() || !backend->settings().isReady() || !folders.isLoaded())
                return false;
            for (int row = 0; row < folders.count(); ++row) {
                if (!folders.at(row).listed)
                    return false;
            }
            return true;
        }));
        settle(view);
        return view;
    }

    void settle(shell::DockWindow *dock)
    {
        EXPECT_TRUE(test::runUntil([&] {
            frame();
            return !dock->folderPresentation()->isRunning() && !dock->applicationPresentation()->isRunning();
        }));
        frame();
    }

    bool settleStack(shell::DockWindow *dock)
    {
        return test::runUntil([&] {
            frame();
            return dock->stack() && dock->stack()->isOpen() && dock->stack()->progress() >= 1;
        });
    }

    bool stackGone(shell::DockWindow *dock)
    {
        return test::runUntil([&] {
            frame();
            return !dock->stack()->window();
        });
    }

    std::string withFolder(const std::string &options = "stack:automatic:name") const
    {
        return "[Dock]\nPinned=files\nFolders=" + folder + "\nFolderOptions=" + options + "\n";
    }
};

} // namespace

TEST(DockStackLayoutTest, AFanRisesInEqualStepsBendingAndTurningMoreWithEveryRow)
{
    const std::vector<ui::SizeF> labels(5, ui::SizeF {80, 24});
    const FanLayout fan = FanLayout::make(labels, 40, false);
    ASSERT_EQ(5u, fan.rows.size());
    const double half = FanLayout::kIconSize / 2;
    const double pitch = FanLayout::kIconSize + FanLayout::kRowGap;
    EXPECT_EQ(-40 - half, fan.rows[0].centre.y);
    EXPECT_EQ(0, fan.rows[0].centre.x);
    for (size_t i = 0; i < fan.rows.size(); ++i) {
        const FanLayout::Row &row = fan.rows[i];
        EXPECT_EQ(fan.rows[0].centre.y - double(i) * pitch, row.centre.y);
        EXPECT_EQ(FanLayout::kBend * double(i * i), row.centre.x);
        EXPECT_GT(row.angle, 0);
        if (i > 0)
            EXPECT_GT(row.angle, fan.rows[i - 1].angle);
        EXPECT_EQ(-half - FanLayout::kLabelGap, row.label.right());
        EXPECT_EQ(-12, row.label.y);
        const ui::RectF bounds = row.bounds();
        EXPECT_GE(bounds.x, fan.bounds.x);
        EXPECT_LE(bounds.right(), fan.bounds.right() + 1e-9);
        EXPECT_GE(bounds.y, fan.bounds.y);
        EXPECT_TRUE(row.contains(row.centre));
    }
    EXPECT_LT(fan.rows[4].angle, 12);
    EXPECT_EQ(half, fan.bounds.bottom());

    // A name turns with its row: clockwise, so its far end is the higher one.
    const FanLayout::Row &top = fan.rows[4];
    const double radians = top.angle * std::numbers::pi / 180;
    const ui::PointF name {top.centre.x - 100 * std::cos(radians), top.centre.y - 100 * std::sin(radians)};
    const ui::PointF mirroredName {top.centre.x - 100 * std::cos(radians), top.centre.y + 100 * std::sin(radians)};
    EXPECT_TRUE(top.contains(name));
    EXPECT_FALSE(top.contains(mirroredName));
    EXPECT_NEAR(-100, top.upright(name).x, 1e-9);
    EXPECT_NEAR(0, top.upright(name).y, 1e-9);
    // The glass under it is turned the same way.
    ui::Path pill;
    pill.addRoundedRect(top.label, 12, 12);
    const ui::Path turned = pill.transformed(base::AffineTransform::fromRotation(top.angle)
                                             * base::AffineTransform::fromTranslate(top.centre.x, top.centre.y));
    EXPECT_TRUE(turned.contains(name));
    EXPECT_FALSE(turned.contains(mirroredName));

    const FanLayout mirrored = FanLayout::make(labels, 40, true);
    for (size_t i = 0; i < fan.rows.size(); ++i) {
        EXPECT_EQ(-fan.rows[i].centre.x, mirrored.rows[i].centre.x);
        EXPECT_EQ(-fan.rows[i].angle, mirrored.rows[i].angle);
        EXPECT_EQ(half + FanLayout::kLabelGap, mirrored.rows[i].label.x);
    }
    EXPECT_NEAR(-fan.bounds.right(), mirrored.bounds.x, 1e-9);

    EXPECT_EQ(0, FanLayout::capacity(40));
    EXPECT_EQ(10, FanLayout::capacity(640));
}

TEST(DockStackLayoutTest, AGridIsWiderThanTallAndScrollsWhatDoesNotFit)
{
    const GridLayout few = GridLayout::make(2, {1400, 800});
    EXPECT_EQ(3, few.columns);
    EXPECT_EQ(1, few.rows);
    EXPECT_FALSE(few.scrolls());
    EXPECT_EQ(3 * GridLayout::kCellWidth + 2 * GridLayout::kPadding, few.size.width);
    EXPECT_EQ(GridLayout::kHeaderHeight + GridLayout::kCellHeight + GridLayout::kPadding, few.size.height);

    const GridLayout wide = GridLayout::make(54, {1400, 800});
    EXPECT_EQ(9, wide.columns);
    EXPECT_EQ(6, wide.rows);
    EXPECT_EQ(6, wide.shownRows);
    EXPECT_EQ(ui::RectF({GridLayout::kPadding + GridLayout::kCellWidth, GridLayout::kCellHeight,
                         GridLayout::kCellWidth, GridLayout::kCellHeight}),
              wide.cell(10));

    const GridLayout many = GridLayout::make(400, {1400, 500});
    EXPECT_EQ(GridLayout::kMostColumns, many.columns);
    EXPECT_EQ(45, many.rows);
    EXPECT_EQ(4, many.shownRows);
    EXPECT_TRUE(many.scrolls());

    const GridLayout narrow = GridLayout::make(30, {260, 800});
    EXPECT_EQ(2, narrow.columns);
}

TEST(FolderThumbnailsTest, NamesTheSharedCachesFileForAPath)
{
    EXPECT_EQ("d41d8cd98f00b204e9800998ecf8427e", shell::FolderThumbnails::md5(""));
    EXPECT_EQ("900150983cd24fb0d6963f7d28e17f72", shell::FolderThumbnails::md5("abc"));
    EXPECT_EQ("57edf4a22be3c955ac49da2e2107b67a",
              shell::FolderThumbnails::md5("1234567890123456789012345678901234567890"
                                           "1234567890123456789012345678901234567890"));
    const std::string file = shell::FolderThumbnails::cacheFile("/tmp/a b.png", "large");
    EXPECT_TRUE(file.ends_with("/thumbnails/large/" + shell::FolderThumbnails::md5("file:///tmp/a%20b.png") + ".png"))
            << file;
}

TEST(FolderThumbnailsTest, LoadsAPictureNoLargerThanItIsShown)
{
    test::TemporaryDirectory directory;
    const std::string large = directory.filePath("large.png");
    ASSERT_TRUE(filled(1024, 512).savePng(large));
    const ui::Image shown = shell::FolderThumbnails::load(large);
    EXPECT_EQ(shell::FolderThumbnails::kSide, shown.width());
    EXPECT_EQ(shell::FolderThumbnails::kSide / 2, shown.height());
    EXPECT_EQ(kBlue.argb(), shown.pixel(10, 10).argb());

    const std::string small = directory.filePath("small.png");
    ASSERT_TRUE(filled(40, 20).savePng(small));
    EXPECT_EQ(40, shell::FolderThumbnails::load(small).width());

    // Its header alone says it is too large to decode.
    std::string bytes = *base::file::read(small);
    for (const size_t at : {16, 20}) {
        bytes[at] = 0;
        bytes[at + 1] = 0;
        bytes[at + 2] = char(0x75);
        bytes[at + 3] = char(0x30);
    }
    directory.write("huge.png", bytes);
    EXPECT_TRUE(shell::FolderThumbnails::load(directory.filePath("huge.png")).isNull());
    EXPECT_TRUE(shell::FolderThumbnails::load(directory.filePath("none.png")).isNull());
}

TEST(FolderThumbnailsTest, HoldsNoMoreThanTheMostAndThoseLookedUpLastTheLongest)
{
    test::TemporaryDirectory directory;
    const std::string picture = directory.filePath("picture.png");
    ASSERT_TRUE(filled(4, 4).savePng(picture));
    std::map<std::string, std::vector<shell::FolderEntry>> folders;
    for (const std::string name : {"a", "b"}) {
        std::filesystem::create_directories(directory.filePath(name));
        for (int i = 0; i < 210; ++i) {
            const std::string path = directory.filePath(name + "/" + std::to_string(i) + ".png");
            std::filesystem::copy_file(picture, path);
            folders[name].push_back(shell::readEntry(path));
        }
    }
    shell::FolderThumbnails thumbnails;
    const auto shown = [&](const shell::FolderEntry &entry) {
        return thumbnails.find(entry.path, entry.modified) != nullptr;
    };
    thumbnails.setSources({directory.filePath("a"), directory.filePath("b")});
    thumbnails.request(folders["a"]);
    ASSERT_TRUE(test::runUntil([&] { return thumbnails.count() == 210; }));
    EXPECT_TRUE(shown(folders["a"][0]));

    thumbnails.request(folders["b"]);
    ASSERT_TRUE(test::runUntil([&] {
        EXPECT_LE(thumbnails.count(), shell::FolderThumbnails::kMost);
        return shown(folders["b"].back());
    }));
    EXPECT_EQ(shell::FolderThumbnails::kMost, thumbnails.count());
    EXPECT_TRUE(shown(folders["a"][0]));
    EXPECT_FALSE(shown(folders["a"][1]));

    // Without its folder nothing of it stays, nor does what was being read.
    EXPECT_TRUE(thumbnails.setSources({directory.filePath("a")}));
    EXPECT_FALSE(shown(folders["b"].back()));
    EXPECT_LE(thumbnails.count(), size_t(210));
    thumbnails.request(folders["a"]);
    thumbnails.setSources({});
    test::runFor(std::chrono::milliseconds(200));
    EXPECT_EQ(0u, thumbnails.count());
}

TEST_F(DockStackTest, AFolderSitsBeforeTheTrashWithItsFirstEntriesPiledUp)
{
    fill(4);
    auto *dock = openDock(withFolder());
    const std::vector<DockIcon *> icons = dock->icons();
    ASSERT_EQ(4u, icons.size());
    DockIcon *icon = dock->folderIcon(folder);
    ASSERT_NE(nullptr, icon);
    EXPECT_EQ(icon, icons[2]);
    EXPECT_EQ(DockIcon::Kind::Folder, icon->kind());
    EXPECT_EQ(DockIcon::Kind::Trash, icons[3]->kind());
    EXPECT_EQ("Things", icon->toolTipText());
    EXPECT_EQ(3u, icon->stack().size());
    const double pitch = icons[3]->restIconRect().x - icon->restIconRect().x;
    EXPECT_EQ(70, pitch);

    dock->dock().folders().setDisplay(folder, DockFolder::Display::Folder);
    EXPECT_TRUE(icon->stack().empty());
    EXPECT_EQ("folder", icon->iconName());
}

TEST_F(DockStackTest, AClickFansAFewEntriesOutOfTheIconAndAPressElsewhereSendsThemBack)
{
    fill(4);
    auto *dock = openDock(withFolder());
    DockIcon *icon = dock->folderIcon(folder);
    const base::PointF centre = centreOf(dock, icon);
    EXPECT_EQ(nullptr, dock->stack());

    click(1, centre.x(), centre.y());
    DockStack *stack = dock->stack();
    ASSERT_NE(nullptr, stack);
    ASSERT_TRUE(stack->isOpen());
    EXPECT_EQ(DockFolder::View::Fan, stack->view());
    EXPECT_EQ(folder, stack->path());
    EXPECT_FALSE(stack->isMirrored());
    EXPECT_LT(stack->progress(), 1);
    // A tile that sends them back stands for the icon meanwhile.
    EXPECT_TRUE(icon->isStackOpen());
    EXPECT_FALSE(icon->isDimmed());
    // The entries and the row that opens the folder.
    ASSERT_EQ(5u, stack->entries().size());
    EXPECT_EQ("file 1.txt", stack->entries()[0].name);
    EXPECT_TRUE(stack->entries()[4].opener);
    EXPECT_EQ(folder, stack->entries()[4].path);
    shell::ShellWindow *popup =
            shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(stack->window()));
    ASSERT_NE(nullptr, popup);
    frame();
    // The names' glass waits for the rows to rest.
    EXPECT_TRUE(popup->surface()->backgroundBlurRect().isEmpty());
    ASSERT_TRUE(settleStack(dock));
    EXPECT_FALSE(popup->surface()->backgroundBlurRect().isEmpty());
    EXPECT_FALSE(stack->fanGlass().isEmpty());

    const base::Rect bounds = popup->geometry();
    EXPECT_LE(bounds.bottom(), kOutput.bottom());
    EXPECT_GE(bounds.y(), kMenuBar);
    // The rows rise from over the icon, each turned further.
    double previousBottom = bounds.height();
    double previousAngle = 0;
    for (size_t i = 0; i < stack->entries().size(); ++i) {
        const ui::RectF row = stack->bounds(i);
        EXPECT_LT(row.bottom(), previousBottom + 1e-9);
        EXPECT_GE(row.x, 0);
        EXPECT_GE(row.y, 0);
        EXPECT_LE(row.right(), bounds.width());
        EXPECT_GT(stack->angle(i), previousAngle);
        previousBottom = row.bottom();
        previousAngle = stack->angle(i);
    }
    stack->select(0);
    EXPECT_EQ(0, stack->selected());
    stack->select(99);
    EXPECT_EQ(4, stack->selected());
    frame();

    click(100, 200, 300);
    EXPECT_TRUE(test::runUntil([&] { return stack->isClosing() || !stack->window(); }));
    EXPECT_TRUE(stack->wasJustDismissed(folder));
    ASSERT_TRUE(stackGone(dock));
    EXPECT_FALSE(stack->isOpen());
    EXPECT_FALSE(icon->isStackOpen());
}

TEST_F(DockStackTest, APictureStandsForItsIconInTheFanAndOnThePile)
{
    ASSERT_TRUE(filled(40, 20).savePng(folder + "/a.png"));
    fill(2);
    auto *dock = openDock(withFolder());
    DockIcon *icon = dock->folderIcon(folder);
    ASSERT_EQ(3u, icon->stack().size());
    ASSERT_TRUE(test::runUntil([&] { return icon->stack()[0].image != nullptr; }));
    EXPECT_EQ(40, icon->stack()[0].image->width());
    EXPECT_EQ(nullptr, icon->stack()[1].image);

    const base::PointF centre = centreOf(dock, icon);
    click(1, centre.x(), centre.y());
    DockStack *stack = dock->stack();
    ASSERT_NE(nullptr, stack);
    ASSERT_EQ(4u, stack->entries().size());
    EXPECT_EQ("a.png", stack->entries()[0].name);
    ASSERT_NE(nullptr, stack->entries()[0].image);
    EXPECT_EQ(nullptr, stack->entries()[1].image);
    ASSERT_TRUE(settleStack(dock));
    stack->close(false);
}

// In the fan and in the grid.
class DockStackViewTest : public DockStackTest, public testing::WithParamInterface<const char *>
{
};

INSTANTIATE_TEST_SUITE_P(Views, DockStackViewTest, testing::Values("stack:fan:name", "stack:grid:name"));

// Nothing has asked for the last entry's picture before the folder opens.
TEST_F(DockStackTest, PicturesArrivingWhileItOpensLeaveItsWayOutAlone)
{
    fill(3);
    ASSERT_TRUE(filled(40, 20).savePng(folder + "/z.png"));
    auto *dock = openDock(withFolder());
    const base::PointF centre = centreOf(dock, dock->folderIcon(folder));
    click(1, centre.x(), centre.y());
    DockStack *stack = dock->stack();
    ASSERT_NE(nullptr, stack);
    ui::Window *window = stack->window();
    ASSERT_EQ("z.png", stack->entries()[3].name);
    ASSERT_EQ(nullptr, stack->entries()[3].image);

    // No frame is drawn meanwhile, so it cannot have come any further.
    ASSERT_TRUE(test::runUntil([&] { return stack->entries()[3].image != nullptr; }));
    EXPECT_EQ(window, stack->window());
    EXPECT_EQ(0, stack->progress());
    ASSERT_TRUE(settleStack(dock));
}

TEST_F(DockStackTest, AnOpenGridKeepsItsPlaceAsTheFolderChanges)
{
    fill(200);
    auto *dock = openDock(withFolder());
    const base::PointF centre = centreOf(dock, dock->folderIcon(folder));
    click(1, centre.x(), centre.y());
    DockStack *stack = dock->stack();
    ASSERT_NE(nullptr, stack);
    ASSERT_EQ(DockFolder::View::Grid, stack->view());

    // An entry more while it opens: it goes on from where it was.
    directory.write("Things/file 201.txt", "x");
    ASSERT_TRUE(test::runUntil([&] { return stack->entries().size() == 202; }));
    EXPECT_EQ(0, stack->progress());
    ASSERT_TRUE(settleStack(dock));

    stack->select(150);
    const std::string selected = stack->entries()[150].path;
    const double scrolled = stack->scrolled();
    EXPECT_GT(scrolled, 0);
    ui::Window *window = stack->window();
    // A file written to is still the same entry.
    directory.write("Things/file 3.txt", "more");
    test::runFor(std::chrono::milliseconds(400));
    EXPECT_EQ(window, stack->window());

    directory.write("Things/file 0.txt", "x");
    ASSERT_TRUE(test::runUntil([&] { return stack->entries().size() == 203; }));
    frame();
    EXPECT_EQ(1, stack->progress());
    EXPECT_EQ(selected, stack->entries()[size_t(stack->selected())].path);
    EXPECT_NEAR(scrolled, stack->scrolled(), GridLayout::kCellHeight);
}

TEST_F(DockStackTest, ManyEntriesComeUpInAGridOnGlassThatGrowsFromTheIcon)
{
    fill(14);
    auto *dock = openDock(withFolder());
    DockIcon *icon = dock->folderIcon(folder);
    const base::PointF centre = centreOf(dock, icon);

    click(1, centre.x(), centre.y());
    DockStack *stack = dock->stack();
    ASSERT_NE(nullptr, stack);
    ASSERT_TRUE(stack->isOpen());
    EXPECT_EQ(DockFolder::View::Grid, stack->view());
    ASSERT_EQ(15u, stack->entries().size());
    EXPECT_TRUE(stack->entries()[14].opener);
    shell::ShellWindow *popup =
            shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(stack->window()));
    ASSERT_NE(nullptr, popup);
    frame();
    ASSERT_TRUE(popup->surface()->glass().enabled);
    const base::Rect small = popup->surface()->backgroundBlurRect();
    ASSERT_TRUE(settleStack(dock));
    const base::Rect whole = popup->surface()->backgroundBlurRect();
    EXPECT_LT(small.width(), whole.width());
    EXPECT_EQ(int(5 * GridLayout::kCellWidth + 2 * GridLayout::kPadding), whole.width());
    // Three rows of five under the folder's name.
    EXPECT_EQ(int(GridLayout::kHeaderHeight + 3 * GridLayout::kCellHeight + GridLayout::kPadding), whole.height());
    EXPECT_EQ(stack->bounds(0).y, stack->bounds(4).y);
    EXPECT_EQ(stack->bounds(0).y + GridLayout::kCellHeight, stack->bounds(5).y);
    // Its arrow points at the icon from above the dock.
    const base::Rect bounds = popup->geometry();
    EXPECT_LT(bounds.x(), centre.x());
    EXPECT_GT(bounds.right(), centre.x());
    EXPECT_LE(bounds.bottom(), dock->window()->geometry().y() + dock->panelRect().y());
    stack->select(0);
    stack->select(7);
    EXPECT_EQ(7, stack->selected());
    frame();

    stack->close();
    ASSERT_TRUE(stackGone(dock));
}

TEST_F(DockStackTest, AnEntryPulledOutOfTheFanIsCarriedAwayAsAFile)
{
    fill(3);
    auto *dock = openDock(withFolder());
    DockIcon *icon = dock->folderIcon(folder);
    const base::PointF centre = centreOf(dock, icon);
    click(1, centre.x(), centre.y());
    DockStack *stack = dock->stack();
    ASSERT_NE(nullptr, stack);
    ASSERT_TRUE(settleStack(dock));
    shell::ShellWindow *popup =
            shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(stack->window()));
    ASSERT_NE(nullptr, popup);
    const ui::RectF row = stack->bounds(1);
    const base::PointF held(popup->geometry().x() + row.x + row.width / 2,
                            popup->geometry().y() + row.y + row.height / 2);
    const base::PointF trash = centreOf(dock, dock->trashIcon());

    beginDrag(100, held, {held.x() + 80, held.y() - 40});
    ASSERT_TRUE(seat.drag()->active());
    EXPECT_TRUE(stack->isDragging());
    // The others go back while it is carried.
    EXPECT_TRUE(stack->isClosing());
    ASSERT_TRUE(test::runUntil([&] {
        frame();
        return !icon->isStackOpen();
    }));
    EXPECT_NE(nullptr, stack->window());
    move(200, trash.x(), trash.y());
    EXPECT_TRUE(dock->trashIcon()->isDropHover());
    EXPECT_TRUE(seat.drag()->targetAcceptsDrop());
    release(201);
    ASSERT_TRUE(test::runUntil([&] { return !seat.drag()->busy() && !stack->window(); }));
    EXPECT_FALSE(stack->isDragging());
}

TEST_P(DockStackViewTest, AnEntryDroppedWhereItsFolderWasOpenLandsBehindIt)
{
    fill(3);
    auto desktop = std::make_unique<shell::ShellWindow>(shell.get(), wm::WindowRole::Desktop);
    auto content = std::make_unique<DropView>();
    DropView *behind = content.get();
    desktop->setContentView(std::move(content));
    desktop->setGeometry(kOutput);
    desktop->show();
    auto *dock = openDock(withFolder(GetParam()));
    const base::PointF centre = centreOf(dock, dock->folderIcon(folder));
    click(1, centre.x(), centre.y());
    DockStack *stack = dock->stack();
    ASSERT_NE(nullptr, stack);
    ASSERT_TRUE(settleStack(dock));
    const base::Rect popup =
            shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(stack->window()))->geometry();
    const auto middle = [&](size_t index) {
        const ui::RectF row = stack->bounds(index);
        return base::PointF(popup.x() + row.x + row.width / 2, popup.y() + row.y + row.height / 2);
    };
    const base::PointF held = middle(0);
    const base::PointF dropped = middle(2);
    beginDrag(100, held, {held.x() + 40, held.y() - 40});
    ASSERT_TRUE(seat.drag()->active());
    move(200, dropped.x(), dropped.y());
    move(201, dropped.x() + 1, dropped.y());
    EXPECT_TRUE(seat.drag()->targetAcceptsDrop());
    release(202);
    ASSERT_TRUE(stackGone(dock));
    EXPECT_EQ(1, behind->drops);
}

TEST_P(DockStackViewTest, TheWayIntoTheFolderIsNotCarriedAway)
{
    fill(3);
    auto *dock = openDock(withFolder(GetParam()));
    const base::PointF centre = centreOf(dock, dock->folderIcon(folder));
    click(1, centre.x(), centre.y());
    DockStack *stack = dock->stack();
    ASSERT_NE(nullptr, stack);
    ASSERT_TRUE(settleStack(dock));
    ASSERT_TRUE(stack->entries()[3].opener);
    const base::Rect popup =
            shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(stack->window()))->geometry();
    const ui::RectF row = stack->bounds(3);
    const base::PointF held(popup.x() + row.x + row.width / 2, popup.y() + row.y + row.height / 2);
    beginDrag(100, held, {held.x() + 80, held.y() - 40});
    test::processPendingEvents();
    EXPECT_FALSE(seat.drag()->active());
    EXPECT_FALSE(stack->isDragging());
    EXPECT_TRUE(stack->isOpen());
    release(200);
}

TEST_F(DockStackTest, FilesThatWouldOverfillTheDockAreRefused)
{
    auto *dock = openDock(withFolder());
    std::string uris;
    for (int i = 0; i < shell::DockFolders::kMost; ++i) {
        const std::string name = "loose " + std::to_string(i) + ".txt";
        directory.write(name, "x");
        uris += base::url::fromLocalFile(directory.filePath(name)) + "\n";
    }
    auto window = std::make_unique<shell::ShellWindow>(shell.get(), wm::WindowRole::Panel);
    auto content = std::make_unique<DragSourceView>(uris);
    DragSourceView *source = content.get();
    window->setContentView(std::move(content));
    window->setGeometry(base::Rect(0, 0, 200, kMenuBar));
    window->show();
    frame();

    const base::PointF trash = centreOf(dock, dock->trashIcon());
    const base::PointF edge(trash.x() - 40, trash.y());
    beginDrag(1, {50, 10}, {edge.x(), edge.y() - 300});
    move(10, edge.x(), edge.y());
    test::runFor(std::chrono::milliseconds(200));
    move(11, edge.x() + 1, edge.y());
    EXPECT_LT(dock->folderPresentation()->placeholder(), 0);
    release(20);
    ASSERT_TRUE(test::runUntil([&] { return !source->finished.empty(); }));
    EXPECT_EQ(ui::NoAction, source->finished.front());
    EXPECT_EQ(1, dock->dock().folders().count());
}

TEST_F(DockStackTest, AFanShowsItsFirstEntriesAndSaysHowManyMoreThereAre)
{
    fill(20);
    auto *dock = openDock(withFolder("stack:fan:name"));
    const base::PointF centre = centreOf(dock, dock->folderIcon(folder));
    click(1, centre.x(), centre.y());
    DockStack *stack = dock->stack();
    ASSERT_NE(nullptr, stack);
    EXPECT_EQ(DockFolder::View::Fan, stack->view());
    // As many as the screen has room for, and never more than the most.
    const size_t shown = stack->entries().size() - 1;
    EXPECT_GT(shown, size_t(3));
    EXPECT_LE(shown, size_t(FanLayout::kMostEntries));
    EXPECT_TRUE(stack->entries().back().opener);
    EXPECT_EQ(std::to_string(20 - shown) + " More in Files", stack->entries().back().name);
    stack->close(false);
}

TEST_F(DockStackTest, TheViewAskedForIsTheOneShownAndAListIsAMenu)
{
    fill(3);
    auto *dock = openDock(withFolder("stack:grid:name"));
    DockIcon *icon = dock->folderIcon(folder);
    const base::PointF centre = centreOf(dock, icon);
    click(1, centre.x(), centre.y());
    ASSERT_NE(nullptr, dock->stack());
    EXPECT_EQ(DockFolder::View::Grid, dock->stack()->view());
    dock->stack()->close(false);
    EXPECT_EQ(nullptr, dock->stack()->window());

    dock->dock().folders().setView(folder, DockFolder::View::List);
    test::runFor(std::chrono::milliseconds(400));
    click(1000, centre.x(), centre.y());
    EXPECT_FALSE(dock->stack()->isOpen());
    ASSERT_NE(nullptr, dock->openMenu());
    dock->openMenu()->close();
}

TEST_F(DockStackTest, AFileHeldBesideAFolderIsKeptAndOneHeldOverItGoesIn)
{
    directory.write("loose.txt", "x");
    const std::string file = directory.filePath("loose.txt");
    auto *dock = openDock(withFolder());
    auto window = std::make_unique<shell::ShellWindow>(shell.get(), wm::WindowRole::Panel);
    auto content = std::make_unique<DragSourceView>("file://" + file + "\n");
    DragSourceView *source = content.get();
    window->setContentView(std::move(content));
    window->setGeometry(base::Rect(0, 0, 200, kMenuBar));
    window->show();
    frame();

    DockIcon *icon = dock->folderIcon(folder);
    const base::PointF centre = centreOf(dock, icon);
    const base::PointF trash = centreOf(dock, dock->trashIcon());
    const base::PointF edge(trash.x() - 40, trash.y());
    beginDrag(1, {50, 10}, {centre.x(), centre.y() - 300});
    move(10, centre.x(), centre.y());
    test::runFor(std::chrono::milliseconds(100));
    move(11, centre.x() + 1, centre.y());
    // Over the folder's middle it would go into the folder.
    EXPECT_TRUE(icon->isDropHover());
    shell::DockPresentation *presentation = dock->folderPresentation();
    EXPECT_LT(presentation->placeholder(), 0);

    move(12, edge.x(), edge.y());
    ASSERT_TRUE(test::runUntil([&] { return presentation->placeholder() == 1; }));
    move(13, edge.x() + 1, edge.y());
    EXPECT_FALSE(icon->isDropHover());
    EXPECT_TRUE(seat.drag()->targetAcceptsDrop());
    release(20);
    ASSERT_TRUE(test::runUntil([&] { return !source->finished.empty(); }));
    ASSERT_EQ(2, dock->dock().folders().count());
    EXPECT_EQ(file, dock->dock().folders().at(1).path);
    ASSERT_TRUE(test::runUntil([&] { return dock->dock().folders().at(1).listed; }));
    EXPECT_TRUE(dock->dock().folders().at(1).file);
    settle(dock);
    EXPECT_NE(nullptr, dock->folderIcon(file));
}

TEST_F(DockStackTest, AFileOnlyCopiedByItsSourceIsTakenAsACopy)
{
    directory.write("loose.txt", "x");
    auto *dock = openDock(withFolder());
    auto window = std::make_unique<shell::ShellWindow>(shell.get(), wm::WindowRole::Panel);
    auto content = std::make_unique<DragSourceView>("file://" + directory.filePath("loose.txt") + "\n");
    DragSourceView *source = content.get();
    window->setContentView(std::move(content));
    window->setGeometry(base::Rect(0, 0, 200, kMenuBar));
    window->show();
    frame();

    DockIcon *icon = dock->folderIcon(folder);
    const base::PointF centre = centreOf(dock, icon);
    for (const auto &[actions, taken] : {std::pair<uint32_t, ui::DropAction> {ui::CopyAction, ui::CopyAction},
                                         {ui::CopyAction | ui::MoveAction, ui::MoveAction}}) {
        source->actions = actions;
        source->finished.clear();
        beginDrag(1, {50, 10}, {centre.x(), centre.y() - 300});
        move(10, centre.x(), centre.y());
        ASSERT_TRUE(test::runUntil([&] { return icon->isDropHover(); }));
        EXPECT_TRUE(seat.drag()->targetAcceptsDrop());
        release(20);
        ASSERT_TRUE(test::runUntil([&] { return !source->finished.empty(); }));
        EXPECT_EQ(taken, source->finished.front());
    }
}

TEST_F(DockStackTest, AFolderDroppedBesideTheTrashIsKeptAndOneDraggedOffLeaves)
{
    auto *dock = openDock("[Dock]\nPinned=files\nFolders=@Invalid()\n");
    EXPECT_EQ(0, dock->dock().folders().count());
    auto window = std::make_unique<shell::ShellWindow>(shell.get(), wm::WindowRole::Panel);
    auto content = std::make_unique<DragSourceView>("file://" + folder + "\n");
    DragSourceView *source = content.get();
    window->setContentView(std::move(content));
    window->setGeometry(base::Rect(0, 0, 200, kMenuBar));
    window->show();
    frame();

    const base::PointF trash = centreOf(dock, dock->trashIcon());
    const base::PointF edge(trash.x() - 40, trash.y());
    beginDrag(1, {50, 10}, {edge.x(), edge.y() - 300});
    move(10, edge.x(), edge.y());
    shell::DockPresentation *presentation = dock->folderPresentation();
    ASSERT_TRUE(test::runUntil([&] { return presentation->placeholder() == 0; }));
    move(11, edge.x() + 1, edge.y());
    EXPECT_TRUE(seat.drag()->targetAcceptsDrop());
    release(20);
    ASSERT_TRUE(test::runUntil([&] { return !source->finished.empty(); }));
    ASSERT_EQ(1, dock->dock().folders().count());
    EXPECT_EQ(folder, dock->dock().folders().at(0).path);
    EXPECT_FALSE(presentation->isDragging());
    settle(dock);
    DockIcon *icon = dock->folderIcon(folder);
    ASSERT_NE(nullptr, icon);
    shell::waitForFileThread();
    EXPECT_EQ(base::Settings(directory.filePath("shell.conf")).stringListValue("Dock/Folders"),
              (std::vector<std::string> {folder}));

    const base::PointF centre = centreOf(dock, icon);
    beginDrag(30, centre, {centre.x(), centre.y() - 60});
    ASSERT_TRUE(seat.drag()->active());
    EXPECT_TRUE(icon->isDragHidden());
    move(40, centre.x(), centre.y() - 250);
    release(41);
    EXPECT_FALSE(seat.drag()->busy());
    EXPECT_EQ(0, dock->dock().folders().count());
}
