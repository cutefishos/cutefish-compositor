// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "accelerator_test_fixture.h"

#include "accelerators/menu_shortcut.h"
#include "ui/event.h"

TEST_F(AcceleratorTest, ALoneMetaOpensTheLaunchpadAndMetaChordsDoNot)
{
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);
    auto delegateOwner = std::make_unique<RecordingKeyboardDelegate>();
    RecordingKeyboardDelegate *keyboardDelegate = delegateOwner.get();
    input::Keyboard keyboard(std::move(delegateOwner), &seat);

    tap(KEY_LEFTMETA);
    EXPECT_EQ(1, delegate.appListToggles);
    const std::vector<std::pair<uint32_t, bool>> expected = {{KEY_LEFTMETA, true},
                                                             {KEY_LEFTMETA, false}};
    EXPECT_EQ(expected, keyboardDelegate->keys);

    ASSERT_EQ(AcceleratorConfigResult::Success,
              configuration->addUserAccelerator(toActionId(AcceleratorAction::ToggleAppList),
                                                Accelerator(XKB_KEY_space, MetaDown)));
    chord({KEY_LEFTMETA}, KEY_SPACE);
    EXPECT_EQ(2, delegate.appListToggles);

    chord({KEY_LEFTMETA}, KEY_L);
    EXPECT_EQ(2, delegate.appListToggles);
    EXPECT_TRUE(session.isBlocked());
}

TEST_F(AcceleratorTest, CustomShortcutRunsItsCommandUntilRemoved)
{
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);
    auto delegateOwner = std::make_unique<RecordingKeyboardDelegate>();
    RecordingKeyboardDelegate *keyboardDelegate = delegateOwner.get();
    input::Keyboard keyboard(std::move(delegateOwner), &seat);

    const auto slot = configuration->setCustomCommand(std::nullopt, "Launcher", "launcher --toggle");
    ASSERT_TRUE(slot);
    ASSERT_EQ(AcceleratorConfigResult::Success,
              configuration->addUserAccelerator(*slot, Accelerator(XKB_KEY_space, AltDown)));
    chord({KEY_LEFTALT}, KEY_SPACE);
    EXPECT_EQ(std::vector<std::string> {"launcher --toggle"}, delegate.commands);
    EXPECT_TRUE(std::find(keyboardDelegate->keys.begin(), keyboardDelegate->keys.end(),
                          std::pair<uint32_t, bool>(KEY_SPACE, true))
                == keyboardDelegate->keys.end());

    ASSERT_TRUE(configuration->removeCustomCommand(*slot));
    chord({KEY_LEFTALT}, KEY_SPACE);
    EXPECT_EQ(1u, delegate.commands.size());
    EXPECT_TRUE(std::find(keyboardDelegate->keys.begin(), keyboardDelegate->keys.end(),
                          std::pair<uint32_t, bool>(KEY_SPACE, true))
                != keyboardDelegate->keys.end());
}

TEST_F(AcceleratorTest, WindowActionsApplyToTheActiveWindow)
{
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);

    chord({KEY_LEFTMETA}, KEY_UP);
    EXPECT_EQ(wm::WindowStateType::Maximized, window->stateType());
    chord({KEY_LEFTMETA}, KEY_UP);
    EXPECT_EQ(wm::WindowStateType::Normal, window->stateType());

    chord({KEY_LEFTALT}, KEY_LEFTBRACE);
    EXPECT_EQ(wm::WindowStateType::PrimarySnapped, window->stateType());
    chord({KEY_LEFTMETA}, KEY_RIGHT);
    EXPECT_EQ(wm::WindowStateType::SecondarySnapped, window->stateType());
    chord({KEY_LEFTMETA}, KEY_RIGHT);
    EXPECT_EQ(wm::WindowStateType::Normal, window->stateType());

    chord({KEY_LEFTMETA}, KEY_F);
    EXPECT_EQ(wm::WindowStateType::Fullscreen, window->stateType());
    chord({KEY_LEFTMETA}, KEY_F);
    EXPECT_EQ(wm::WindowStateType::Normal, window->stateType());

    chord({KEY_LEFTALT}, KEY_MINUS);
    EXPECT_EQ(wm::WindowStateType::Minimized, window->stateType());

    int closes = 0;
    window->restore();
    manager.activation()->activate(window);
    window->setCloseCallback([&closes] {
        ++closes;
    });
    chord({KEY_LEFTALT}, KEY_F4);
    EXPECT_EQ(1, closes);
}

TEST_F(AcceleratorTest, AFixedSizeWindowNeitherMaximizesNorGoesFullscreen)
{
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    window->setResizable(false);
    manager.activation()->activate(window);

    chord({KEY_LEFTMETA}, KEY_UP);
    EXPECT_EQ(wm::WindowStateType::Normal, window->stateType());
    chord({KEY_LEFTMETA}, KEY_F);
    EXPECT_EQ(wm::WindowStateType::Normal, window->stateType());

    window->setFullscreen(true);
    ASSERT_EQ(wm::WindowStateType::Fullscreen, window->stateType());
    chord({KEY_LEFTMETA}, KEY_F);
    EXPECT_EQ(wm::WindowStateType::Normal, window->stateType());
}

TEST_F(AcceleratorTest, ActionsRunWithoutAKeyUnderTheSameRestrictions)
{
    makeWindow(base::Rect(100, 100, 300, 200));
    wm::ShowDesktopController *showDesktop = manager.showDesktop();
    EXPECT_TRUE(controller->performActionWithoutKey(AcceleratorAction::ToggleShowDesktop));
    EXPECT_TRUE(showDesktop->isActive());
    EXPECT_TRUE(controller->performActionWithoutKey(AcceleratorAction::ToggleShowDesktop));
    EXPECT_FALSE(showDesktop->isActive());

    ASSERT_TRUE(session.requestLock());
    session.notifyFramePresented();
    EXPECT_FALSE(controller->performActionWithoutKey(AcceleratorAction::ToggleShowDesktop));
    EXPECT_FALSE(showDesktop->isActive());
}

