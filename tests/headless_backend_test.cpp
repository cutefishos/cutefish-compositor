// Copyright 2026 The Cutefish Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "backend/headless/headless_backend.h"
#include "compositor/buffer.h"
#include "compositor/compositor.h"
#include "compositor/surface.h"
#include "loop_test_util.h"
#include "scene/scene.h"
#include "shm_test_util.h"

using namespace cutefish;
using namespace std::chrono_literals;

TEST(HeadlessBackendTest, OnlyTicksWhenRequested)
{
    scene::Scene scene;
    compositor::Compositor compositor(scene.root());
    backend::HeadlessBackend headless(&compositor, 1);
    unsigned frames = 0;
    auto observe = headless.aboutToPresent.connect([&] { ++frames; });
    headless.startClock();
    ASSERT_TRUE(test::runUntil([&] { return frames == 1; }, 1s));
    test::runFor(60ms);
    EXPECT_EQ(frames, 1u);
    for (unsigned i = 0; i < 5; ++i)
        headless.requestFrame();
    ASSERT_TRUE(test::runUntil([&] { return frames >= 2; }, 1s));
    test::runFor(60ms);
    EXPECT_EQ(frames, 2u);
}

TEST(HeadlessBackendTest, CommittedCallbacksRestartAnIdleClock)
{
    scene::Scene scene;
    scene.setSize({1920, 1080});
    compositor::Compositor compositor(scene.root());
    backend::HeadlessBackend headless(&compositor, 1);
    unsigned frames = 0;
    unsigned callbacks = 0;
    auto observe = headless.aboutToPresent.connect([&] { ++frames; });
    headless.startClock();
    ASSERT_TRUE(test::runUntil([&] { return frames == 1; }, 1s));

    const auto pool = testsupport::makePool(256);
    ASSERT_TRUE(pool);
    const auto surface = compositor.createSurface();
    surface->attach(pool->createBuffer({8, 8}, 0, 32, render::PixelFormat::Bgra8888,
                                      nullptr), {});
    surface->requestFrameCallback([&](std::optional<uint32_t> when) {
        if (!when)
            return;
        ++callbacks;
        // Like a request received after a wayland callback, this creates
        // demand even if the shared buffer pixels haven't changed.
        surface->requestFrameCallback([&](std::optional<uint32_t> next) {
            if (next)
                ++callbacks;
        });
        surface->commit();
    });
    surface->commit();

    ASSERT_TRUE(test::runUntil([&] { return callbacks == 2; }, 1s));
    test::runFor(60ms);
    EXPECT_EQ(frames, 3u);
}
