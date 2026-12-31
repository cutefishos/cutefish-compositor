// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_TESTS_ACCELERATOR_TEST_FIXTURE_H_
#define CUTEFISH_TESTS_ACCELERATOR_TEST_FIXTURE_H_

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "base/geometry.h"
#include "accelerators/accelerator.h"
#include "accelerators/accelerator_configuration.h"
#include "accelerators/accelerator_controller.h"
#include "accelerators/accelerator_delegate.h"
#include "accelerators/accelerator_filter.h"
#include "accelerators/accelerator_history.h"
#include "accelerators/accelerator_launchpad_state_machine.h"
#include "accelerators/accelerator_manager.h"
#include "accelerators/accelerator_map.h"
#include "accelerators/accelerator_service.h"
#include "accelerators/accelerator_table.h"
#include "base/event_loop.h"
#include "base/json.h"
#include "base/settings.h"
#include "compositor/compositor.h"
#include "compositor/surface.h"
#include "core/main_loop.h"
#include "fake_renderer.h"
#include "input/input_manager.h"
#include "input/key_translator.h"
#include "input/keyboard.h"
#include "input/keyboard_settings.h"
#include "input/keyboard_delegate.h"
#include "input/seat.h"
#include "input/xkb_tracker.h"
#include "input_test_util.h"
#include "loop_test_util.h"
#include "scene/node.h"
#include "scene/overview_node.h"
#include "scene/scene.h"
#include "session/secure_container.h"
#include "session/session_controller.h"
#include "session/session_teardown.h"
#include "shm_test_util.h"
#include "wm/activation.h"
#include "wm/desks/desks_controller.h"
#include "wm/mru_window_tracker.h"
#include "wm/overview/overview_controller.h"
#include "wm/show_desktop_controller.h"
#include "wm/toplevel_event_handler.h"
#include "wm/window.h"
#include "wm/window_cycle_controller.h"
#include "wm/window_manager.h"
#include "wm/window_state.h"

using namespace cutefish;
using namespace cutefish::accelerators;
using cutefish::base::Settings;

namespace {

input::Timestamp at(int ms)
{
    return input::Timestamp(std::chrono::milliseconds(ms));
}

const base::Rect kOutput(0, 0, 1000, 800);

class RecordingDelegate : public AcceleratorDelegate
{
public:
    void toggleAppList() override { ++appListToggles; }
    void takeScreenshot(bool toClipboard) override
    {
        captures.push_back(toClipboard ? "screen-clipboard" : "screen");
    }
    void takePartialScreenshot(bool toClipboard) override
    {
        captures.push_back(toClipboard ? "partial-clipboard" : "partial");
    }
    void startCaptureMode() override { captures.push_back("capture-mode"); }
    void stopScreenRecording() override { captures.push_back("stop-recording"); }
    void toggleClipboardHistory() override { ++clipboardHistoryToggles; }
    void mediaPlayPause() override { media.push_back("media-play-pause"); }
    void mediaPause() override { media.push_back("media-pause"); }
    void mediaPrevious() override { media.push_back("media-previous"); }
    void mediaNext() override { media.push_back("media-next"); }
    void mediaStop() override { media.push_back("media-stop"); }
    void volumeDown() override { levels.push_back("volume-down"); }
    void volumeUp() override { levels.push_back("volume-up"); }
    void toggleMute() override { levels.push_back("mute"); }
    void toggleMicrophoneMute() override { levels.push_back("microphone-mute"); }
    void brightnessDown() override { levels.push_back("brightness-down"); }
    void brightnessUp() override { levels.push_back("brightness-up"); }
    void keyboardBrightnessDown() override { levels.push_back("keyboard-brightness-down"); }
    void keyboardBrightnessUp() override { levels.push_back("keyboard-brightness-up"); }
    void runCommand(const std::string &command) override { commands.push_back(command); }

    int appListToggles = 0;
    int clipboardHistoryToggles = 0;
    std::vector<std::string> captures;
    std::vector<std::string> levels;
    std::vector<std::string> media;
    std::vector<std::string> commands;
};

class RecordingKeyboardDelegate : public input::KeyboardDelegate
{
public:

    bool canAcceptKeyboardEventsForSurface(compositor::Surface *) const override { return true; }

    void onKeyboardEnter(compositor::Surface *, const PressedKeys &) override { }

    void onKeyboardLeave(compositor::Surface *) override { }

    uint32_t onKeyboardKey(input::Timestamp, uint32_t evdevCode, bool pressed) override
    {
        keys.push_back({evdevCode, pressed});
        return 0;
    }

    void onKeyboardModifiers(const input::KeyboardModifiers &) override { }