TEST_F(AcceleratorTest, WindowActionsLeaveTheShellsOwnWindowsAlone)
{
    wm::Window *application = makeWindow(base::Rect(100, 100, 300, 200));
    application->minimize();
    wm::Window *desktop = makeWindow(base::Rect(0, 0, 800, 600));
    desktop->setRole(wm::WindowRole::Desktop);
    int closes = 0;
    desktop->setCloseCallback([&closes] {
        ++closes;
    });
    manager.activation()->activate(desktop);
    ASSERT_EQ(desktop, manager.activation()->activeWindow());

    chord({KEY_LEFTALT}, KEY_MINUS);
    chord({KEY_LEFTMETA}, KEY_DOWN);
    chord({KEY_LEFTMETA}, KEY_UP);
    chord({KEY_LEFTMETA}, KEY_F);
    chord({KEY_LEFTMETA}, KEY_LEFT);
    chord({KEY_LEFTALT}, KEY_F4);
    EXPECT_EQ(wm::WindowStateType::Normal, desktop->stateType());
    EXPECT_TRUE(desktop->isVisible());
    EXPECT_EQ(0, closes);

    seat.setShortcutConvention(input::ShortcutConvention::Command);
    configuration->setConvention(input::ShortcutConvention::Command);
    chord({KEY_LEFTALT}, KEY_M);
    chord({KEY_LEFTCTRL, KEY_LEFTALT}, KEY_F);
    EXPECT_EQ(wm::WindowStateType::Normal, desktop->stateType());
    EXPECT_TRUE(desktop->isVisible());
}

TEST_F(AcceleratorTest, TouchReachesTheWindowManagerBehindTheFilter)
{
    const auto normalized = [](const base::PointF &location) {
        return base::PointF(location.x() / kOutput.width(), location.y() / kOutput.height());
    };
    wm::Window *lower = makeWindow(base::Rect(100, 100, 300, 200));
    wm::Window *upper = makeWindow(base::Rect(500, 100, 300, 200));
    manager.activation()->activate(upper);

    input.onTouchDown(at(++time), 1, normalized(base::PointF(150, 150)));
    input.onTouchFrame(at(time));
    EXPECT_TRUE(lower->isActive());

    ASSERT_TRUE(manager.eventHandler()->beginMove(lower, base::PointF(150, 150), 1));
    input.onTouchMotion(at(++time), 1, normalized(base::PointF(170, 160)));
    input.onTouchFrame(at(time));
    EXPECT_EQ(base::Rect(120, 110, 300, 200), lower->bounds());
    input.onTouchUp(at(++time), 1);
    input.onTouchFrame(at(time));
    EXPECT_FALSE(manager.eventHandler()->isDragging());
}

TEST_F(AcceleratorTest, ConsumedKeysNeverReachTheClientAndOthersDo)
{
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);
    auto delegateOwner = std::make_unique<RecordingKeyboardDelegate>();
    RecordingKeyboardDelegate *keyboardDelegate = delegateOwner.get();
    input::Keyboard keyboard(std::move(delegateOwner), &seat);

    chord({KEY_LEFTMETA}, KEY_UP);
    std::vector<std::pair<uint32_t, bool>> expected = {{KEY_LEFTMETA, true}, {KEY_LEFTMETA, false}};
    EXPECT_EQ(expected, keyboardDelegate->keys);

    keyboardDelegate->keys.clear();
    chord({KEY_LEFTCTRL}, KEY_C);
    expected = {{KEY_LEFTCTRL, true}, {KEY_C, true}, {KEY_C, false}, {KEY_LEFTCTRL, false}};
    EXPECT_EQ(expected, keyboardDelegate->keys);

    keyboardDelegate->keys.clear();
    tap(KEY_VOLUMEUP);
    chord({KEY_LEFTSHIFT}, KEY_BRIGHTNESSDOWN);
    tap(KEY_MUTE);
    tap(KEY_MICMUTE);
    tap(KEY_KBDILLUMUP);
    expected = {{KEY_LEFTSHIFT, true}, {KEY_LEFTSHIFT, false}};
    EXPECT_EQ(expected, keyboardDelegate->keys);
    const std::vector<std::string> levels = {"volume-up", "mute", "microphone-mute",
                                             "keyboard-brightness-up"};
    EXPECT_EQ(levels, delegate.levels);

    keyboardDelegate->keys.clear();
    tap(KEY_PLAYPAUSE);
    EXPECT_TRUE(keyboardDelegate->keys.empty());
    EXPECT_EQ((std::vector<std::string>{"media-play-pause"}), delegate.media);
}

TEST_F(AcceleratorTest, HeldVolumeAndBrightnessKeysRepeatAtTheKeyboardRate)
{
    filter->setKeyRepeatSettings({.enabled = true,
                                  .delay = std::chrono::milliseconds(40),
                                  .interval = std::chrono::milliseconds(10)});

    press(KEY_BRIGHTNESSUP);
    EXPECT_EQ(1u, delegate.levels.size());
    EXPECT_TRUE(cutefish::test::runUntil([this] { return delegate.levels.size() >= 3; }));
    release(KEY_BRIGHTNESSUP);
    const size_t held = delegate.levels.size();
    EXPECT_GE(held, 3u);
    EXPECT_EQ(std::vector<std::string>(held, "brightness-up"), delegate.levels);
    cutefish::test::runFor(std::chrono::milliseconds(50));
    EXPECT_EQ(held, delegate.levels.size());

    delegate.levels.clear();
    press(KEY_VOLUMEDOWN);
    tap(KEY_A);
    cutefish::test::runFor(std::chrono::milliseconds(100));
    release(KEY_VOLUMEDOWN);
    EXPECT_EQ(1u, delegate.levels.size());

    delegate.levels.clear();
    press(KEY_MUTE);
    cutefish::test::runFor(std::chrono::milliseconds(100));
    release(KEY_MUTE);
    EXPECT_EQ(1u, delegate.levels.size());

    delegate.levels.clear();
    press(KEY_MICMUTE);
    cutefish::test::runFor(std::chrono::milliseconds(100));
    release(KEY_MICMUTE);
    EXPECT_EQ(1u, delegate.levels.size());

    delegate.levels.clear();
    press(KEY_KBDILLUMDOWN);
    EXPECT_TRUE(cutefish::test::runUntil([this] { return delegate.levels.size() >= 3; }));
    release(KEY_KBDILLUMDOWN);
    EXPECT_GE(delegate.levels.size(), 3u);

    filter->setKeyRepeatSettings({.enabled = false});
    delegate.levels.clear();
    press(KEY_VOLUMEUP);
    cutefish::test::runFor(std::chrono::milliseconds(100));
    release(KEY_VOLUMEUP);
    EXPECT_EQ(1u, delegate.levels.size());
}

