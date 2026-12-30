// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <functional>
#include <map>
#include <tuple>

#include <linux/input-event-codes.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include "compositor/compositor.h"
#include "compositor/menu_model.h"
#include "compositor/surface.h"
#include "dbus_test_client.h"
#include "fake_renderer.h"
#include "input/input_manager.h"
#include "input/seat.h"
#include "loop_test_util.h"
#include "scene/node.h"
#include "scene/scene.h"
#include "shell/menubar/app_menus_view.h"
#include "shell/shell.h"
#include "shell/shell_data.h"
#include "shell/shell_host.h"
#include "shell/shell_window.h"
#include "shell/menubar/application_menu.h"
#include "shell/menubar/bar_item.h"
#include "shell/menubar/dbus_menu.h"
#include "shell/menubar/menu_bar.h"
#include "shell_test_util.h"
#include "temporary_directory.h"
#include "ui/embedded_window.h"
#include "ui/menu.h"
#include "wm/window.h"
#include "wm/window_manager.h"

using namespace cutefish;
namespace dbus = base::dbus;

namespace {

input::Timestamp at(int ms)
{
    return input::Timestamp(std::chrono::milliseconds(ms));
}

const base::Rect kOutput(0, 0, 1440, 960);

using Layout = std::tuple<int32_t, dbus::VariantMap, std::vector<dbus::Variant>>;

dbus::Variant layout(int32_t id, dbus::VariantMap properties, std::vector<dbus::Variant> children = {})
{
    return dbus::Variant(Layout(id, std::move(properties), std::move(children)));
}

class FakeMainMenu : public compositor::MenuModel
{
public:
    FakeMainMenu()
    {
        m_items[0].hasSubmenu = true;
        m_items[0].childrenLoaded = true;
    }

    void add(int32_t parent, int32_t id, const std::string &label,
             compositor::MenuItem::Role role = compositor::MenuItem::Role::None)
    {
        compositor::MenuItem &item = m_items[id];
        item.id = id;
        item.parent = parent;
        item.label = label;
        item.role = role;
        compositor::MenuItem &above = m_items[parent];
        above.children.push_back(id);
        above.hasSubmenu = true;
        above.childrenLoaded = true;
    }

    void setShortcut(int32_t id, std::vector<std::string> keys) { m_items[id].shortcut = {std::move(keys)}; }
    void setEnabled(int32_t id, bool enabled) { m_items[id].enabled = enabled; }

    void rename(int32_t id, const std::string &label)
    {
        m_items[id].label = label;
        itemChanged(id);
    }

    void insert(int32_t parent, int32_t id, const std::string &label)
    {
        add(parent, id, label);
        menuUpdated(parent);
    }

    void remove(int32_t id)
    {
        const int32_t parent = m_items[id].parent;
        std::erase(m_items[parent].children, id);
        menuUpdated(parent);
        m_items.erase(id);
    }

    int prepared(int32_t id) const { return int(std::count(m_prepared.begin(), m_prepared.end(), id)); }
    int closedCount(int32_t id) const { return int(std::count(m_closed.begin(), m_closed.end(), id)); }

    const compositor::MenuItem *item(int32_t id) const override
    {
        const auto it = m_items.find(id);
        return it == m_items.end() ? nullptr : &it->second;
    }
    void refresh(int32_t) override { }
    void prepare(int32_t id) override
    {
        m_prepared.push_back(id);
        menuUpdated(id);
    }
    void opened(int32_t) override { }
    void closed(int32_t id) override { m_closed.push_back(id); }
    void activate(int32_t id) override { activated.push_back(id); }

    std::vector<int32_t> activated;

private:
    std::map<int32_t, compositor::MenuItem> m_items;
    std::vector<int32_t> m_prepared;
    std::vector<int32_t> m_closed;
};

dbus::Variant label(const std::string &text)
{
    return dbus::Variant(text);
}

dbus::Variant submenu()
{
    return dbus::Variant(std::string("submenu"));
}

class FakeMenuExporter
{
public:
    FakeMenuExporter(dbus::Connection *bus, const std::string &path)
        : object(bus, path, "com.canonical.dbusmenu")
    {
        object.addMethod("GetLayout", "iias", "u(ia{sv}av)", [this](dbus::MethodCall &call) {
            int32_t parent = 0;
            int32_t depth = 0;
            std::vector<std::string> names;
            call.read(parent, depth, names);
            calls.push_back("GetLayout " + std::to_string(parent));
            const auto it = layouts.find(parent);
            if (it == layouts.end()) {
                call.replyError("com.canonical.dbusmenu.Error", "No such item");
                return;
            }
            call.replyWith({dbus::Variant(revision), it->second});
        });
        object.addMethod("AboutToShow", [this](int32_t id) {
            calls.push_back("AboutToShow " + std::to_string(id));
            return false;
        });
        object.addMethod("Event", "isvu", "", [this](dbus::MethodCall &call) {
            int32_t id = 0;
            std::string event;
            call.read(id, event);
            calls.push_back("Event " + std::to_string(id) + " " + event);
            call.reply();
            if (onEvent)
                onEvent(id, event);
        });
        object.addSignal("LayoutUpdated", "ui");
        object.addSignal("ItemsPropertiesUpdated", "a(ia{sv})a(ias)");
        object.addSignal("ItemActivationRequested", "iu");
        EXPECT_TRUE(object.publish());
    }

    int count(const std::string &what) const { return int(std::count(calls.begin(), calls.end(), what)); }
    bool called(const std::string &what) const { return count(what) > 0; }
    int openedEvents() const
    {
        return int(std::count_if(calls.begin(), calls.end(),
                                 [](const std::string &call) { return call.ends_with(" opened"); }));
    }

    void layoutUpdated(int32_t parent = 0) { object.emitSignal("LayoutUpdated", ++revision, parent); }

