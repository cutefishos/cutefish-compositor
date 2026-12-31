// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "accelerator_test_fixture.h"

TEST_F(AcceleratorTest, SwitchingToAHiddenApplicationBringsItAllBack)
{
    const auto make = [this](const std::string &applicationId) {
        wm::Window *window = manager.createWindow(
                makeSurface({300, 200}),
                {.requestedSize = {300, 200}, .applicationId = applicationId});
        window->setBounds(base::Rect(0, 0, 300, 200));
        return window;
    };
    wm::Window *editor = make("editor");
    wm::Window *editor2 = make("editor");
    wm::Window *viewer = make("viewer");
    for (wm::Window *window : {editor2, editor, viewer})
        manager.activation()->activate(window);
    manager.hideApplication(editor);
    ASSERT_TRUE(editor->isHidden());
    ASSERT_TRUE(editor2->isHidden());

    press(KEY_LEFTALT);
    tap(KEY_TAB);
    EXPECT_TRUE(cycle->isCycling());
    const std::vector<wm::Window *> entries = {viewer, editor};
    EXPECT_EQ(entries, cycle->entries());
    EXPECT_TRUE(editor->isHidden());
    release(KEY_LEFTALT);
    EXPECT_FALSE(cycle->isCycling());
    EXPECT_FALSE(editor2->isHidden());
    EXPECT_EQ(editor, manager.activation()->activeWindow());
}

TEST_F(AcceleratorTest, AltTabLeavesAndReturnsToAModalDialog)
{
    auto *parent = makeWindow(base::Rect(0, 0, 300, 200));
    auto *other = makeWindow(base::Rect(50, 50, 300, 200));
    auto *dialog = makeWindow(base::Rect(60, 60, 150, 100));
    ASSERT_TRUE(dialog->setTransientParent(parent));
    dialog->setModal(true);
    manager.activation()->activate(other);
    manager.activation()->activate(dialog);

    press(KEY_LEFTALT);
    tap(KEY_TAB);
    release(KEY_LEFTALT);
    EXPECT_EQ(other, manager.activation()->activeWindow());

    press(KEY_LEFTALT);
    tap(KEY_TAB);
    release(KEY_LEFTALT);
    EXPECT_EQ(dialog, manager.activation()->activeWindow());
}

TEST_F(AcceleratorTest, NoCycleStartsWhileAWindowIsDragged)
{
    wm::Window *first = makeWindow(base::Rect(0, 0, 300, 200));
    wm::Window *second = makeWindow(base::Rect(50, 50, 300, 200));
    manager.activation()->activate(first);
    manager.activation()->activate(second);
    ASSERT_TRUE(manager.eventHandler()->beginMove(second, base::PointF(100, 60)));
    press(KEY_LEFTALT);
    tap(KEY_TAB);
    EXPECT_FALSE(cycle->isCycling());
    release(KEY_LEFTALT);
    EXPECT_EQ(second, manager.activation()->activeWindow());

    manager.eventHandler()->completeDrag(wm::ToplevelEventHandler::DragResult::Success);
    press(KEY_LEFTALT);
    tap(KEY_TAB);
    EXPECT_TRUE(cycle->isCycling());
    release(KEY_LEFTALT);
    EXPECT_EQ(first, manager.activation()->activeWindow());
}

TEST_F(AcceleratorTest, CycleSurvivesAWindowClosingUnderIt)
{
    wm::Window *first = makeWindow(base::Rect(0, 0, 300, 200));
    wm::Window *second = makeWindow(base::Rect(50, 50, 300, 200));
    manager.activation()->activate(first);
    manager.activation()->activate(second);
    press(KEY_LEFTALT);
    tap(KEY_TAB);
    EXPECT_EQ(1, cycle->selectedIndex());
    manager.destroyWindow(first);
    EXPECT_TRUE(cycle->isCycling());
    EXPECT_EQ(1u, cycle->entries().size());
    EXPECT_EQ(0, cycle->selectedIndex());
    tap(KEY_TAB);
    release(KEY_LEFTALT);
    EXPECT_FALSE(cycle->isCycling());
    EXPECT_EQ(second, manager.activation()->activeWindow());
}