TEST_F(AcceleratorTest, AltTabSwitchesApplicationsInMruOrderOnReleaseAndEscapeCancels)
{
    wm::Window *first = makeWindow(base::Rect(0, 0, 300, 200));
    wm::Window *second = makeWindow(base::Rect(50, 50, 300, 200));
    wm::Window *third = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(first);
    manager.activation()->activate(second);
    manager.activation()->activate(third);

    press(KEY_LEFTALT);
    tap(KEY_TAB);
    EXPECT_TRUE(cycle->isCycling());
    const std::vector<wm::Window *> order = {third, second, first};
    EXPECT_EQ(order, cycle->entries());
    EXPECT_EQ(1, cycle->selectedIndex());
    EXPECT_EQ(third, manager.activation()->activeWindow());
    tap(KEY_TAB);
    EXPECT_EQ(2, cycle->selectedIndex());
    press(KEY_LEFTSHIFT);
    tap(KEY_TAB);
    release(KEY_LEFTSHIFT);
    EXPECT_EQ(1, cycle->selectedIndex());
    tap(KEY_RIGHT);
    EXPECT_EQ(2, cycle->selectedIndex());
    tap(KEY_GRAVE);
    tap(KEY_LEFT);
    EXPECT_EQ(0, cycle->selectedIndex());
    tap(KEY_RIGHT);
    EXPECT_EQ(third, manager.activation()->activeWindow());
    release(KEY_LEFTALT);
    EXPECT_FALSE(cycle->isCycling());
    EXPECT_EQ(second, manager.activation()->activeWindow());

    const auto list = mru->buildMruWindowList();
    ASSERT_EQ(3u, list.size());
    EXPECT_EQ(second, list[0]);
    EXPECT_EQ(third, list[1]);

    press(KEY_LEFTALT);
    tap(KEY_TAB);
    tap(KEY_ESC);
    EXPECT_FALSE(cycle->isCycling());
    EXPECT_EQ(second, manager.activation()->activeWindow());
    release(KEY_LEFTALT);

    third->minimize();
    press(KEY_LEFTALT);
    tap(KEY_TAB);
    EXPECT_TRUE(third->state()->isMinimized());
    release(KEY_LEFTALT);
    EXPECT_FALSE(third->state()->isMinimized());
    EXPECT_EQ(third, manager.activation()->activeWindow());
}

TEST_F(AcceleratorTest, ThePcConventionTakesEveryKeyboardAsItIs)
{
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);
    auto delegateOwner = std::make_unique<RecordingKeyboardDelegate>();
    RecordingKeyboardDelegate *keyboardDelegate = delegateOwner.get();
    input::Keyboard keyboard(std::move(delegateOwner), &seat);

    input.onKey(at(++time), KEY_LEFTMETA, true, input::KeyboardModifierLayout::Apple);
    input.onKey(at(++time), KEY_LEFTMETA, false, input::KeyboardModifierLayout::Apple);
    EXPECT_EQ(1, delegate.appListToggles);
    input.onKey(at(++time), KEY_LEFTALT, true, input::KeyboardModifierLayout::Apple);
    input.onKey(at(++time), KEY_C, true, input::KeyboardModifierLayout::Apple);
    input.onKey(at(++time), KEY_C, false, input::KeyboardModifierLayout::Apple);
    input.onKey(at(++time), KEY_LEFTALT, false, input::KeyboardModifierLayout::Apple);
    const std::vector<std::pair<uint32_t, bool>> expected = {
            {KEY_LEFTMETA, true}, {KEY_LEFTMETA, false}, {KEY_LEFTALT, true},
            {KEY_C, true},        {KEY_C, false},        {KEY_LEFTALT, false}};
    EXPECT_EQ(expected, keyboardDelegate->keys);
}

TEST_F(AcceleratorTest, UnderTheCommandConventionTheKeyNextToTheSpaceBarSwitchesWindows)
{
    seat.setShortcutConvention(input::ShortcutConvention::Command);
    configuration->setConvention(input::ShortcutConvention::Command);
    wm::Window *first = makeWindow(base::Rect(0, 0, 300, 200));
    wm::Window *second = makeWindow(base::Rect(50, 50, 300, 200));
    manager.activation()->activate(first);
    manager.activation()->activate(second);
    auto delegateOwner = std::make_unique<RecordingKeyboardDelegate>();
    RecordingKeyboardDelegate *keyboardDelegate = delegateOwner.get();
    input::Keyboard keyboard(std::move(delegateOwner), &seat);

    press(KEY_LEFTALT);
    tap(KEY_TAB);
    EXPECT_TRUE(cycle->isCycling());
    release(KEY_LEFTALT);
    EXPECT_FALSE(cycle->isCycling());
    EXPECT_EQ(first, manager.activation()->activeWindow());
    EXPECT_TRUE(keyboardDelegate->keys.empty());

    input.onKey(at(++time), KEY_LEFTMETA, true, input::KeyboardModifierLayout::Apple);
    tap(KEY_TAB);
    EXPECT_TRUE(cycle->isCycling());
    input.onKey(at(++time), KEY_LEFTMETA, false, input::KeyboardModifierLayout::Apple);
    EXPECT_FALSE(cycle->isCycling());
    EXPECT_EQ(second, manager.activation()->activeWindow());
}

TEST_F(AcceleratorTest, ACycleTheLockInterruptedIsOverAfterUnlock)
{
    seat.setShortcutConvention(input::ShortcutConvention::Command);
    configuration->setConvention(input::ShortcutConvention::Command);
    wm::Window *first = makeWindow(base::Rect(0, 0, 300, 200));
    wm::Window *second = makeWindow(base::Rect(50, 50, 300, 200));
    manager.activation()->activate(first);
    manager.activation()->activate(second);
    auto delegateOwner = std::make_unique<RecordingKeyboardDelegate>();
    RecordingKeyboardDelegate *keyboardDelegate = delegateOwner.get();
    input::Keyboard keyboard(std::move(delegateOwner), &seat);
    press(KEY_LEFTALT);
    tap(KEY_TAB);
    ASSERT_TRUE(cycle->isCycling());

    ASSERT_TRUE(session.requestLock());
    session.notifyFramePresented();
    release(KEY_LEFTALT);
    ASSERT_TRUE(session.requestUnlock());
    session.notifyFramePresented();

    EXPECT_FALSE(cycle->isCycling());
    keyboardDelegate->keys.clear();
    tap(KEY_A);
    const std::vector<std::pair<uint32_t, bool>> expected = {{KEY_A, true}, {KEY_A, false}};
    EXPECT_EQ(expected, keyboardDelegate->keys);
}