    dbus::Object object;
    std::map<int32_t, dbus::Variant> layouts;
    std::vector<std::string> calls;
    uint32_t revision = 1;
    std::function<void(int32_t id, const std::string &event)> onEvent;
};

std::shared_ptr<FakeMainMenu> desktopMenus()
{
    auto menu = std::make_shared<FakeMainMenu>();
    menu->add(0, 1, "File");
    menu->add(1, 10, "New Window");
    menu->add(1, 11, "New Folder");
    menu->add(1, 13, "Properties");
    menu->add(0, 2, "Edit");
    menu->add(2, 20, "Undo");
    menu->add(2, 21, "Select All");
    return menu;
}

class TestBar final : public shell::Component, public shell::BarContext
{
public:
    explicit TestBar(shell::Shell *shell)
    {
        window = std::make_unique<shell::ShellWindow>(shell, wm::WindowRole::Panel);
        window->setFocusPolicy(wm::FocusPolicy::NoFocus);
        window->window()->setBackgroundColor(ui::Color {0, 0, 0, 0});
        auto root = std::make_unique<Root>(this);
        this->root = root.get();
        slot = root->addChild<ui::View>();
        slot->setClipsChildren(true);
        window->setContentView(std::move(root));
        window->setGeometry({0, 0, kOutput.width(), 32});
        window->setExclusiveZone(wm::ScreenEdge::Top, 32);
        window->show();
    }

    ~TestBar() override
    {
        if (appMenus)
            std::unique_ptr<ui::View> gone = slot->takeChild(appMenus);
        window.reset();
    }

    void setAppMenus(std::unique_ptr<shell::MenuBarAppMenus> bar)
    {
        appMenus = bar.get();
        slot->addChild(std::move(bar));
        root->requestLayout();
    }

    shell::MenuBarAppMenusHost host(shell::MenuBar *menuBar)
    {
        shell::MenuBarAppMenusHost host;
        host.bar = this;
        host.menuBar = menuBar;
        host.closePanels = [this] { ++panelCloses; };
        host.closeTrayMenu = [this] { ++trayCloses; };
        host.availableGeometry = [] { return ui::RectF {0, 32, double(kOutput.width()), double(kOutput.height() - 32)}; };
        return host;
    }

    bool lightContents() const override { return light; }

    std::unique_ptr<shell::ShellWindow> window;
    ui::View *slot = nullptr;
    shell::MenuBarAppMenus *appMenus = nullptr;
    bool light = false;
    int panelCloses = 0;
    int trayCloses = 0;

private:
    class Root final : public ui::View
    {
    public:
        explicit Root(TestBar *bar)
            : m_bar(bar)
        {
        }

        bool acceptsPointer() const override { return true; }

    protected:
        void layout() override
        {
            m_bar->slot->setGeometry({0, 0, 1000, geometry().height});
            if (m_bar->appMenus)
                m_bar->appMenus->setGeometry({0, 0, 1000, geometry().height});
        }

        void pointerPress(const ui::PointerEvent &) override
        {
            if (m_bar->appMenus)
                m_bar->appMenus->closeMenu();
        }

    private:
        TestBar *m_bar;
    };

    Root *root = nullptr;
};

class AppMenusTest : public testing::Test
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
    test::FakeApplications *applications = nullptr;
    test::FakeTaskWindows *windows = nullptr;
    std::unique_ptr<shell::Shell> shell;
    std::unique_ptr<shell::MenuBar> menuBar;
    TestBar *bar = nullptr;
    shell::AppMenusView *view = nullptr;
    int time = 0;
    base::PointF lastClick {-100, -100};
    uint32_t lastButton = 0;
    int matcherRequests = 0;

    void SetUp() override
    {
        scene.setSize(kOutput.size());
        manager.setOutputBounds(kOutput);
        input.setBounds(kOutput.size());
        input.setEventSink(&manager);
        shell::ShellEnvironment environment {&compositor, &manager, &seat};
        // Controls stand for the Control key, in the accelerators' flags.
        environment.shortcutMatcher = [this](uint32_t keysym, uint32_t pressedModifiers, uint32_t) {
            ++matcherRequests;
            return shell::ShellEnvironment::ShortcutMatcher(
                    [keysym, pressedModifiers](const std::string &key, uint32_t modifiers) {
                        uint32_t wanted = 0;
                        if (modifiers & ui::ShiftModifier)
                            wanted |= 1;
                        if (modifiers & ui::ControlModifier)
                            wanted |= 2;
                        return key.size() == 1 && std::tolower(key[0]) == int(std::tolower(int(keysym)))
                                && wanted == pressedModifiers;
                    });
        };
        environment.bus = dbus::Connection::session(core::mainLoop());
        environment.servicesSettings = directory.filePath("services.conf");
        shell = std::make_unique<shell::Shell>(environment);
        auto apps = std::make_unique<test::FakeApplications>();
        applications = apps.get();
        applications->addSimple("terminal", "Terminal", "utilities-terminal");
        applications->scan();
        shell->setApplications(std::move(apps));
        auto tasks = std::make_unique<test::FakeTaskWindows>();
        windows = tasks.get();
        shell->setTaskWindows(std::move(tasks));
        menuBar = std::make_unique<shell::MenuBar>(environment.bus, nullptr, nullptr,
                                                   directory.filePath("shell.conf"));
        ASSERT_TRUE(menuBar->registerServices());
        bar = shell->addComponent(std::make_unique<TestBar>(shell.get()));
        auto appMenus = std::make_unique<shell::AppMenusView>(shell.get(), bar->host(menuBar.get()));
        view = appMenus.get();
        bar->setAppMenus(std::move(appMenus));
        frame();
    }

    void TearDown() override
    {
        shell.reset();
        menuBar.reset();
        seat.shutdown();
    }

    void frame()
    {
        test::processPendingEvents();
        compositor.updateTextures(renderer);
    }

    void move(double x, double y) { input.onPointerMotionAbsolute(at(time += 5), {x, y}); }

    void click(double x, double y, uint32_t button = BTN_LEFT)
    {
        // Two clicks on one spot within the toolkit's 400 ms are a double click.
        if (button == lastButton && std::abs(x - lastClick.x()) < 8 && std::abs(y - lastClick.y()) < 8)
            test::runFor(std::chrono::milliseconds(420));
        lastClick = {x, y};
        lastButton = button;
        move(x, y);
        input.onPointerButton(at(time += 5), button, true);
        input.onPointerButton(at(time += 5), button, false);
        frame();
    }