namespace {

// Lays its entries out as 100 px cells from (0, 600).
struct RecordingCycleView : wm::WindowCycleView {
    std::vector<std::string> calls;
    std::vector<wm::Window *> entries;
    bool shown = false;

    void showWindowCycle(const std::vector<wm::Window *> &list, int selected,
                         const std::string &) override
    {
        entries = list;
        shown = true;
        calls.push_back("show " + std::to_string(selected));
    }
    void selectWindowCycleEntry(int index) override
    {
        calls.push_back("select " + std::to_string(index));
    }
    void hideWindowCycle() override
    {
        shown = false;
        calls.push_back("hide");
    }
    bool windowCycleViewContains(const base::PointF &location) const override
    {
        return shown && base::RectF(0, 600, 100 * entries.size(), 100).contains(location);
    }
    int windowCycleEntryAt(const base::PointF &location) const override
    {
        return windowCycleViewContains(location) ? int(location.x() / 100) : -1;
    }
};

} // namespace

TEST_F(AcceleratorTest, TheApplicationListShowsOnlyOnceTheKeysAreHeld)
{
    RecordingCycleView view;
    cycle->setView(&view);
    wm::Window *first = makeWindow(base::Rect(0, 0, 300, 200));
    wm::Window *second = makeWindow(base::Rect(50, 50, 300, 200));
    manager.activation()->activate(first);
    manager.activation()->activate(second);

    chord({KEY_LEFTALT}, KEY_TAB);
    EXPECT_TRUE(view.calls.empty());
    EXPECT_EQ(first, manager.activation()->activeWindow());

    press(KEY_LEFTALT);
    tap(KEY_TAB);
    cycle->showViewNowForTesting();
    tap(KEY_TAB);
    release(KEY_LEFTALT);
    const std::vector<std::string> expected = {"show 1", "select 0", "hide"};
    EXPECT_EQ(expected, view.calls);
    cycle->setView(nullptr);
}

TEST_F(AcceleratorTest, TheApplicationListTakesThePointer)
{
    RecordingCycleView view;
    cycle->setView(&view);
    wm::Window *first = makeWindow(base::Rect(0, 0, 300, 200));
    wm::Window *second = makeWindow(base::Rect(400, 0, 300, 200));
    wm::Window *third = makeWindow(base::Rect(0, 300, 300, 200));
    for (wm::Window *window : {first, second, third})
        manager.activation()->activate(window);
    input.onPointerMotionAbsolute(at(++time), base::PointF(52, 652));

    press(KEY_LEFTALT);
    tap(KEY_TAB);
    cycle->showViewNowForTesting();
    input.onPointerMotionAbsolute(at(++time), base::PointF(55, 654));
    EXPECT_EQ(1, cycle->selectedIndex());
    input.onPointerMotionAbsolute(at(++time), base::PointF(250, 650));
    EXPECT_EQ(2, cycle->selectedIndex());
    input.onPointerMotionAbsolute(at(++time), base::PointF(450, 50));
    input.onPointerButton(at(++time), BTN_LEFT, true);
    input.onPointerButton(at(++time), BTN_LEFT, false);
    EXPECT_TRUE(cycle->isCycling());
    EXPECT_EQ(third, manager.activation()->activeWindow());

    input.onPointerMotionAbsolute(at(++time), base::PointF(150, 650));
    input.onPointerButton(at(++time), BTN_LEFT, true);
    input.onPointerButton(at(++time), BTN_LEFT, false);
    EXPECT_FALSE(cycle->isCycling());
    EXPECT_EQ(second, manager.activation()->activeWindow());
    release(KEY_LEFTALT);
    EXPECT_EQ(second, manager.activation()->activeWindow());
    cycle->setView(nullptr);
}