TEST_F(AcceleratorTest, UnderTheCommandConventionApplicationsGetCommandAsCtrl)
{
    seat.setShortcutConvention(input::ShortcutConvention::Command);
    configuration->setConvention(input::ShortcutConvention::Command);
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);
    auto delegateOwner = std::make_unique<RecordingKeyboardDelegate>();
    RecordingKeyboardDelegate *keyboardDelegate = delegateOwner.get();
    input::Keyboard keyboard(std::move(delegateOwner), &seat);

    chord({KEY_LEFTALT}, KEY_C);
    const std::vector<std::pair<uint32_t, bool>> expected = {
            {KEY_LEFTCTRL, true}, {KEY_C, true}, {KEY_C, false}, {KEY_LEFTCTRL, false}};
    EXPECT_EQ(expected, keyboardDelegate->keys);

    keyboardDelegate->keys.clear();
    chord({KEY_LEFTALT}, KEY_SPACE);
    EXPECT_EQ(0, delegate.appListToggles);
    const std::vector<std::pair<uint32_t, bool>> space = {{KEY_LEFTCTRL, true},
                                                          {KEY_SPACE, true},
                                                          {KEY_SPACE, false},
                                                          {KEY_LEFTCTRL, false}};
    EXPECT_EQ(space, keyboardDelegate->keys);

    int closes = 0;
    window->setCloseCallback([&closes] {
        ++closes;
    });
    wm::Window *other = makeWindow(base::Rect(0, 0, 200, 100));
    manager.activation()->activate(window);
    keyboardDelegate->keys.clear();
    chord({KEY_LEFTALT}, KEY_Q);
    EXPECT_EQ(0, closes);
    for (int waited = 0; closes == 0 && waited < 1000; waited += 10)
        cutefish::test::runFor(std::chrono::milliseconds(10));
    EXPECT_EQ(1, closes);
    chord({KEY_LEFTMETA, KEY_LEFTALT}, KEY_H);
    EXPECT_TRUE(other->isHidden());
    EXPECT_FALSE(window->isHidden());
    chord({KEY_LEFTALT}, KEY_H);
    EXPECT_TRUE(window->isHidden());
    EXPECT_TRUE(keyboardDelegate->keys.empty());
    window->setHidden(false);
    manager.activation()->activate(window);

    chord({KEY_LEFTCTRL, KEY_LEFTALT}, KEY_F);
    EXPECT_TRUE(window->state()->isFullscreen());
    keyboardDelegate->keys.clear();
    chord({KEY_LEFTCTRL}, KEY_TAB);
    const std::vector<std::pair<uint32_t, bool>> tab = {
            {KEY_LEFTCTRL, true}, {KEY_TAB, true}, {KEY_TAB, false}, {KEY_LEFTCTRL, false}};
    EXPECT_EQ(tab, keyboardDelegate->keys);

    scene::OverviewNode node([] {
        return int64_t(0);
    });
    wm::OverviewController *overview = manager.overview();
    overview->setNodes(&node, nullptr);
    keyboardDelegate->keys.clear();
    chord({KEY_LEFTCTRL}, KEY_UP);
    EXPECT_EQ(wm::OverviewController::State::Entering, overview->state());
    chord({KEY_LEFTCTRL}, KEY_UP);
    EXPECT_EQ(wm::OverviewController::State::Exiting, overview->state());
    overview->exitImmediately();
    EXPECT_TRUE(keyboardDelegate->keys.empty());
    chord({KEY_LEFTALT}, KEY_UP);
    const std::vector<std::pair<uint32_t, bool>> up = {
            {KEY_LEFTCTRL, true}, {KEY_UP, true}, {KEY_UP, false}, {KEY_LEFTCTRL, false}};
    EXPECT_EQ(up, keyboardDelegate->keys);
    overview->setNodes(nullptr, nullptr);
}

TEST_F(AcceleratorTest, ScreenCaptureKeysGoToTheShellUnderBothConventions)
{
    auto delegateOwner = std::make_unique<RecordingKeyboardDelegate>();
    RecordingKeyboardDelegate *keyboardDelegate = delegateOwner.get();
    input::Keyboard keyboard(std::move(delegateOwner), &seat);

    tap(KEY_SYSRQ);
    chord({KEY_LEFTSHIFT}, KEY_SYSRQ);
    chord({KEY_LEFTMETA, KEY_LEFTSHIFT}, KEY_SYSRQ);
    chord({KEY_LEFTCTRL, KEY_LEFTMETA}, KEY_ESC);
    std::vector<std::string> expected = {"capture-mode", "screen", "partial", "stop-recording"};
    EXPECT_EQ(expected, delegate.captures);

    seat.setShortcutConvention(input::ShortcutConvention::Command);
    configuration->setConvention(input::ShortcutConvention::Command);
    delegate.captures.clear();
    keyboardDelegate->keys.clear();

    chord({KEY_LEFTALT, KEY_LEFTSHIFT}, KEY_3);
    chord({KEY_LEFTCTRL, KEY_LEFTALT, KEY_LEFTSHIFT}, KEY_3);
    chord({KEY_LEFTALT, KEY_LEFTSHIFT}, KEY_4);
    chord({KEY_LEFTCTRL, KEY_LEFTALT, KEY_LEFTSHIFT}, KEY_4);
    chord({KEY_LEFTALT, KEY_LEFTSHIFT}, KEY_5);
    chord({KEY_LEFTCTRL, KEY_LEFTALT}, KEY_ESC);
    tap(KEY_SYSRQ);
    chord({KEY_LEFTSHIFT}, KEY_SYSRQ);
    chord({KEY_LEFTALT, KEY_LEFTSHIFT}, KEY_SYSRQ);
    expected = {"screen",       "screen-clipboard", "partial", "partial-clipboard",
                "capture-mode", "stop-recording",   "capture-mode", "screen",
                "partial"};
    EXPECT_EQ(expected, delegate.captures);
    for (const auto &[code, pressed] : keyboardDelegate->keys) {
        EXPECT_NE(static_cast<uint32_t>(KEY_3), code);
        EXPECT_NE(static_cast<uint32_t>(KEY_4), code);
        EXPECT_NE(static_cast<uint32_t>(KEY_5), code);
    }
}

TEST_F(AcceleratorTest, TheClipboardHistoryKeyGoesToTheShellUnderBothConventions)
{
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);
    auto delegateOwner = std::make_unique<RecordingKeyboardDelegate>();
    RecordingKeyboardDelegate *keyboardDelegate = delegateOwner.get();
    input::Keyboard keyboard(std::move(delegateOwner), &seat);

    chord({KEY_LEFTMETA}, KEY_V);
    EXPECT_EQ(1, delegate.clipboardHistoryToggles);

    seat.setShortcutConvention(input::ShortcutConvention::Command);
    configuration->setConvention(input::ShortcutConvention::Command);
    keyboardDelegate->keys.clear();
    chord({KEY_LEFTCTRL, KEY_LEFTALT}, KEY_V);
    EXPECT_EQ(2, delegate.clipboardHistoryToggles);
    for (const auto &[code, pressed] : keyboardDelegate->keys)
        EXPECT_NE(static_cast<uint32_t>(KEY_V), code);
    keyboardDelegate->keys.clear();
    chord({KEY_LEFTALT}, KEY_V);
    EXPECT_EQ(2, delegate.clipboardHistoryToggles);
    const std::vector<std::pair<uint32_t, bool>> paste = {
            {KEY_LEFTCTRL, true}, {KEY_V, true}, {KEY_V, false}, {KEY_LEFTCTRL, false}};
    EXPECT_EQ(paste, keyboardDelegate->keys);
}