    void key(uint32_t code)
    {
        input.onKey(at(time += 5), code, true);
        input.onKey(at(time += 5), code, false);
        frame();
    }

    std::vector<std::string> titles() const
    {
        std::vector<std::string> result;
        for (const shell::AppMenusModel::Row &row : view->model().rows())
            result.push_back(row.title);
        return result;
    }

    ui::RectF entryRect(size_t index) const { return view->entry(index)->geometry(); }

    base::PointF entryCentre(size_t index) const
    {
        const ui::RectF rect = entryRect(index);
        return {rect.x + rect.width / 2, rect.y + rect.height / 2};
    }

    std::optional<base::Rect> menuBounds() const
    {
        ui::Menu *menu = view->openMenu();
        if (!menu || !menu->window())
            return std::nullopt;
        shell::ShellWindow *window =
                shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(menu->window()));
        if (!window || !window->wmWindow())
            return std::nullopt;
        return window->wmWindow()->bounds();
    }

    std::unique_ptr<shell::ShellWindow> showDesktop(const std::shared_ptr<FakeMainMenu> &menu)
    {
        auto desktop = std::make_unique<shell::ShellWindow>(shell.get(), wm::WindowRole::Desktop);
        desktop->setGeometry(kOutput);
        desktop->surface()->setMainMenu(menu);
        desktop->show();
        EXPECT_TRUE(test::runUntil([this] { return view->model().count() == 4; }));
        frame();
        return desktop;
    }

    void showTerminal(test::DBusTestClient &application, size_t count)
    {
        shell::TaskWindow terminal;
        terminal.appId = "terminal";
        terminal.title = "Terminal window";
        terminal.pid = 4242;
        terminal.menuService = application.connection->uniqueName();
        terminal.menuPath = "/MenuBar";
        windows->setActive(windows->add(terminal));
        ASSERT_TRUE(test::runUntil([&] { return view->model().count() == count; }));
        frame();
    }

    void chooseFirstRow()
    {
        key(KEY_DOWN);
        key(KEY_ENTER);
    }
};

} // namespace

TEST_F(AppMenusTest, TheUserEntryAloneWithNothingFocusedAndNoDesktopMenu)
{
    EXPECT_TRUE(view->model().isDesktop());
    ASSERT_EQ(titles(), (std::vector<std::string> {"", "Desktop"}));
    EXPECT_EQ(shell::AppMenusModel::Kind::User, view->model().rows()[0].kind);
    EXPECT_EQ(shell::AppMenusModel::Kind::Application, view->model().rows()[1].kind);

    EXPECT_EQ(ui::RectF(0, 0, 46, 32), entryRect(0));
    EXPECT_EQ(9, view->entry(0)->leftInset());
    EXPECT_EQ(3, view->entry(0)->rightInset());
    EXPECT_EQ(46, entryRect(1).x);
    EXPECT_EQ(3, view->entry(1)->leftInset());
}

TEST_F(AppMenusTest, TheDesktopOffersOnlyToHideTheOthers)
{
    ASSERT_TRUE(view->model().isDesktop());
    click(entryCentre(1).x(), 16);
    ASSERT_EQ(1, view->currentIndex());
    const auto desktop = menuBounds();
    ASSERT_TRUE(desktop);
    chooseFirstRow();
    ASSERT_FALSE(windows->requests.empty());
    EXPECT_EQ("hideOthers 0", windows->requests.back());

    // An application has two more entries and a separator, also after the desktop.
    shell::TaskWindow terminal;
    terminal.appId = "terminal";
    terminal.title = "Terminal window";
    terminal.pid = 4242;
    const uint64_t id = windows->add(terminal);
    windows->setActive(id);
    ASSERT_TRUE(test::runUntil([&] { return !view->model().isDesktop(); }));
    frame();
    click(entryCentre(1).x(), 16);
    ASSERT_EQ(1, view->currentIndex());
    const auto application = menuBounds();
    ASSERT_TRUE(application);
    EXPECT_GT(application->height(), desktop->height() + 40);
    chooseFirstRow();
    EXPECT_EQ("hideApplication " + std::to_string(id), windows->requests.back());
}

TEST_F(AppMenusTest, TheUserMenuOpensUnderItsPlateAndClosesOnASecondClick)
{
    click(entryCentre(0).x(), 16);
    ASSERT_EQ(0, view->currentIndex());
    EXPECT_TRUE(view->entry(0)->isChecked());
    EXPECT_EQ(1, bar->panelCloses);
    EXPECT_EQ(1, bar->trayCloses);
    ui::Menu *menu = view->openMenu();
    ASSERT_NE(nullptr, menu);
    EXPECT_TRUE(menu->isOpen());
    const auto bounds = menuBounds();
    ASSERT_TRUE(bounds);
    EXPECT_EQ(9, bounds->x());
    EXPECT_EQ(38, bounds->y());
    EXPECT_EQ(1u, manager.popupGrabs().size());

    click(entryCentre(0).x(), 16);
    EXPECT_EQ(-1, view->currentIndex());
    EXPECT_FALSE(menu->isOpen());
    EXPECT_FALSE(view->entry(0)->isChecked());
    EXPECT_TRUE(manager.popupGrabs().empty());

    click(entryCentre(0).x(), 16);
    ASSERT_EQ(0, view->currentIndex());
    input.onPointerButton(at(time += 5), BTN_LEFT, true);
    input.onPointerButton(at(time += 5), BTN_LEFT, false);
    frame();
    EXPECT_EQ(-1, view->currentIndex());
    EXPECT_FALSE(menu->isOpen());
    EXPECT_TRUE(manager.popupGrabs().empty());

    click(entryCentre(0).x(), 16, BTN_RIGHT);
    EXPECT_EQ(-1, view->currentIndex());

    click(entryCentre(0).x(), 16);
    ASSERT_EQ(0, view->currentIndex());
    key(KEY_ESC);
    EXPECT_EQ(-1, view->currentIndex());
    EXPECT_FALSE(view->entry(0)->isChecked());
    click(entryCentre(0).x(), 16);
    ASSERT_EQ(0, view->currentIndex());
    click(1200, 16);
    EXPECT_EQ(-1, view->currentIndex());
    click(entryCentre(0).x(), 16);
    ASSERT_EQ(0, view->currentIndex());
    click(700, 500);
    EXPECT_EQ(-1, view->currentIndex());
    EXPECT_TRUE(manager.popupGrabs().empty());
}