TEST_F(AcceleratorTest, AltTabSwitchesOverAFullscreenWindowButNotPastAnInhibitor)
{
    wm::Window *first = makeWindow(base::Rect(0, 0, 300, 200));
    wm::Window *game = makeWindow(base::Rect(50, 50, 300, 200));
    manager.activation()->activate(first);
    manager.activation()->activate(game);
    game->setFullscreen(true);

    chord({KEY_LEFTALT}, KEY_TAB);
    EXPECT_EQ(first, manager.activation()->activeWindow());

    struct Inhibitor : input::ShortcutsInhibitorDelegate {
        compositor::Surface *surface = nullptr;
        compositor::Surface *inhibitedSurface() const override { return surface; }
        void onInhibitorActivated() override { }
        void onInhibitorDeactivated() override { }
    };
    manager.activation()->activate(game);
    Inhibitor inhibitor;
    inhibitor.surface = game->rootSurface();
    ASSERT_TRUE(seat.shortcutsInhibition()->add(&inhibitor));
    chord({KEY_LEFTALT}, KEY_TAB);
    EXPECT_FALSE(cycle->isCycling());
    EXPECT_EQ(game, manager.activation()->activeWindow());
    seat.shortcutsInhibition()->remove(&inhibitor);
}

TEST_F(AcceleratorTest, SwitchingBringsTheApplicationsWindowsForwardTogether)
{
    const auto make = [this](const std::string &applicationId, const base::Rect &bounds) {
        wm::Window *window = manager.createWindow(
                makeSurface(bounds.size()),
                {.requestedSize = bounds.size(), .applicationId = applicationId});
        window->setBounds(bounds);
        return window;
    };
    wm::Window *editor = make("editor", base::Rect(0, 0, 300, 200));
    wm::Window *editor2 = make("editor", base::Rect(50, 50, 300, 200));
    wm::Window *viewer = make("viewer", base::Rect(100, 100, 300, 200));
    for (wm::Window *window : {editor, editor2, viewer})
        manager.activation()->activate(window);

    chord({KEY_LEFTALT}, KEY_TAB);
    EXPECT_EQ(editor2, manager.activation()->activeWindow());
    const auto &stacking = manager.windows();
    const auto position = [&stacking](wm::Window *window) {
        return std::find(stacking.begin(), stacking.end(), window) - stacking.begin();
    };
    EXPECT_LT(position(viewer), position(editor));
    EXPECT_LT(position(editor), position(editor2));
}

TEST_F(AcceleratorTest, QAndHQuitAndHideTheSelectedApplication)
{
    int closes = 0;
    const auto make = [this, &closes](const std::string &applicationId) {
        wm::Window *window = manager.createWindow(
                makeSurface({300, 200}), {.requestedSize = {300, 200},
                                          .applicationId = applicationId,
                                          .closeCallback = [&closes] { ++closes; }});
        window->setBounds(base::Rect(0, 0, 300, 200));
        return window;
    };
    wm::Window *editor = make("editor");
    wm::Window *viewer = make("viewer");
    manager.activation()->activate(editor);
    manager.activation()->activate(viewer);

    press(KEY_LEFTALT);
    tap(KEY_TAB);
    tap(KEY_H);
    EXPECT_TRUE(editor->isHidden());
    EXPECT_FALSE(viewer->isHidden());
    tap(KEY_H);
    EXPECT_FALSE(editor->isHidden());
    tap(KEY_Q);
    EXPECT_EQ(1, closes);
    EXPECT_TRUE(cycle->isCycling());
    manager.destroyWindow(editor);
    const std::vector<wm::Window *> left = {viewer};
    EXPECT_EQ(left, cycle->entries());
    tap(KEY_ESC);
    release(KEY_LEFTALT);
    EXPECT_EQ(viewer, manager.activation()->activeWindow());
}

namespace {

// The windows of an editor and a viewer under the Command convention, where the key in Alt's
// place on a PC keyboard is Command.
class ApplicationWindowsTest : public AcceleratorTest
{
protected:
    void SetUp() override
    {
        AcceleratorTest::SetUp();
        seat.setShortcutConvention(input::ShortcutConvention::Command);
        configuration->setConvention(input::ShortcutConvention::Command);
    }

    wm::Window *open(const std::string &applicationId, int64_t process = 0)
    {
        const base::Size size(300, 200);
        wm::Window *window = manager.createWindow(
                makeSurface(size), {.requestedSize = size,
                                    .applicationId = applicationId,
                                    .processId = process});
        window->setBounds(base::Rect(base::Point(), size));
        manager.activation()->activate(window);
        return window;
    }