TEST_F(AcceleratorTest, SendPasteTypesTheApplicationsPasteShortcut)
{
    auto delegateOwner = std::make_unique<RecordingKeyboardDelegate>();
    RecordingKeyboardDelegate *keyboardDelegate = delegateOwner.get();
    input::Keyboard keyboard(std::move(delegateOwner), &seat);
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);
    seat.keyTranslator()->setTerminalProvider([this] {
        compositor::Surface *focus = seat.focusedSurface();
        const wm::Window *focused = focus ? manager.windowForSurface(focus) : nullptr;
        return focused && input::isTerminal(focused->applicationId());
    });

    seat.setShortcutConvention(input::ShortcutConvention::Command);
    configuration->setConvention(input::ShortcutConvention::Command);
    manager.sendPaste();
    const std::vector<std::pair<uint32_t, bool>> paste = {
            {KEY_LEFTCTRL, true}, {KEY_V, true}, {KEY_V, false}, {KEY_LEFTCTRL, false}};
    EXPECT_EQ(paste, keyboardDelegate->keys);

    keyboardDelegate->keys.clear();
    wm::Window *terminal = manager.createWindow(
            makeSurface({300, 200}),
            {.requestedSize = {300, 200}, .applicationId = "cutefish-terminal"});
    manager.activation()->activate(terminal);
    manager.sendPaste();
    const std::vector<std::pair<uint32_t, bool>> terminalPaste = {
            {KEY_LEFTCTRL, true}, {KEY_LEFTSHIFT, true}, {KEY_V, true},
            {KEY_V, false},       {KEY_LEFTSHIFT, false}, {KEY_LEFTCTRL, false}};
    EXPECT_EQ(terminalPaste, keyboardDelegate->keys);

    press(KEY_ENTER);
    keyboardDelegate->keys.clear();
    manager.sendPaste();
    EXPECT_TRUE(keyboardDelegate->keys.empty());
    release(KEY_ENTER);
    keyboardDelegate->keys.clear();
    cutefish::test::runFor(std::chrono::milliseconds(100));
    EXPECT_EQ(terminalPaste, keyboardDelegate->keys);

    wm::Window *desktop = makeWindow(base::Rect(0, 0, 800, 600));
    desktop->setRole(wm::WindowRole::Desktop);
    manager.activation()->activate(desktop);
    ASSERT_EQ(desktop, manager.activation()->activeWindow());
    keyboardDelegate->keys.clear();
    manager.sendPaste();
    EXPECT_TRUE(keyboardDelegate->keys.empty());

    manager.activation()->activate(window);
    ASSERT_TRUE(session.requestLock());
    session.notifyFramePresented();
    ASSERT_EQ(session::SessionState::Locked, session.state());
    keyboardDelegate->keys.clear();
    manager.sendPaste();
    EXPECT_TRUE(keyboardDelegate->keys.empty());
}

TEST_F(AcceleratorTest, APickerBorrowsTheKeyboardUntilAnotherWindowIsActivated)
{
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);
    wm::Window *picker = makeWindow(base::Rect(200, 150, 400, 300));
    picker->setRole(wm::WindowRole::Picker);
    EXPECT_FALSE(manager.activation()->canActivate(picker));

    manager.setKeyboardGrab(picker);
    EXPECT_EQ(picker->rootSurface(), seat.focusedSurface());
    EXPECT_EQ(window, manager.activation()->activeWindow());

    wm::Window *other = makeWindow(base::Rect(0, 0, 200, 100));
    manager.activation()->activate(other);
    EXPECT_EQ(nullptr, manager.keyboardGrab());
    EXPECT_EQ(other->rootSurface(), seat.focusedSurface());
}

TEST_F(AcceleratorTest, DeskKeysAddSwitchSendAndRemoveDesksUnderBothConventions)
{
    wm::DesksController *desks = manager.desks();
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);

    chord({KEY_LEFTMETA, KEY_LEFTSHIFT}, KEY_EQUAL);
    ASSERT_EQ(2u, desks->desks().size());
    EXPECT_EQ(1, desks->activeDeskIndex());
    EXPECT_FALSE(window->isVisible());
    chord({KEY_LEFTMETA}, KEY_LEFTBRACE);
    EXPECT_EQ(0, desks->activeDeskIndex());
    EXPECT_EQ(window, manager.activation()->activeWindow());

    chord({KEY_LEFTMETA, KEY_LEFTSHIFT}, KEY_RIGHTBRACE);
    EXPECT_EQ(0, desks->activeDeskIndex());
    EXPECT_EQ(desks->deskAt(1), desks->deskOf(window));
    chord({KEY_LEFTMETA, KEY_LEFTSHIFT}, KEY_2);
    EXPECT_EQ(1, desks->activeDeskIndex());
    EXPECT_EQ(window, manager.activation()->activeWindow());
    chord({KEY_LEFTMETA, KEY_LEFTSHIFT}, KEY_A);
    EXPECT_TRUE(desks->isVisibleOnAllDesks(window));
    chord({KEY_LEFTMETA, KEY_LEFTSHIFT}, KEY_A);
    EXPECT_EQ(desks->deskAt(1), desks->deskOf(window));
    chord({KEY_LEFTMETA, KEY_LEFTSHIFT}, KEY_MINUS);
    ASSERT_EQ(1u, desks->desks().size());
    EXPECT_TRUE(window->isVisible());

    seat.setShortcutConvention(input::ShortcutConvention::Command);
    configuration->setConvention(input::ShortcutConvention::Command);
    chord({KEY_LEFTCTRL, KEY_LEFTALT}, KEY_EQUAL);
    ASSERT_EQ(2u, desks->desks().size());
    EXPECT_EQ(1, desks->activeDeskIndex());
    chord({KEY_LEFTCTRL, KEY_LEFTALT}, KEY_LEFTBRACE);
    EXPECT_EQ(0, desks->activeDeskIndex());
    chord({KEY_LEFTCTRL, KEY_LEFTALT}, KEY_2);
    EXPECT_EQ(1, desks->activeDeskIndex());
    chord({KEY_LEFTCTRL, KEY_LEFTALT}, KEY_1);
    chord({KEY_LEFTCTRL}, KEY_RIGHT);
    chord({KEY_LEFTCTRL}, KEY_2);
    EXPECT_EQ(0, desks->activeDeskIndex());
    chord({KEY_LEFTCTRL, KEY_LEFTALT, KEY_LEFTSHIFT}, KEY_RIGHTBRACE);
    EXPECT_EQ(desks->deskAt(1), desks->deskOf(window));
    chord({KEY_LEFTCTRL, KEY_LEFTALT}, KEY_MINUS);
    EXPECT_EQ(1u, desks->desks().size());
}