TEST_F(AppMenusTest, TheDesktopShowsItsMainMenu)
{
    const std::shared_ptr<FakeMainMenu> menu = desktopMenus();
    const auto desktop = showDesktop(menu);
    ASSERT_EQ(titles(), (std::vector<std::string> {"", "Desktop", "File", "Edit"}));
    const double file = entryRect(2).x;
    EXPECT_EQ(entryRect(1).x + entryRect(1).width, file);

    click(entryCentre(2).x(), 16);
    ASSERT_EQ(2, view->currentIndex());
    EXPECT_EQ(1, menu->prepared(1));
    const auto bounds = menuBounds();
    ASSERT_TRUE(bounds);
    EXPECT_EQ(int(std::lround(file + 3)), bounds->x());
    EXPECT_EQ(38, bounds->y());

    move(entryCentre(3).x(), 16);
    frame();
    ASSERT_EQ(3, view->currentIndex());
    EXPECT_FALSE(view->entry(2)->isChecked());
    EXPECT_TRUE(view->entry(3)->isChecked());
    EXPECT_EQ(int(std::lround(entryRect(3).x + 3)), menuBounds()->x());
    EXPECT_EQ(1u, manager.popupGrabs().size());
    EXPECT_EQ(1, menu->closedCount(1));
    EXPECT_EQ(1, menu->prepared(2));

    key(KEY_RIGHT);
    EXPECT_EQ(0, view->currentIndex());
    key(KEY_LEFT);
    EXPECT_EQ(3, view->currentIndex());
    key(KEY_LEFT);
    EXPECT_EQ(2, view->currentIndex());
    EXPECT_EQ(1u, manager.popupGrabs().size());

    key(KEY_DOWN);
    key(KEY_ENTER);
    EXPECT_EQ(-1, view->currentIndex());
    EXPECT_TRUE(manager.popupGrabs().empty());
    EXPECT_EQ(std::vector<int32_t> {10}, menu->activated);

    move(entryCentre(2).x(), 16);
    move(entryCentre(3).x(), 16);
    EXPECT_EQ(-1, view->currentIndex());
}

// A key press that asks for an enabled item's key equivalent, at any depth,
// lights its top-level title for as long as that key is held.
TEST_F(AppMenusTest, AKeyEquivalentLightsTheTitleOfItsMenuWhileHeld)
{
    const std::shared_ptr<FakeMainMenu> menu = desktopMenus();
    menu->setShortcut(20, {"Control", "z"});
    menu->setShortcut(21, {"Control", "a"});
    menu->setEnabled(21, false);
    menu->setShortcut(11, {"Control", "Shift", "N"});
    menu->add(1, 14, "Open Recent");
    menu->add(14, 140, "Reopen");
    menu->setShortcut(140, {"Control", "o"});
    const auto desktop = showDesktop(menu);
    constexpr uint32_t kShift = 1;
    constexpr uint32_t kControl = 2;
    constexpr uint32_t kZ = KEY_Z;
    constexpr uint32_t kN = KEY_N;
    constexpr uint32_t kO = KEY_O;
    const auto lit = [&](size_t index) { return view->entry(index)->isChecked(); };

    // The state of the window is asked for once per press, whatever the
    // number of entries.
    const int requestsBefore = matcherRequests;
    shell->keyPressed('z', kControl, kZ);
    EXPECT_EQ(requestsBefore + 1, matcherRequests);
    EXPECT_TRUE(lit(3));
    EXPECT_FALSE(lit(2));
    // Held: it stays lit however long.
    test::runFor(std::chrono::milliseconds(400));
    EXPECT_TRUE(lit(3));
    // Letting go of a modifier first clears nothing; the key's own release does.
    shell->keyReleased(KEY_LEFTCTRL);
    EXPECT_TRUE(lit(3));
    shell->keyReleased(kZ);
    EXPECT_FALSE(lit(3));

    shell->keyPressed('n', kControl | kShift, kN);
    EXPECT_TRUE(lit(2));
    // Another matching key moves the light; the first key's release then
    // changes nothing.
    shell->keyPressed('z', kControl, kZ);
    EXPECT_FALSE(lit(2));
    EXPECT_TRUE(lit(3));
    shell->keyReleased(kN);
    EXPECT_TRUE(lit(3));
    shell->keyReleased(kZ);
    EXPECT_FALSE(lit(3));

    shell->keyPressed('o', kControl, kO);
    EXPECT_TRUE(lit(2));
    shell->keyReleased(kO);
    EXPECT_FALSE(lit(2));

    shell->keyPressed('a', kControl, KEY_A);
    shell->keyPressed('z', 0, kZ);
    shell->keyPressed('z', kControl | kShift, kZ);
    EXPECT_FALSE(lit(2));
    EXPECT_FALSE(lit(3));
    shell->keyReleased(kZ);

    // A menu that opens clears it, and a key pressed under it lights nothing.
    shell->keyPressed('z', kControl, kZ);
    EXPECT_TRUE(lit(3));
    click(entryCentre(2).x(), 16);
    ASSERT_EQ(2, view->currentIndex());
    EXPECT_FALSE(lit(3));
    shell->keyReleased(kZ);
    shell->keyPressed('z', kControl, kZ);
    EXPECT_FALSE(lit(3));
    shell->keyReleased(kZ);
}