    wm::Window *active() { return manager.activation()->activeWindow(); }

    wm::Window *afterCommand(uint32_t key)
    {
        chord({KEY_LEFTALT}, key);
        return active();
    }

    wm::Window *afterCommandShift(uint32_t key)
    {
        chord({KEY_LEFTALT, KEY_LEFTSHIFT}, key);
        return active();
    }
};

} // namespace

TEST_F(ApplicationWindowsTest, CommandGraveGoesThroughTheApplicationsWindowsInTheirOrder)
{
    wm::Window *first = open("editor");
    wm::Window *viewer = open("viewer");
    wm::Window *second = open("Editor");
    wm::Window *third = open("editor");
    manager.activation()->activate(first);

    EXPECT_EQ(second, afterCommand(KEY_GRAVE));
    EXPECT_EQ(second, manager.windows().back());
    EXPECT_FALSE(cycle->isCycling());
    EXPECT_EQ(third, afterCommand(KEY_GRAVE));
    EXPECT_EQ(first, afterCommand(KEY_GRAVE));

    EXPECT_EQ(third, afterCommandShift(KEY_GRAVE));
    EXPECT_EQ(second, afterCommandShift(KEY_GRAVE));

    // Held down, Command goes on with every press.
    press(KEY_LEFTALT);
    tap(KEY_GRAVE);
    tap(KEY_GRAVE);
    release(KEY_LEFTALT);
    EXPECT_EQ(first, active());

    manager.activation()->activate(viewer);
    EXPECT_EQ(viewer, afterCommand(KEY_GRAVE));
}

TEST_F(ApplicationWindowsTest, OnAGermanKeyboardItIsTheKeyLeftOfY)
{
    ASSERT_TRUE(seat.xkbTracker()->updateKeyboardLayout("de"));
    controller->setUsePositionalLookup(usesPositionalShortcuts(*seat.xkbTracker()));
    ASSERT_EQ(uint32_t(XKB_KEY_less), seat.xkbTracker()->baseKeysym(KEY_102ND));
    wm::Window *first = open("editor");
    wm::Window *second = open("editor");
    wm::Window *third = open("editor");

    EXPECT_EQ(first, afterCommand(KEY_102ND));
    EXPECT_EQ(second, afterCommand(KEY_102ND));
    EXPECT_EQ(first, afterCommandShift(KEY_102ND));
    // The key above Tab, for a German layout on a keyboard without the other one.
    EXPECT_EQ(second, afterCommand(KEY_GRAVE));
    EXPECT_EQ(third, afterCommand(KEY_GRAVE));
    // The key that types ` with Shift is not one of them.
    EXPECT_EQ(third, afterCommandShift(KEY_EQUAL));
}

TEST_F(ApplicationWindowsTest, TheKeyNextToShiftWorksWithAUsLayoutOnAnIsoKeyboard)
{
    wm::Window *first = open("editor");
    open("editor");
    EXPECT_EQ(first, afterCommand(KEY_102ND));
}

TEST_F(ApplicationWindowsTest, MinimizedAndHiddenWindowsAndASingleOneAreLeftAlone)
{
    wm::Window *only = open("editor");
    EXPECT_EQ(only, afterCommand(KEY_GRAVE));

    wm::Window *minimized = open("editor");
    minimized->minimize();
    manager.activation()->activate(only);
    EXPECT_EQ(only, afterCommand(KEY_GRAVE));
    EXPECT_TRUE(minimized->state()->isMinimized());

    wm::Window *third = open("editor");
    EXPECT_EQ(only, afterCommand(KEY_GRAVE));
    EXPECT_EQ(third, afterCommand(KEY_GRAVE));
    third->setHidden(true);
    manager.activation()->activate(only);
    EXPECT_EQ(only, afterCommand(KEY_GRAVE));
    third->setHidden(false);
    third->setDeskHidden(true);
    manager.activation()->activate(only);
    EXPECT_EQ(only, afterCommand(KEY_GRAVE));
}