TEST_F(AcceleratorTest, ABlockedSessionPerformsNothing)
{
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);
    ASSERT_TRUE(session.requestLock());
    session.notifyFramePresented();
    ASSERT_EQ(session::SessionState::Locked, session.state());

    chord({KEY_LEFTMETA}, KEY_UP);
    EXPECT_EQ(wm::WindowStateType::Normal, window->stateType());
    EXPECT_FALSE(controller->process(Accelerator(XKB_KEY_Up, MetaDown)));
    EXPECT_FALSE(controller->process(Accelerator(XKB_KEY_l, MetaDown)));

    tap(KEY_VOLUMEDOWN);
    tap(KEY_MICMUTE);
    tap(KEY_BRIGHTNESSUP);
    tap(KEY_KBDILLUMDOWN);
    const std::vector<std::string> levels = {"volume-down", "microphone-mute", "brightness-up",
                                             "keyboard-brightness-down"};
    EXPECT_EQ(levels, delegate.levels);
    tap(KEY_PLAYPAUSE);
    EXPECT_EQ((std::vector<std::string>{"media-play-pause"}), delegate.media);
}

TEST_F(AcceleratorTest, WindowActionsAreSwallowedWithoutAWindowAndWhilePrevented)
{
    auto delegateOwner = std::make_unique<RecordingKeyboardDelegate>();
    RecordingKeyboardDelegate *keyboardDelegate = delegateOwner.get();
    input::Keyboard keyboard(std::move(delegateOwner), &seat);
    EXPECT_TRUE(controller->process(Accelerator(XKB_KEY_Up, MetaDown)));

    controller->setPreventProcessingAccelerators(true);
    chord({KEY_LEFTMETA}, KEY_L);
    EXPECT_FALSE(session.isBlocked());
    controller->setPreventProcessingAccelerators(false);
}

TEST_F(AcceleratorTest, WindowActionsDoNothingInTheOverview)
{
    scene::OverviewNode node([] {
        return int64_t(0);
    });
    wm::OverviewController *overview = manager.overview();
    overview->setNodes(&node, nullptr);
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);
    int closes = 0;
    window->setCloseCallback([&closes] {
        ++closes;
    });

    ASSERT_TRUE(overview->enter());
    chord({KEY_LEFTMETA}, KEY_UP);
    chord({KEY_LEFTALT}, KEY_F4);
    EXPECT_EQ(wm::WindowStateType::Normal, window->stateType());
    EXPECT_EQ(0, closes);
    chord({KEY_LEFTMETA}, KEY_TAB);
    EXPECT_EQ(wm::OverviewController::State::Exiting, overview->state());

    chord({KEY_LEFTMETA}, KEY_UP);
    EXPECT_EQ(wm::WindowStateType::Maximized, window->stateType());
    overview->exitImmediately();
    overview->setNodes(nullptr, nullptr);
}

TEST_F(AcceleratorTest, FullscreenWindowsKeepNonReservedKeysExceptMetaOnes)
{
    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);
    window->setFullscreen(true);
    auto delegateOwner = std::make_unique<RecordingKeyboardDelegate>();
    RecordingKeyboardDelegate *keyboardDelegate = delegateOwner.get();
    input::Keyboard keyboard(std::move(delegateOwner), &seat);

    int closes = 0;
    window->setCloseCallback([&closes] {
        ++closes;
    });
    chord({KEY_LEFTALT}, KEY_F4);
    EXPECT_EQ(0, closes);
    EXPECT_EQ(4u, keyboardDelegate->keys.size());

    chord({KEY_LEFTMETA}, KEY_F);
    EXPECT_EQ(wm::WindowStateType::Normal, window->stateType());

    keyboardDelegate->keys.clear();
    tap(KEY_VOLUMEUP);
    EXPECT_TRUE(keyboardDelegate->keys.empty());
    EXPECT_EQ(std::vector<std::string> {"volume-up"}, delegate.levels);
}

TEST_F(AcceleratorTest, AShortcutsInhibitorTakesEveryKeyButTheReservedOnesAndMetaEscape)
{
    struct Inhibitor : input::ShortcutsInhibitorDelegate {
        compositor::Surface *surface = nullptr;
        bool active = false;

        compositor::Surface *inhibitedSurface() const override { return surface; }

        void onInhibitorActivated() override { active = true; }

        void onInhibitorDeactivated() override { active = false; }
    };

    wm::Window *window = makeWindow(base::Rect(100, 100, 300, 200));
    manager.activation()->activate(window);
    auto delegateOwner = std::make_unique<RecordingKeyboardDelegate>();
    RecordingKeyboardDelegate *keyboardDelegate = delegateOwner.get();
    input::Keyboard keyboard(std::move(delegateOwner), &seat);
    Inhibitor inhibitor;
    inhibitor.surface = window->rootSurface();
    ASSERT_TRUE(seat.shortcutsInhibition()->add(&inhibitor));
    EXPECT_TRUE(inhibitor.active);

    ASSERT_TRUE(seat.setKeyboardLayouts({"ru", "us"}, "ru"));
    chord({KEY_LEFTMETA}, KEY_V);
    EXPECT_EQ(0, delegate.clipboardHistoryToggles);
    EXPECT_EQ(4u, keyboardDelegate->keys.size());
    keyboardDelegate->keys.clear();
    chord({KEY_LEFTMETA}, KEY_UP);
    EXPECT_EQ(wm::WindowStateType::Normal, window->stateType());
    chord({KEY_LEFTALT}, KEY_TAB);
    EXPECT_FALSE(cycle->isCycling());
    EXPECT_EQ(8u, keyboardDelegate->keys.size());

    tap(KEY_VOLUMEUP);
    EXPECT_EQ(10u, keyboardDelegate->keys.size());
    EXPECT_TRUE(delegate.levels.empty());

    keyboardDelegate->keys.clear();
    chord({KEY_LEFTMETA}, KEY_ESC);
    EXPECT_FALSE(inhibitor.active);
    std::vector<std::pair<uint32_t, bool>> expected = {{KEY_LEFTMETA, true}, {KEY_LEFTMETA, false}};
    EXPECT_EQ(expected, keyboardDelegate->keys);
    chord({KEY_LEFTMETA}, KEY_UP);
    EXPECT_EQ(wm::WindowStateType::Maximized, window->stateType());
    input.onPointerMotionAbsolute(at(++time), base::PointF(window->contentBounds().topLeft() + base::Point(10, 10)));
    input.onPointerButton(at(++time), BTN_LEFT, true);
    input.onPointerButton(at(++time), BTN_LEFT, false);
    EXPECT_TRUE(inhibitor.active);

    seat.shortcutsInhibition()->remove(&inhibitor);
    keyboardDelegate->keys.clear();
    chord({KEY_LEFTMETA}, KEY_ESC);
    EXPECT_EQ(4u, keyboardDelegate->keys.size());

    ASSERT_TRUE(seat.shortcutsInhibition()->add(&inhibitor));
    chord({KEY_LEFTMETA}, KEY_L);
    EXPECT_TRUE(session.isBlocked());
    chord({KEY_LEFTMETA}, KEY_V);
    EXPECT_EQ(0, delegate.clipboardHistoryToggles);
    EXPECT_FALSE(inhibitor.active);
    seat.shortcutsInhibition()->remove(&inhibitor);
}

