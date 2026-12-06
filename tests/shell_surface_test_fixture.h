// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/shell_surface_unittest.cc
//           chromium/src/components/exo/xdg_shell_surface_unittest.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#ifndef CUTEFISH_TESTS_SHELL_SURFACE_TEST_FIXTURE_H_
#define CUTEFISH_TESTS_SHELL_SURFACE_TEST_FIXTURE_H_

#include <gtest/gtest.h>
#include <linux/input-event-codes.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include "base/geometry.h"
#include "compositor/compositor.h"
#include "compositor/shm_pool.h"
#include "compositor/sub_surface.h"
#include "compositor/surface.h"
#include "decoration/decoration_theme.h"
#include "decoration/shadow_node.h"
#include "display/display_manager.h"
#include "fake_renderer.h"
#include "input/input_manager.h"
#include "input/seat.h"
#include "loop_test_util.h"
#include "scene/node.h"
#include "scene/scene.h"
#include "scene/surface_node.h"
#include "scene/window_animation.h"
#include "shm_test_util.h"
#include "wm/activation.h"
#include "wm/shadow_controller.h"
#include "wm/shell_surface.h"
#include "wm/toplevel_event_handler.h"
#include "wm/window.h"
#include "wm/window_manager.h"
#include "wm/window_state.h"
#include "wm/wm_shadow_controller_delegate.h"

using namespace cutefish;
using namespace cutefish::wm;

namespace {

const base::Rect kOutput(0, 0, 1000, 800);

struct Recorder {
    std::vector<ShellSurface::ConfigureState> configures;
    std::vector<uint32_t> serials;
    std::vector<base::Rect> popupConfigures;
    int closes = 0;
    uint32_t nextSerial = 1;

    ShellSurface::ConfigureState last() const { return configures.back(); }
};

class ShellSurfaceTest : public testing::Test
{
protected:
    decoration::Theme shadowTheme;
    decoration::ShadowProvider shadowProvider {&shadowTheme};
    WmShadowControllerDelegate shadowDelegate;
    scene::Scene scene;
    scene::Node *surfaceContainer =
            scene.root()->addChild(std::make_unique<scene::Node>("surfaces"));
    compositor::Compositor compositor {surfaceContainer};
    testsupport::FakeRenderer renderer;
    input::Seat seat {&compositor};
    input::InputManager input {&seat};
    WindowManager manager {&compositor, &seat};

    std::vector<std::unique_ptr<compositor::Surface>> surfaces;
    std::vector<std::unique_ptr<ShellSurface>> shells;
    std::vector<std::unique_ptr<Recorder>> recorders;
    std::shared_ptr<compositor::ShmPool> pool = testsupport::makePool(8 << 20);

    void SetUp() override
    {
        scene.setSize(kOutput.size());
        manager.setOutputBounds(kOutput);
        input.setBounds(kOutput.size());
        input.setEventSink(&manager);
    }

    void TearDown() override
    {
        shells.clear();
        seat.shutdown();
    }

    std::unique_ptr<ShellSurface> takeShell(ShellSurface *shell)
    {
        auto it = std::find_if(shells.begin(), shells.end(),
                               [shell](const std::unique_ptr<ShellSurface> &owned) {
                                   return owned.get() == shell;
                               });
        std::unique_ptr<ShellSurface> owned = std::move(*it);
        shells.erase(it);
        return owned;
    }

    std::unique_ptr<compositor::Surface> takeSurface(compositor::Surface *surface)
    {
        auto it = std::find_if(surfaces.begin(), surfaces.end(),
                               [surface](const std::unique_ptr<compositor::Surface> &owned) {
                                   return owned.get() == surface;
                               });
        std::unique_ptr<compositor::Surface> owned = std::move(*it);
        surfaces.erase(it);
        return owned;
    }

    // A toplevel's surface node is relative to its window's node; a popup's is not.
    static base::Point surfacePosition(ShellSurface *shell)
    {
        return shell->rootSurface()->node()->absolutePosition();
    }

    compositor::Surface *makeSurface()
    {
        surfaces.push_back(compositor.createSurface());
        return surfaces.back().get();
    }

    void attach(compositor::Surface *surface, const base::Size &size)
    {
        auto buffer = pool->createBuffer(size, 0, size.width() * 4, render::PixelFormat::Bgrx8888,
                                         nullptr);
        surface->attach(buffer, {});
        surface->damage(base::Rect(base::Point(), size));
    }

    ShellSurface *makeShell(Recorder **recorderOut = nullptr)
    {
        recorders.push_back(std::make_unique<Recorder>());
        Recorder *recorder = recorders.back().get();
        shells.push_back(std::make_unique<ShellSurface>(&manager, makeSurface()));
        ShellSurface *shell = shells.back().get();

        shell->setConfigureCallback([recorder](const ShellSurface::ConfigureState &state) {
            recorder->configures.push_back(state);
            recorder->serials.push_back(recorder->nextSerial);
            return recorder->nextSerial++;
        });
        shell->setPopupConfigureCallback([recorder](const base::Rect &bounds) {
            recorder->popupConfigures.push_back(bounds);
            recorder->serials.push_back(recorder->nextSerial);
            return recorder->nextSerial++;
        });
        shell->setCloseCallback([recorder] {
            ++recorder->closes;
        });

        if (recorderOut)
            *recorderOut = recorder;
        return shell;
    }

    ShellSurface *makeMappedToplevel(const base::Size &size, Recorder **recorderOut = nullptr)
    {
        Recorder *recorder = nullptr;
        ShellSurface *shell = makeShell(&recorder);
        shell->setToplevel();
        shell->rootSurface()->commit();
        EXPECT_EQ(1u, recorder->configures.size());
        EXPECT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
        attach(shell->rootSurface(), size);
        shell->rootSurface()->commit();
        compositor.updateTextures(renderer);
        if (recorderOut)
            *recorderOut = recorder;
        return shell;
    }
};

} // namespace

#endif // CUTEFISH_TESTS_SHELL_SURFACE_TEST_FIXTURE_H_