    void onKeyboardLayoutUpdated(const std::string &) override { }

    void onKeyRepeatSettingsChanged(bool, std::chrono::milliseconds,
                                    std::chrono::milliseconds) override
    {
    }

    std::vector<std::pair<uint32_t, bool>> keys;
};

class AcceleratorTest : public testing::Test
{
protected:
    scene::Scene scene;
    scene::Node *surfaceContainer =
            scene.root()->addChild(std::make_unique<scene::Node>("surfaces"));
    scene::Node *secureNode =
            scene.root()->addChild(std::make_unique<scene::Node>("secure"));
    compositor::Compositor compositor {surfaceContainer};
    testsupport::FakeRenderer renderer;
    input::Seat seat {&compositor};
    input::InputManager input {&seat};
    wm::WindowManager manager {&compositor, &seat};
    session::SecureContainer secure {secureNode};
    session::SessionTeardown teardown {&seat, &manager};
    session::SessionController session {&secure, &teardown};

    input_test::TemporaryDirectory directory;
    input::KeyboardSettings keyboardSettings {directory.filePath("keyboard.conf")};
    std::unique_ptr<AcceleratorConfiguration> configuration;
    RecordingDelegate delegate;
    std::unique_ptr<wm::MruWindowTracker> mru;
    std::unique_ptr<wm::WindowCycleController> cycle;
    std::unique_ptr<AcceleratorController> controller;
    std::unique_ptr<AcceleratorFilter> filter;

    std::vector<std::unique_ptr<compositor::Surface>> surfaces;
    std::shared_ptr<compositor::ShmPool> pool = testsupport::makePool(1 << 20);

    void SetUp() override
    {
        scene.setSize(kOutput.size());
        manager.setOutputBounds(kOutput);
        input.setBounds(kOutput.size());
        seat.setSessionGate(&session);
        manager.setSessionGate(&session);
        secure.setOutputs({{"out", kOutput}});
        ASSERT_TRUE(seat.xkbTracker()->updateKeyboardLayout("us"));

        configuration = std::make_unique<AcceleratorConfiguration>(
                directory.filePath("compositor.conf"));
        configuration->initialize();
        mru = std::make_unique<wm::MruWindowTracker>(&manager);
        cycle = std::make_unique<wm::WindowCycleController>(&manager, mru.get());
        teardown.setWindowCycle(cycle.get());
        CommandContext context;
        context.windowManager = &manager;
        context.windowCycle = cycle.get();
        context.session = &session;
        context.delegate = &delegate;
        context.keyboard = &keyboardSettings;
        controller = std::make_unique<AcceleratorController>(configuration.get(), context,
                                                             [this] {
                                                                 return !seat.pressedKeys()
                                                                                 .empty();
                                                             });
        filter = std::make_unique<AcceleratorFilter>(controller.get(), seat.xkbTracker(),
                                                     &manager, cycle.get(), &manager);
        input.setEventSink(filter.get());
    }

    void TearDown() override
    {
        input.setEventSink(nullptr);
        filter.reset();
        controller.reset();
        teardown.setWindowCycle(nullptr);
        cycle.reset();
        mru.reset();
        seat.shutdown();
    }

    compositor::Surface *makeSurface(const base::Size &size)
    {
        surfaces.push_back(compositor.createSurface());
        compositor::Surface *surface = surfaces.back().get();
        auto buffer = pool->createBuffer(size, 0, size.width() * 4,
                                         render::PixelFormat::Bgrx8888,
                                         nullptr);
        surface->attach(buffer, {});
        surface->damage(base::Rect(base::Point(), size));
        surface->commit();
        compositor.updateTextures(renderer);
        return surface;
    }

    wm::Window *makeWindow(const base::Rect &bounds)
    {
        wm::Window *window =
                manager.createWindow(makeSurface(bounds.size()), {.requestedSize = bounds.size()});
        window->setBounds(bounds);
        return window;
    }

    int time = 0;

    void press(uint32_t code) { input.onKey(at(++time), code, true); }

    void release(uint32_t code) { input.onKey(at(++time), code, false); }

    void tap(uint32_t code)
    {
        press(code);
        release(code);
    }

    void chord(std::initializer_list<uint32_t> modifiers, uint32_t key)
    {
        for (uint32_t modifier : modifiers)
            press(modifier);
        tap(key);
        for (auto it = std::rbegin(modifiers); it != std::rend(modifiers); ++it)
            release(*it);
    }
};

base::json::Value parse(const std::string &json)
{
    return base::json::Value::parse(json).value_or(base::json::Value());
}

} // namespace

#endif // CUTEFISH_TESTS_ACCELERATOR_TEST_FIXTURE_H_