// The keys go through the input path, and each press is asked of what
// Chromium exports for View > Zoom In, Zoom Out and Actual Size: Control with
// "+", "-" and "0"; and of Control with "?", which takes Shift.
TEST_F(AcceleratorTest, HeldKeysMatchChromiumsZoomEntriesAsTheMenuBarAsks)
{
    std::optional<Accelerator> pressed;
    filter->onKeyPressed = [&](const Accelerator &accelerator) { pressed = accelerator; };
    const auto entryFor = [&](input::ShortcutConvention convention, std::initializer_list<uint32_t> modifiers,
                              uint32_t code) {
        pressed.reset();
        for (uint32_t modifier : modifiers)
            press(modifier);
        press(code);
        std::string result;
        if (pressed && menuShortcutCanMatch(pressed->keysym(), pressed->modifiers())) {
            const MenuShortcutPress shortcut(convention, false, false, configuration.get(),
                                             pressedKey(*seat.xkbTracker(), pressed->keysym(), pressed->modifiers(),
                                                        pressed->evdevCode()));
            for (const char *key : {"+", "-", "0", "?"}) {
                if (shortcut.matches(key, ui::ControlModifier))
                    result += key;
            }
        }
        release(code);
        for (auto it = std::rbegin(modifiers); it != std::rend(modifiers); ++it)
            release(*it);
        return result;
    };
    const auto command = input::ShortcutConvention::Command;
    const auto pc = input::ShortcutConvention::Pc;

    EXPECT_EQ("+", entryFor(command, {KEY_LEFTMETA}, KEY_EQUAL));
    EXPECT_EQ("+", entryFor(command, {KEY_LEFTMETA, KEY_LEFTSHIFT}, KEY_EQUAL));
    EXPECT_EQ("+", entryFor(command, {KEY_LEFTMETA}, KEY_KPPLUS));
    EXPECT_EQ("-", entryFor(command, {KEY_LEFTMETA}, KEY_MINUS));
    EXPECT_EQ("-", entryFor(command, {KEY_LEFTMETA}, KEY_KPMINUS));
    EXPECT_EQ("0", entryFor(command, {KEY_LEFTMETA}, KEY_0));
    EXPECT_EQ("", entryFor(command, {KEY_LEFTCTRL}, KEY_EQUAL));
    EXPECT_EQ("+", entryFor(pc, {KEY_LEFTCTRL}, KEY_EQUAL));
    EXPECT_EQ("+", entryFor(pc, {KEY_RIGHTCTRL, KEY_RIGHTSHIFT}, KEY_EQUAL));
    EXPECT_EQ("-", entryFor(pc, {KEY_LEFTCTRL}, KEY_MINUS));
    EXPECT_EQ("?", entryFor(command, {KEY_LEFTMETA, KEY_LEFTSHIFT}, KEY_SLASH));
    EXPECT_EQ("", entryFor(command, {KEY_LEFTMETA}, KEY_SLASH));

    // Num Lock changes what the keypad's digits are, not its plus and minus.
    tap(KEY_NUMLOCK);
    EXPECT_EQ("+", entryFor(command, {KEY_LEFTMETA}, KEY_KPPLUS));
    EXPECT_EQ("-", entryFor(command, {KEY_LEFTMETA}, KEY_KPMINUS));
    tap(KEY_NUMLOCK);

    // A layout with plus on a key of its own types it there without Shift.
    ASSERT_TRUE(seat.xkbTracker()->updateKeyboardLayout("de"));
    EXPECT_EQ("+", entryFor(command, {KEY_LEFTMETA}, KEY_RIGHTBRACE));
    EXPECT_EQ("-", entryFor(command, {KEY_LEFTMETA}, KEY_SLASH));
    EXPECT_EQ("", entryFor(command, {KEY_LEFTMETA}, KEY_EQUAL));
}

TEST_F(AcceleratorTest, SystemChordsWorkAcrossXkbScriptsWithoutChangingClientInput)
{
    wm::Window *window = makeWindow({100, 100, 300, 200});
    manager.activation()->activate(window);
    auto owner = std::make_unique<RecordingKeyboardDelegate>();
    auto *client = owner.get();
    input::Keyboard keyboard(std::move(owner), &seat);

    int expected = 0;
    for (const char *layout : {"ru", "gr", "ara", "il"}) {
        SCOPED_TRACE(layout);
        for (const std::vector<std::string> layouts : {
                     std::vector<std::string>{layout}, {"us", layout}, {layout, "us"}}) {
            ASSERT_TRUE(seat.setKeyboardLayouts(layouts, layout));
            controller->setUsePositionalLookup(usesPositionalShortcuts(*seat.xkbTracker()));
            const auto native = seat.xkbTracker()->baseKeysym(KEY_V);
            ASSERT_NE(native, XKB_KEY_v);
            ASSERT_NE(native, XKB_KEY_NoSymbol);
            uint32_t observed = 0;
            filter->onKeyPressed = [&](const Accelerator &key) {
                if (key.evdevCode() == KEY_V)
                    observed = key.keysym();
            };
            client->keys.clear();
            chord({KEY_LEFTMETA}, KEY_V);
            EXPECT_EQ(++expected, delegate.clipboardHistoryToggles);
            EXPECT_EQ(native, observed); // The shell/menubar still see the native keysym.
            EXPECT_EQ((std::vector<std::pair<uint32_t, bool>>{
                              {KEY_LEFTMETA, true}, {KEY_LEFTMETA, false}}), client->keys);
            client->keys.clear();
            tap(KEY_V);
            EXPECT_EQ((std::vector<std::pair<uint32_t, bool>>{{KEY_V, true}, {KEY_V, false}}), client->keys);
            EXPECT_EQ(native, seat.clientXkbTracker()->baseKeysym(KEY_V));
            chord({KEY_LEFTMETA, KEY_LEFTSHIFT}, KEY_V);
            EXPECT_EQ(expected, delegate.clipboardHistoryToggles);
            filter->onKeyPressed = {};
        }
    }

    ASSERT_TRUE(seat.setKeyboardLayouts({"gr"}, "gr"));
    ASSERT_EQ(XKB_KEY_ISO_Level3_Shift, seat.xkbTracker()->baseKeysym(KEY_RIGHTALT));
    chord({KEY_LEFTMETA, KEY_RIGHTALT}, KEY_V);
    EXPECT_EQ(expected, delegate.clipboardHistoryToggles);
    ASSERT_TRUE(seat.setKeyboardLayouts({"ru", "us"}, "ru"));
    seat.setShortcutConvention(input::ShortcutConvention::Command);
    configuration->setConvention(input::ShortcutConvention::Command);
    chord({KEY_LEFTCTRL, KEY_LEFTALT}, KEY_V);
    EXPECT_EQ(++expected, delegate.clipboardHistoryToggles);
    chord({KEY_LEFTALT}, KEY_V); // Command+V belongs to the client.
    EXPECT_EQ(expected, delegate.clipboardHistoryToggles);
}