// A drag takes the keys away, so the release of the held key never comes.
TEST_F(AppMenusTest, TheLightClearsWhenADragStarts)
{
    const std::shared_ptr<FakeMainMenu> menu = desktopMenus();
    menu->setShortcut(20, {"Control", "z"});
    const auto desktop = showDesktop(menu);

    shell->keyPressed('z', 2, KEY_Z);
    ASSERT_TRUE(view->entry(3)->isChecked());
    seat.drag()->started();
    EXPECT_FALSE(view->entry(3)->isChecked());
    shell->keyReleased(KEY_Z);
    EXPECT_FALSE(view->entry(3)->isChecked());
}

// The light goes with the menu it was for.
TEST_F(AppMenusTest, TheLightClearsWhenTheMenuChanges)
{
    const std::shared_ptr<FakeMainMenu> menu = desktopMenus();
    menu->setShortcut(20, {"Control", "z"});
    const auto desktop = showDesktop(menu);
    const auto lit = [&](size_t index) { return view->entry(index)->isChecked(); };

    shell->keyPressed('z', 2, KEY_Z);
    ASSERT_TRUE(lit(3));
    menu->insert(0, 3, "View");
    ASSERT_TRUE(test::runUntil([&] { return view->model().count() == 5; }));
    for (size_t i = 0; i < view->model().count(); ++i)
        EXPECT_FALSE(lit(i));
    shell->keyReleased(KEY_Z);

    shell->keyPressed('z', 2, KEY_Z);
    ASSERT_TRUE(lit(3));
    // The desktop goes and another window takes the bar.
    shell::TaskWindow other;
    other.appId = "terminal";
    other.title = "Terminal window";
    other.pid = 4242;
    windows->setActive(windows->add(other));
    ASSERT_TRUE(test::runUntil([&] { return view->model().count() == 2; }));
    for (size_t i = 0; i < view->model().count(); ++i)
        EXPECT_FALSE(lit(i));
}

// An exported menu's shortcuts below the first level are known without
// anyone opening a menu.
TEST_F(AppMenusTest, AShortcutInADeepSubmenuLightsItsTitleBeforeAnythingOpens)
{
    test::DBusTestClient application;
    FakeMenuExporter exporter(application.connection.get(), "/MenuBar");
    exporter.layouts[0] = layout(0, {}, {layout(1, {{"label", label("_File")}, {"children-display", submenu()}})});
    exporter.layouts[1] = layout(1, {}, {layout(10, {{"label", label("Open _Recent")}, {"children-display", submenu()}})});
    exporter.layouts[10] = layout(10, {}, {layout(100, {{"label", label("_Reopen")},
        {"shortcut", dbus::Variant(std::vector<std::vector<std::string>> {{"Control", "o"}})}})});
    showTerminal(application, 3);
    ASSERT_TRUE(test::runUntil([&] { return exporter.called("GetLayout 10"); }));
    test::runFor(std::chrono::milliseconds(50));

    shell->keyPressed('o', 2, KEY_O);
    EXPECT_TRUE(view->entry(2)->isChecked());
    shell->keyReleased(KEY_O);
    EXPECT_FALSE(view->entry(2)->isChecked());
}

TEST_F(AppMenusTest, TheDesktopsProcessOtherWindowsDoNotShowItsMenus)
{
    const auto desktop = showDesktop(desktopMenus());
    ASSERT_EQ(titles(), (std::vector<std::string> {"", "Desktop", "File", "Edit"}));

    shell::TaskWindow browser;
    browser.appId = "cutefish-filemanager";
    browser.title = "Home";
    browser.pid = getpid();
    const uint64_t id = windows->add(browser);
    windows->setActive(id);
    ASSERT_TRUE(test::runUntil([&] { return !view->model().isDesktop(); }));
    test::runFor(std::chrono::milliseconds(100));
    frame();
    const std::vector<std::string> shown = titles();
    EXPECT_EQ(2u, shown.size());
    EXPECT_EQ(shown.end(), std::find(shown.begin(), shown.end(), "File"));

    windows->setActive(0);
    ASSERT_TRUE(test::runUntil([&] { return view->model().isDesktop() && view->model().count() == 4; }));
    EXPECT_EQ(titles(), (std::vector<std::string> {"", "Desktop", "File", "Edit"}));
}

TEST_F(AppMenusTest, AnApplicationShowsItsNameItsMenusAndTheirChanges)
{
    test::DBusTestClient application;
    FakeMenuExporter exporter(application.connection.get(), "/MenuBar");
    exporter.layouts[0] = layout(0, {},
                                 {layout(1, {{"label", label("_File")}, {"children-display", submenu()}}),
                                  layout(2, {{"label", label("_View")}, {"children-display", submenu()}}),
                                  layout(3, {{"label", label("Hidden")}, {"visible", dbus::Variant(false)}}),
                                  layout(4, {{"label", label("_Run")}})});
    exporter.layouts[1] = layout(1, {}, {layout(10, {{"label", label("_Open")}})});
    exporter.layouts[2] = layout(2, {}, {layout(20, {{"label", label("Zoom")}})});

    shell::TaskWindow terminal;
    terminal.appId = "terminal";
    terminal.title = "Terminal window";
    terminal.pid = 4242;
    terminal.menuService = application.connection->uniqueName();
    terminal.menuPath = "/MenuBar";
    const uint64_t id = windows->add(terminal);
    windows->setActive(id);
    ASSERT_TRUE(test::runUntil([&] { return view->model().count() == 5; }));
    frame();
    EXPECT_FALSE(view->model().isDesktop());
    EXPECT_EQ(titles(), (std::vector<std::string> {"", "Terminal", "File", "View", "Run"}));

    click(entryCentre(1).x(), 16);
    ASSERT_EQ(1, view->currentIndex());
    key(KEY_DOWN);
    key(KEY_ENTER);
    ASSERT_FALSE(windows->requests.empty());
    EXPECT_EQ("hideApplication " + std::to_string(id), windows->requests.back());
    click(entryCentre(1).x(), 16);
    key(KEY_END);
    key(KEY_ENTER);
    EXPECT_EQ("quit " + std::to_string(id), windows->requests.back());

    click(entryCentre(4).x(), 16);
    EXPECT_EQ(-1, view->currentIndex());
    EXPECT_TRUE(test::runUntil([&] { return exporter.called("Event 4 clicked"); }));

    exporter.object.emitSignal("ItemActivationRequested", int32_t(2), uint32_t(0));
    ASSERT_TRUE(test::runUntil([&] { return view->currentIndex() == 3; }));
    frame();
    ASSERT_TRUE(menuBounds());

    exporter.object.emitSignal("ItemsPropertiesUpdated",
                               std::vector<std::tuple<int32_t, dbus::VariantMap>> {
                                       {4, {{"label", dbus::Variant(std::string("_Go"))}}}},
                               std::vector<std::tuple<int32_t, std::vector<std::string>>> {});
    ASSERT_TRUE(test::runUntil([&] { return titles().back() == "Go"; }));
    EXPECT_EQ(3, view->currentIndex());
    EXPECT_TRUE(view->openMenu() && view->openMenu()->isOpen());

    windows->setActive(0);
    ASSERT_TRUE(test::runUntil([&] { return view->model().isDesktop(); }));
    EXPECT_EQ(-1, view->currentIndex());
    EXPECT_TRUE(manager.popupGrabs().empty());
    EXPECT_EQ(titles(), (std::vector<std::string> {"", "Desktop"}));

    click(entryCentre(0).x(), 16);
    ASSERT_EQ(0, view->currentIndex());
    windows->setActive(id);
    ASSERT_TRUE(test::runUntil([&] { return view->model().count() == 5; }));
    EXPECT_EQ(0, view->currentIndex());
    EXPECT_TRUE(view->openMenu()->isOpen());
}

