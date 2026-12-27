// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "compositor/fifo_barrier.h"

using cutefish::compositor::FifoBarrier;

TEST(FifoBarrierTest, AWaitConstrainsOnlyThePreviousAppliedBarrier)
{
    FifoBarrier barrier;
    EXPECT_FALSE(barrier.blocks({true, true}, false));
    barrier.set();
    EXPECT_EQ(barrier.select("left"), FifoBarrier::Selection::PacerChanged);
    EXPECT_TRUE(barrier.blocks({false, true}, false));
    EXPECT_TRUE(barrier.blocks({true, true}, false));
    EXPECT_FALSE(barrier.blocks({true, false}, false));
    EXPECT_FALSE(barrier.blocks({false, true}, true));
    const auto ticket = barrier.capture("left", 1);
    ASSERT_TRUE(ticket);
    EXPECT_FALSE(barrier.capture("right", 1));
    EXPECT_FALSE(barrier.capture("left", 0));
    EXPECT_FALSE(barrier.complete(*ticket, "right", 1));
    EXPECT_FALSE(barrier.complete(*ticket, "left", 2));
    EXPECT_TRUE(barrier.complete(*ticket, "left", 1));
    EXPECT_FALSE(barrier.blocks({true, true}, false));
    barrier.set();
    barrier.select("left");
    EXPECT_FALSE(barrier.complete(*ticket, "left", 1));
    EXPECT_TRUE(barrier.blocks({false, true}, false));
}

TEST(FifoBarrierTest, AChangedPacerInvalidatesEvenAnOldTicketForTheSameOutput)
{
    FifoBarrier barrier;
    barrier.set();
    barrier.select("left");
    const auto ticket = barrier.capture("left", 1);
    ASSERT_TRUE(ticket);
    barrier.select("right");
    barrier.select("left");
    EXPECT_FALSE(barrier.complete(*ticket, "left", 1));
    const auto fresh = barrier.capture("left", 2);
    ASSERT_TRUE(fresh);
    EXPECT_TRUE(barrier.complete(*fresh, "left", 2));
    EXPECT_FALSE(barrier.complete(*fresh, "left", 2));
}

TEST(FifoBarrierTest, NoPacingOutputAllowsForwardProgress)
{
    FifoBarrier barrier;
    barrier.set();
    barrier.select("left");
    EXPECT_TRUE(barrier.needsOpportunity("left"));
    EXPECT_EQ(barrier.select(std::nullopt), FifoBarrier::Selection::Cleared);
    EXPECT_FALSE(barrier.active());
    EXPECT_FALSE(barrier.blocks({true, true}, false));
}