TEST_F(AcceleratorTest, NonLatinShortcutFollowsTheConfiguredLatinMapNotQwerty)
{
    AcceleratorService service(configuration.get(), controller.get(), seat.xkbTracker());
    const auto slot = configuration->setCustomCommand(std::nullopt, "Test", "test");
    ASSERT_TRUE(slot);
    ASSERT_EQ(AcceleratorConfigResult::Success,
              configuration->addUserAccelerator(*slot, Accelerator(XKB_KEY_q, MetaDown)));
    for (const char *active : {"fr", "ru"}) {
        ASSERT_TRUE(seat.setKeyboardLayouts({"ru", "fr"}, active));
        controller->setUsePositionalLookup(usesPositionalShortcuts(*seat.xkbTracker()));
        EXPECT_EQ("q", parse(service.describeKey(KEY_A, 0))["keyName"].toString());
        const auto count = delegate.commands.size();
        chord({KEY_LEFTMETA}, KEY_A); // A on US, Q on French AZERTY.
        EXPECT_EQ(count + 1, delegate.commands.size());
        chord({KEY_LEFTMETA}, KEY_Q);
        EXPECT_EQ(count + 1, delegate.commands.size());
    }
    // Dvorak puts V on a US punctuation key. Once resolved, don't feed it
    // through the positional punctuation mapping again.
    for (const char *active : {"us-dvorak", "ru"}) {
        ASSERT_TRUE(seat.setKeyboardLayouts({"ru", "us-dvorak"}, active));
        controller->setUsePositionalLookup(usesPositionalShortcuts(*seat.xkbTracker()));
        const auto count = delegate.clipboardHistoryToggles;
        chord({KEY_LEFTMETA}, KEY_DOT);
        EXPECT_EQ(count + 1, delegate.clipboardHistoryToggles);
        chord({KEY_LEFTMETA}, KEY_V);
        EXPECT_EQ(count + 1, delegate.clipboardHistoryToggles);
    }
}

TEST_F(AcceleratorTest, NativeCustomBindingWinsAndNewBindingsTravelWithTheLayout)
{
    AcceleratorService service(configuration.get(), controller.get(), seat.xkbTracker());
    ASSERT_TRUE(seat.setKeyboardLayouts({"ru", "us"}, "ru"));
    const auto slot = configuration->setCustomCommand(std::nullopt, "Test", "test");
    ASSERT_TRUE(slot);
    const auto native = seat.xkbTracker()->baseKeysym(KEY_V);
    ASSERT_EQ(AcceleratorConfigResult::Success,
              configuration->addUserAccelerator(*slot, Accelerator(native, MetaDown)));
    chord({KEY_LEFTMETA}, KEY_V);
    EXPECT_EQ(1u, delegate.commands.size());
    EXPECT_EQ(0, delegate.clipboardHistoryToggles);
    ASSERT_TRUE(seat.setKeyboardLayouts({"ru", "us"}, "us"));
    chord({KEY_LEFTMETA}, KEY_V);
    EXPECT_EQ(1, delegate.clipboardHistoryToggles);

    ASSERT_TRUE(seat.setKeyboardLayouts({"ru", "us"}, "ru"));
    auto result = parse(service.addAccelerator("toggle-app-list", KEY_K, 0, MetaDown));
    ASSERT_EQ("success", result["result"].toString());
    for (const char *active : {"ru", "us"}) {
        ASSERT_TRUE(seat.setKeyboardLayouts({"ru", "us"}, active));
        auto count = delegate.appListToggles;
        chord({KEY_LEFTMETA}, KEY_K);
        EXPECT_EQ(count + 1, delegate.appListToggles);
    }
    EXPECT_EQ("success", parse(service.removeAccelerator("toggle-app-list", XKB_KEY_k, MetaDown))["result"].toString());
}

TEST_F(AcceleratorTest, RepeatStopsOnPhysicalReleaseAfterSwitchingXkbGroup)
{
    filter->setKeyRepeatSettings({.enabled = true, .delay = std::chrono::milliseconds(25),
                                  .interval = std::chrono::milliseconds(10)});
    ASSERT_TRUE(seat.setKeyboardLayouts({"ru", "us"}, "ru"));
    ASSERT_EQ(AcceleratorConfigResult::Success, configuration->addUserAccelerator(
            toActionId(AcceleratorAction::VolumeUp), Accelerator(XKB_KEY_j, MetaDown)));
    press(KEY_LEFTMETA);
    press(KEY_J);
    ASSERT_TRUE(cutefish::test::runUntil([this] { return delegate.levels.size() >= 2; }));
    ASSERT_TRUE(seat.setKeyboardLayouts({"ru", "us"}, "us"));
    release(KEY_J);
    const auto count = delegate.levels.size();
    cutefish::test::runFor(std::chrono::milliseconds(50));
    EXPECT_EQ(count, delegate.levels.size());
    release(KEY_LEFTMETA);
}

TEST_F(AcceleratorTest, AnIneligibleNativeBindingDoesNotFallThroughToAnotherAction)
{
    ASSERT_TRUE(seat.setKeyboardLayouts({"ru"}, "ru"));
    ASSERT_EQ(AcceleratorConfigResult::Success, configuration->addUserAccelerator(
            toActionId(AcceleratorAction::CloseWindow),
            Accelerator(seat.xkbTracker()->baseKeysym(KEY_V), MetaDown)));
    // There is no active window to close. Do not try clipboard history next.
    chord({KEY_LEFTMETA}, KEY_V);
    EXPECT_EQ(0, delegate.clipboardHistoryToggles);
}