TEST_F(AppMenusTest, AMainMenuShowsItsApplicationMenuUnderTheName)
{
    auto menu = std::make_shared<FakeMainMenu>();
    menu->add(0, 1, "Archiver", compositor::MenuItem::Role::Application);
    menu->add(1, 10, "About Archiver");
    menu->add(1, 11, "Quit Archiver");
    menu->add(0, 2, "_File", compositor::MenuItem::Role::None);
    menu->add(2, 20, "Open");

    shell::TaskWindow archiver;
    archiver.appId = "archiver";
    archiver.title = "Archiver (ZIP)";
    archiver.pid = 4343;
    archiver.mainMenu = menu;
    const uint64_t id = windows->add(archiver);
    windows->setActive(id);
    ASSERT_TRUE(test::runUntil([&] { return view->model().count() == 3; }));
    frame();
    EXPECT_EQ(titles(), (std::vector<std::string> {"", "Archiver", "File"}));

    click(entryCentre(1).x(), 16);
    ASSERT_EQ(1, view->currentIndex());
    frame();
    EXPECT_EQ(1, menu->prepared(1));
    key(KEY_DOWN);
    key(KEY_ENTER);
    EXPECT_EQ(std::vector<int32_t> {10}, menu->activated);
    EXPECT_TRUE(windows->requests.empty());
    EXPECT_EQ(1, menu->closedCount(1));

    click(entryCentre(2).x(), 16);
    ASSERT_EQ(2, view->currentIndex());
    frame();
    menu->rename(20, "Open…");
    test::runFor(std::chrono::milliseconds(20));
    frame();
    EXPECT_TRUE(view->openMenu() && view->openMenu()->isOpen());
    key(KEY_DOWN);
    key(KEY_ENTER);
    EXPECT_EQ((std::vector<int32_t> {10, 20}), menu->activated);
}

TEST_F(AppMenusTest, AnApplicationThatLeavesTakesItsOpenMenu)
{
    auto application = std::make_unique<test::DBusTestClient>();
    auto exporter = std::make_unique<FakeMenuExporter>(application->connection.get(), "/MenuBar");
    exporter->layouts[0] = layout(0, {}, {layout(1, {{"label", label("_File")}, {"children-display", submenu()}})});
    exporter->layouts[1] = layout(1, {}, {layout(10, {{"label", label("_Open")}})});

    shell::TaskWindow terminal;
    terminal.appId = "terminal";
    terminal.title = "Terminal window";
    terminal.pid = 4242;
    terminal.menuService = application->connection->uniqueName();
    terminal.menuPath = "/MenuBar";
    windows->setActive(windows->add(terminal));
    ASSERT_TRUE(test::runUntil([&] { return view->model().count() == 3; }));
    frame();
    click(entryCentre(2).x(), 16);
    ASSERT_EQ(2, view->currentIndex());
    ASSERT_TRUE(view->openMenu() && view->openMenu()->isOpen());

    exporter.reset();
    application.reset();
    ASSERT_TRUE(test::runUntil([&] { return view->currentIndex() == -1; }));
    frame();
    EXPECT_TRUE(manager.popupGrabs().empty());
}