TEST_F(ApplicationWindowsTest, TheKeyWithADeadGraveOnItWorksOnUsIntl)
{
    ASSERT_TRUE(seat.xkbTracker()->updateKeyboardLayout("us-intl"));
    controller->setUsePositionalLookup(usesPositionalShortcuts(*seat.xkbTracker()));
    ASSERT_EQ(uint32_t(XKB_KEY_dead_grave), seat.xkbTracker()->baseKeysym(KEY_GRAVE));
    wm::Window *first = open("editor");
    wm::Window *second = open("editor");
    EXPECT_EQ(first, afterCommand(KEY_GRAVE));
    EXPECT_EQ(second, afterCommandShift(KEY_GRAVE));
}

TEST_F(ApplicationWindowsTest, WindowsWithoutAnApplicationIdAreGroupedByTheirProcess)
{
    wm::Window *first = open({}, 4242);
    wm::Window *second = open({}, 4242);
    open({}, 4343);
    manager.activation()->activate(second);
    EXPECT_EQ(first, afterCommand(KEY_GRAVE));
    EXPECT_EQ(second, afterCommand(KEY_GRAVE));

    // As the shell groups them, X11 windows included.
    wm::Window *viewer = open("viewer");
    manager.setApplicationResolver([=](const wm::Window *window) {
        return std::string(window == first || window == viewer ? "suite" : "");
    });
    EXPECT_EQ(first, afterCommand(KEY_GRAVE));
    EXPECT_EQ(viewer, afterCommand(KEY_GRAVE));
}

TEST_F(ApplicationWindowsTest, ADialogStandsForItsWindow)
{
    wm::Window *first = open("editor");
    wm::Window *second = open("editor");
    wm::Window *dialog = manager.createWindow(
            makeSurface({100, 80}),
            {.requestedSize = {100, 80}, .applicationId = "editor", .transientParent = second});
    manager.activation()->activate(dialog);
    EXPECT_EQ(first, afterCommand(KEY_GRAVE));
}

// Emacs has a menu on Alt+`.
TEST_F(AcceleratorTest, WithoutAnotherWindowTheKeyGoesToTheApplication)
{
    auto delegateOwner = std::make_unique<RecordingKeyboardDelegate>();
    RecordingKeyboardDelegate *keyboardDelegate = delegateOwner.get();
    input::Keyboard keyboard(std::move(delegateOwner), &seat);
    const auto open = [this](const std::string &applicationId) {
        wm::Window *window = manager.createWindow(
                makeSurface({300, 200}),
                {.requestedSize = {300, 200}, .applicationId = applicationId});
        manager.activation()->activate(window);
        return window;
    };
    const auto received = [&] {
        return std::count(keyboardDelegate->keys.begin(), keyboardDelegate->keys.end(),
                          std::pair<uint32_t, bool>(KEY_GRAVE, true));
    };
    open("viewer");
    wm::Window *only = open("emacs");
    chord({KEY_LEFTALT}, KEY_GRAVE);
    EXPECT_EQ(1, received());
    EXPECT_EQ(only, manager.activation()->activeWindow());

    wm::Window *second = open("emacs");
    chord({KEY_LEFTALT}, KEY_GRAVE);
    EXPECT_EQ(1, received());
    EXPECT_EQ(only, manager.activation()->activeWindow());
    second->minimize();
    chord({KEY_LEFTALT}, KEY_GRAVE);
    EXPECT_EQ(2, received());
}

TEST_F(AcceleratorTest, UnderThePcConventionAltGraveGoesThroughTheApplicationsWindows)
{
    const auto open = [this](const std::string &applicationId) {
        wm::Window *window = manager.createWindow(
                makeSurface({300, 200}),
                {.requestedSize = {300, 200}, .applicationId = applicationId});
        manager.activation()->activate(window);
        return window;
    };
    wm::Window *first = open("editor");
    open("viewer");
    wm::Window *second = open("editor");
    second->setFullscreen(true);
    chord({KEY_LEFTALT}, KEY_GRAVE);
    EXPECT_EQ(first, manager.activation()->activeWindow());
    chord({KEY_LEFTALT, KEY_LEFTSHIFT}, KEY_GRAVE);
    EXPECT_EQ(second, manager.activation()->activeWindow());
}
