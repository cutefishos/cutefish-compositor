// Copyright 2026 The Cutefish Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "shell/menubar/pipewire_reconnect.h"

using cutefish::shell::PipeWireReconnectBackoff;
using namespace std::chrono_literals;

TEST(PipeWireReconnectTest, BacksOffAndKeepsTrying)
{
    PipeWireReconnectBackoff retry;
    PipeWireReconnectBackoff::Time now {};
    for (auto delay : {1s, 2s, 4s, 8s, 15s, 15s}) {
        EXPECT_EQ(retry.failed(now), delay);
        now += delay;
    }
}

TEST(PipeWireReconnectTest, OnlyStableConnectionsResetRetryDelay)
{
    PipeWireReconnectBackoff retry;
    const PipeWireReconnectBackoff::Time now {};
    EXPECT_EQ(retry.failed(now), 1s);
    retry.connected(now + 1s);
    EXPECT_EQ(retry.failed(now + 1500ms), 2s);
    retry.connected(now + 4s);
    EXPECT_EQ(retry.failed(now + 14s), 1s);
}