TEST_F(AppMenusTest, AnOpenMenuStaysOpenWhenTheApplicationRenumbersItsMenus)
{
    test::DBusTestClient application;
    FakeMenuExporter exporter(application.connection.get(), "/MenuBar");
    exporter.layouts[0] = layout(0, {},
                                 {layout(1, {{"label", label("_File")}, {"children-display", submenu()}}),
                                  layout(2, {{"label", label("_Edit")}, {"children-display", submenu()}})});
    exporter.layouts[1] = layout(1, {}, {layout(10, {{"label", label("_Open")}})});
    exporter.layouts[2] = layout(2, {}, {layout(20, {{"label", label("_Undo")}})});
    showTerminal(application, 4);
    click(entryCentre(2).x(), 16);
    ASSERT_EQ(2, view->currentIndex());
    ASSERT_TRUE(test::runUntil([&] { return exporter.called("Event 1 opened"); }));

    exporter.layouts.clear();
    exporter.layouts[0] = layout(0, {},
                                 {layout(101, {{"label", label("_File")}, {"children-display", submenu()}}),
                                  layout(102, {{"label", label("_Edit")}, {"children-display", submenu()}})});
    exporter.layouts[101] = layout(101, {}, {layout(110, {{"label", label("_Open")}})});
    exporter.layouts[102] = layout(102, {}, {layout(120, {{"label", label("_Undo")}})});
    exporter.layoutUpdated();
    ASSERT_TRUE(test::runUntil([&] { return view->model().rows()[2].id == 101; }));
    ASSERT_TRUE(test::runUntil([&] { return exporter.called("GetLayout 101"); }));
    test::runFor(std::chrono::milliseconds(50));
    frame();
    EXPECT_EQ(2, view->currentIndex());
    ASSERT_TRUE(view->openMenu() && view->openMenu()->isOpen());
    EXPECT_EQ(int(std::lround(entryRect(2).x + 3)), menuBounds()->x());
    EXPECT_EQ(1u, manager.popupGrabs().size());
    EXPECT_EQ(1, exporter.openedEvents());

    chooseFirstRow();
    EXPECT_EQ(-1, view->currentIndex());
    ASSERT_TRUE(test::runUntil([&] { return exporter.called("Event 101 closed"); }));
    // Sent after the close, so it may still be on its way.
    EXPECT_TRUE(test::runUntil([&] { return exporter.called("Event 110 clicked"); }));
    EXPECT_FALSE(exporter.called("Event 1 closed"));
    EXPECT_EQ(1, exporter.openedEvents());

    click(entryCentre(2).x(), 16);
    ASSERT_EQ(2, view->currentIndex());
    move(entryCentre(3).x(), 16);
    frame();
    EXPECT_EQ(3, view->currentIndex());
    EXPECT_TRUE(view->openMenu() && view->openMenu()->isOpen());
    EXPECT_TRUE(test::runUntil([&] { return exporter.called("Event 102 opened"); }));
}

TEST_F(AppMenusTest, OnlyAClickChoosesAPlainActionEntry)
{
    test::DBusTestClient application;
    FakeMenuExporter exporter(application.connection.get(), "/MenuBar");
    exporter.layouts[0] = layout(0, {},
                                 {layout(1, {{"label", label("_File")}, {"children-display", submenu()}}),
                                  layout(4, {{"label", label("_Run")}}),
                                  layout(2, {{"label", label("_Edit")}, {"children-display", submenu()}})});
    exporter.layouts[1] = layout(1, {}, {layout(10, {{"label", label("_Open")}})});
    exporter.layouts[2] = layout(2, {}, {layout(20, {{"label", label("_Undo")}})});
    showTerminal(application, 5);
    ASSERT_EQ(titles(), (std::vector<std::string> {"", "Terminal", "File", "Run", "Edit"}));

    click(entryCentre(2).x(), 16);
    ASSERT_EQ(2, view->currentIndex());
    move(entryCentre(3).x(), 16);
    frame();
    EXPECT_EQ(2, view->currentIndex());
    EXPECT_TRUE(view->openMenu() && view->openMenu()->isOpen());

    key(KEY_RIGHT);
    EXPECT_EQ(4, view->currentIndex());
    key(KEY_LEFT);
    EXPECT_EQ(2, view->currentIndex());

    key(KEY_ESC);
    ASSERT_EQ(-1, view->currentIndex());
    exporter.object.emitSignal("ItemActivationRequested", int32_t(4), uint32_t(0));
    test::runFor(std::chrono::milliseconds(50));
    frame();
    EXPECT_EQ(-1, view->currentIndex());
    EXPECT_FALSE(exporter.called("Event 4 clicked"));

    click(entryCentre(2).x(), 16);
    ASSERT_EQ(2, view->currentIndex());
    click(entryCentre(3).x(), 16);
    EXPECT_EQ(-1, view->currentIndex());
    EXPECT_TRUE(manager.popupGrabs().empty());
    EXPECT_TRUE(test::runUntil([&] { return exporter.called("Event 4 clicked"); }));
    EXPECT_EQ(1, exporter.count("Event 4 clicked"));
}

TEST_F(AppMenusTest, AMenusLayoutUpdateAfterItShowedIsNotLost)
{
    test::DBusTestClient application;
    FakeMenuExporter exporter(application.connection.get(), "/MenuBar");
    exporter.layouts[0] = layout(0, {}, {layout(1, {{"label", label("_File")}, {"children-display", submenu()}})});
    exporter.layouts[1] = layout(1, {}, {layout(10, {{"label", label("_Open")}})});
    showTerminal(application, 3);
    ASSERT_TRUE(test::runUntil([&] { return exporter.count("GetLayout 1") == 1; }));

    exporter.layouts[1] = layout(1, {}, {layout(11, {{"label", label("_Save")}})});
    exporter.layoutUpdated(1);
    ASSERT_TRUE(test::runUntil([&] { return exporter.count("GetLayout 1") == 2; }));
    test::runFor(std::chrono::milliseconds(50));
    click(entryCentre(2).x(), 16);
    ASSERT_EQ(2, view->currentIndex());
    test::runFor(std::chrono::milliseconds(50));
    frame();
    chooseFirstRow();
    EXPECT_TRUE(test::runUntil([&] { return exporter.called("Event 11 clicked"); }));
    EXPECT_FALSE(exporter.called("Event 10 clicked"));
}

