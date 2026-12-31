// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "backend/headless/headless_backend.h"
#include "compositor/compositor.h"
#include "loop_test_util.h"
#include "scene/scene.h"

using namespace cutefish;

TEST(HeadlessBackendTest, AdvancesAnimationsBeforeEachPresentation)
{
    scene::Scene scene;
    compositor::Compositor compositor(scene.root());
    backend::HeadlessBackend backend(&compositor, 1);
    int started = 0;
    int presented = 0;
    double previous = -1;
    auto begin = compositor.frameStarted.connect([&](double time) {
        EXPECT_EQ(started, presented);
        EXPECT_GT(time, previous);
        previous = time;
        ++started;
    });
    auto present = backend.aboutToPresent.connect([&] {
        ++presented;
        EXPECT_EQ(started, presented);
    });
    backend.startClock();
    ASSERT_TRUE(test::runUntil([&] { return presented >= 3; }));
}