TEST_F(AppMenusTest, ARootLayoutUpdateRefreshesLoadedMenus)
{
    test::DBusTestClient application;
    FakeMenuExporter exporter(application.connection.get(), "/MenuBar");
    exporter.layouts[0] = layout(0, {}, {layout(1, {{"label", label("_File")}, {"children-display", submenu()}})});
    exporter.layouts[1] = layout(1, {}, {layout(10, {{"label", label("_Open")}})});
    showTerminal(application, 3);
    click(entryCentre(2).x(), 16);
    ASSERT_EQ(2, view->currentIndex());
    test::runFor(std::chrono::milliseconds(50));
    const int fetched = exporter.count("GetLayout 1");

    // A layout update of the root, as some exporters send for any change.
    exporter.layouts[1] = layout(1, {}, {layout(11, {{"label", label("_Save")}})});
    exporter.layoutUpdated();
    ASSERT_TRUE(test::runUntil([&] { return exporter.count("GetLayout 1") > fetched; }));
    test::runFor(std::chrono::milliseconds(50));
    frame();
    ASSERT_EQ(2, view->currentIndex());
    chooseFirstRow();
    EXPECT_TRUE(test::runUntil([&] { return exporter.called("Event 11 clicked"); }));

    exporter.layouts[1] = layout(1, {}, {layout(12, {{"label", label("_Close")}})});
    const int roots = exporter.count("GetLayout 0");
    exporter.layoutUpdated();
    ASSERT_TRUE(test::runUntil([&] { return exporter.count("GetLayout 0") > roots; }));
    test::runFor(std::chrono::milliseconds(50));
    click(entryCentre(2).x(), 16);
    ASSERT_EQ(2, view->currentIndex());
    test::runFor(std::chrono::milliseconds(50));
    frame();
    chooseFirstRow();
    EXPECT_TRUE(test::runUntil([&] { return exporter.called("Event 12 clicked"); }));
}

TEST_F(AppMenusTest, AnOpenMenuStaysOpenWhenAMainMenuIsBuiltAgain)
{
    auto menu = std::make_shared<FakeMainMenu>();
    menu->add(1, 10, "Open");
    menu->add(0, 1, "File");
    menu->add(2, 20, "Undo");
    menu->add(0, 2, "Edit");

    shell::TaskWindow archiver;
    archiver.appId = "archiver";
    archiver.title = "Archiver";
    archiver.pid = 4343;
    archiver.mainMenu = menu;
    windows->setActive(windows->add(archiver));
    ASSERT_TRUE(test::runUntil([&] { return view->model().count() == 4; }));
    frame();
    click(entryCentre(2).x(), 16);
    ASSERT_EQ(2, view->currentIndex());
    ASSERT_EQ(1, menu->prepared(1));

    int changes = 0;
    auto subscription = view->model().rowsChanged.connect([&] { ++changes; });
    menu->remove(1);
    menu->remove(2);
    menu->add(3, 30, "Close");
    menu->insert(0, 3, "File");
    menu->add(4, 40, "Redo");
    menu->insert(0, 4, "Edit");
    test::runFor(std::chrono::milliseconds(20));
    frame();
    EXPECT_EQ(1, changes);
    EXPECT_EQ(titles(), (std::vector<std::string> {"", "Archiver", "File", "Edit"}));
    EXPECT_EQ(3, view->model().rows()[2].id);
    EXPECT_EQ(2, view->currentIndex());
    ASSERT_TRUE(view->openMenu() && view->openMenu()->isOpen());
    EXPECT_EQ(0, menu->prepared(3));
    EXPECT_EQ(0, menu->closedCount(1));

    chooseFirstRow();
    EXPECT_EQ(std::vector<int32_t> {30}, menu->activated);
    EXPECT_EQ(1, menu->closedCount(3));
    EXPECT_EQ(0, menu->closedCount(1));
}

TEST_F(AppMenusTest, AnOpenSubmenuStaysOpenWhenOpeningItRenumbersTheMenus)
{
    const auto lay = [](FakeMenuExporter &exporter, int32_t base) {
        exporter.layouts.clear();
        exporter.layouts[0] =
                layout(0, {}, {layout(base + 1, {{"label", label("_View")}, {"children-display", submenu()}})});
        exporter.layouts[base + 1] =
                layout(base + 1, {},
                       {layout(base + 10, {{"label", label("_Toolbars")}, {"children-display", submenu()}}),
                        layout(base + 11, {{"label", label("_Zoom")}})});
        exporter.layouts[base + 10] = layout(base + 10, {},
                                             {layout(base + 100, {{"label", label("_Menu Bar")}}),
                                              layout(base + 101, {{"label", label("_Bookmarks")}})});
    };
    test::DBusTestClient application;
    FakeMenuExporter exporter(application.connection.get(), "/MenuBar");
    lay(exporter, 0);
    int32_t base = 0;
    int toolbarsOpened = 0;
    exporter.onEvent = [&](int32_t id, const std::string &event) {
        if (event != "opened" || id != base + 10)
            return;
        ++toolbarsOpened;
        base += 1000;
        lay(exporter, base);
        exporter.layoutUpdated();
    };
    showTerminal(application, 3);

    click(entryCentre(2).x(), 16);
    ASSERT_EQ(2, view->currentIndex());
    ASSERT_TRUE(test::runUntil([&] { return exporter.called("GetLayout 10"); }));
    test::runFor(std::chrono::milliseconds(50));
    frame();
    key(KEY_DOWN);
    key(KEY_RIGHT);
    ASSERT_TRUE(test::runUntil([&] { return toolbarsOpened == 1; }));
    ASSERT_TRUE(test::runUntil([&] { return exporter.called("GetLayout 1010"); }));
    test::runFor(std::chrono::milliseconds(200));
    frame();

    EXPECT_EQ(1, toolbarsOpened);
    EXPECT_EQ(1000, base);
    EXPECT_EQ(1001, view->model().rows()[2].id);
    ASSERT_TRUE(view->openMenu() && view->openMenu()->isOpen());
    ASSERT_TRUE(view->openMenu()->submenu(0) && view->openMenu()->submenu(0)->isOpen());
    EXPECT_EQ(2, exporter.openedEvents());

    key(KEY_ENTER);
    EXPECT_EQ(-1, view->currentIndex());
    ASSERT_TRUE(test::runUntil([&] { return exporter.called("Event 1001 closed"); }));
    EXPECT_TRUE(test::runUntil([&] { return exporter.called("Event 1010 closed"); }));
    EXPECT_TRUE(test::runUntil([&] { return exporter.called("Event 1100 clicked"); }));
    EXPECT_FALSE(exporter.called("Event 100 clicked"));
    EXPECT_FALSE(exporter.called("Event 1 closed"));
    EXPECT_FALSE(exporter.called("Event 10 closed"));
    EXPECT_EQ(1, toolbarsOpened);
}
