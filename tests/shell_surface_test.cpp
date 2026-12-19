// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/shell_surface_unittest.cc
//           chromium/src/components/exo/xdg_shell_surface_unittest.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "shell_surface_test_fixture.h"

namespace {

class SnapshotRenderer final : public testsupport::FakeRenderer
{
public:
    bool renderToTexture(std::unique_ptr<render::Texture> &texture, const base::Rect &bounds,
                         const std::function<void()> &paint) override
    {
        paint();
        std::vector<uint8_t> pixels(bounds.width() * bounds.height() * 4);
        texture = createTexture(bounds.size(), pixels.data(), bounds.width() * 4,
                                render::PixelFormat::Bgrx8888);
        return bool(texture);
    }
};

} // namespace

TEST_F(ShellSurfaceTest, TheFirstCommitWithoutABufferAsksForTheInitialConfigure)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();

    EXPECT_TRUE(recorder->configures.empty());
    shell->rootSurface()->commit();

    ASSERT_EQ(1u, recorder->configures.size());
    EXPECT_EQ(nullptr, shell->window());
    EXPECT_EQ(base::Size(0, 0), recorder->last().size);
    EXPECT_EQ(WindowStateType::Normal, recorder->last().stateType);
    EXPECT_FALSE(recorder->last().activated);
}

TEST_F(ShellSurfaceTest, NoRoleMeansNoConfigure)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);

    shell->rootSurface()->commit();

    EXPECT_TRUE(recorder->configures.empty());
    EXPECT_EQ(nullptr, shell->window());
}

TEST_F(ShellSurfaceTest, TheInitialConfigureCarriesARequestedMaximizedState)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();
    shell->maximize();

    shell->rootSurface()->commit();

    ASSERT_EQ(1u, recorder->configures.size());
    EXPECT_EQ(WindowStateType::Maximized, recorder->last().stateType);
    EXPECT_EQ(kOutput.size(), recorder->last().size);
}

TEST_F(ShellSurfaceTest, TheInitialConfigureCarriesARequestedFullscreenState)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();
    shell->setFullscreen(true);

    shell->rootSurface()->commit();

    ASSERT_EQ(1u, recorder->configures.size());
    EXPECT_EQ(WindowStateType::Fullscreen, recorder->last().stateType);
    EXPECT_EQ(kOutput.size(), recorder->last().size);
}

TEST_F(ShellSurfaceTest, ABufferAfterTheAckMapsAWindow)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);

    Window *window = shell->window();
    ASSERT_NE(nullptr, window);
    EXPECT_EQ(base::Size(300, 200), window->bounds().size());
    EXPECT_TRUE(window->isVisible());
    EXPECT_TRUE(window->isActive());
    EXPECT_TRUE(recorder->last().activated);
}

TEST_F(ShellSurfaceTest, AStateRequestedBeforeMappingIsAppliedOnMap)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();
    shell->maximize();
    shell->rootSurface()->commit();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));

    attach(shell->rootSurface(), kOutput.size());
    shell->rootSurface()->commit();

    ASSERT_NE(nullptr, shell->window());
    EXPECT_EQ(WindowStateType::Maximized, shell->window()->stateType());
    EXPECT_EQ(kOutput, shell->window()->bounds());
}

TEST_F(ShellSurfaceTest, ANewWindowOfAnApplicationWithAMaximizedWindowOpensNormal)
{
    Recorder *firstRecorder = nullptr;
    ShellSurface *first = makeShell(&firstRecorder);
    first->setToplevel();
    first->setApplicationId("app");
    first->maximize();
    first->rootSurface()->commit();
    ASSERT_TRUE(first->acknowledgeConfigure(firstRecorder->serials.back()));
    attach(first->rootSurface(), kOutput.size());
    first->rootSurface()->commit();
    ASSERT_NE(nullptr, first->window());
    ASSERT_TRUE(first->window()->state()->isMaximized());

    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();
    shell->setApplicationId("app");
    shell->rootSurface()->commit();

    ASSERT_EQ(1u, recorder->configures.size());
    EXPECT_EQ(WindowStateType::Normal, recorder->last().stateType);
    EXPECT_EQ(base::Size(0, 0), recorder->last().size);
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), base::Size(300, 200));
    shell->rootSurface()->commit();
    ASSERT_NE(nullptr, shell->window());
    EXPECT_EQ(WindowStateType::Normal, shell->window()->stateType());
    EXPECT_EQ(base::Size(300, 200), shell->window()->bounds().size());
}

TEST_F(ShellSurfaceTest, AWindowMappedMaximizedRestoresToItsRestoreSize)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();
    shell->rootSurface()->setRestoreSize(base::Size(300, 200));
    shell->maximize();
    shell->rootSurface()->commit();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), kOutput.size());
    shell->rootSurface()->commit();
    ASSERT_NE(nullptr, shell->window());
    ASSERT_TRUE(shell->window()->state()->isMaximized());

    shell->unmaximize();

    EXPECT_EQ(base::Rect(350, 300, 300, 200), shell->window()->bounds());
    EXPECT_EQ(base::Size(300, 200), recorder->last().size);
}

TEST_F(ShellSurfaceTest, AWindowMappedMaximizedWithoutARestoreSizeChoosesItsOwnOnRestore)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();
    shell->maximize();
    shell->rootSurface()->commit();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), kOutput.size());
    shell->rootSurface()->commit();

    shell->unmaximize();

    EXPECT_EQ(WindowStateType::Normal, recorder->last().stateType);
    EXPECT_EQ(base::Size(0, 0), recorder->last().size);

    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    auto chosenBuffer =
            pool->createBuffer({300, 200}, 0, 300 * 4, render::PixelFormat::Bgrx8888, nullptr);
    shell->rootSurface()->attach(chosenBuffer, {});
    shell->rootSurface()->commit();

    EXPECT_EQ(base::Rect(350, 300, 300, 200), shell->window()->bounds());

    shell->maximize();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    auto maximizedBuffer = pool->createBuffer(kOutput.size(), 0, kOutput.width() * 4,
                                              render::PixelFormat::Bgrx8888, nullptr);
    shell->rootSurface()->attach(maximizedBuffer, {});
    shell->rootSurface()->commit();
    shell->unmaximize();

    EXPECT_EQ(base::Rect(350, 300, 300, 200), shell->window()->bounds());
    EXPECT_EQ(base::Size(300, 200), recorder->last().size);
}

TEST_F(ShellSurfaceTest, TheRestoreCrossFadeLandsWhereTheChosenSizeIsPlaced)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();
    shell->maximize();
    shell->rootSurface()->commit();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), kOutput.size());
    shell->rootSurface()->commit();
    auto *animation = static_cast<scene::WindowAnimation *>(shell->window()->node());
    animation->finish();

    shell->unmaximize();
    ASSERT_TRUE(animation->isRunning());
    ASSERT_EQ(scene::WindowAnimation::Type::Bounds, animation->type());
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    auto chosenBuffer =
            pool->createBuffer({300, 200}, 0, 300 * 4, render::PixelFormat::Bgrx8888, nullptr);
    shell->rootSurface()->attach(chosenBuffer, {});
    shell->rootSurface()->commit();

    ASSERT_EQ(base::Rect(350, 300, 300, 200), shell->window()->bounds());
    EXPECT_FALSE(animation->isWaitingForBoundsContent());
    EXPECT_EQ(base::RectF(350, 300, 300, 200), animation->targetBounds());
}

TEST_F(ShellSurfaceTest, ASizeChosenOnRestorePastTheWorkAreaIsPlacedInsideIt)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();
    shell->maximize();
    shell->rootSurface()->commit();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), kOutput.size());
    shell->rootSurface()->commit();

    shell->unmaximize();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    auto chosenBuffer =
            pool->createBuffer({1060, 850}, 0, 1060 * 4, render::PixelFormat::Bgrx8888, nullptr);
    shell->rootSurface()->attach(chosenBuffer, {});
    shell->rootSurface()->commit();

    EXPECT_EQ(kOutput, shell->window()->bounds());
    EXPECT_EQ(WindowStateType::Normal, recorder->last().stateType);
    EXPECT_EQ(kOutput.size(), recorder->last().size);
}

TEST_F(ShellSurfaceTest, AWindowMappedMaximizedAndDraggedOutKeepsTheDraggedSize)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();
    shell->maximize();
    shell->rootSurface()->commit();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), kOutput.size());
    shell->rootSurface()->commit();
    compositor.updateTextures(renderer);
    Window *window = shell->window();

    ASSERT_TRUE(manager.eventHandler()->beginMove(window, base::PointF(kOutput.width() / 2, 10)));
    manager.eventHandler()->onPointerMotion(base::PointF(kOutput.width() / 2, 300));

    ASSERT_EQ(WindowStateType::Normal, window->presentedStateType());
    EXPECT_FALSE(recorder->last().size.isEmpty());

    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Success);

    ASSERT_EQ(WindowStateType::Normal, window->stateType());
    EXPECT_EQ(WindowStateType::Normal, recorder->last().stateType);
    EXPECT_EQ(window->contentBounds().size(), recorder->last().size);
}

TEST_F(ShellSurfaceTest, ARevertedDragOutOfAWindowMappedMaximizedStillLeavesItsSizeToTheClient)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();
    shell->maximize();
    shell->rootSurface()->commit();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), kOutput.size());
    shell->rootSurface()->commit();
    compositor.updateTextures(renderer);
    Window *window = shell->window();

    ASSERT_TRUE(manager.eventHandler()->beginMove(window, base::PointF(kOutput.width() / 2, 10)));
    manager.eventHandler()->onPointerMotion(base::PointF(kOutput.width() / 2, 300));
    ASSERT_EQ(WindowStateType::Normal, window->presentedStateType());
    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Revert);
    ASSERT_EQ(WindowStateType::Maximized, window->stateType());

    shell->unmaximize();

    EXPECT_EQ(WindowStateType::Normal, recorder->last().stateType);
    EXPECT_EQ(base::Size(0, 0), recorder->last().size);
}

TEST_F(ShellSurfaceTest, AClientRoundingItsSizeDownKeepsItsSharedRightEdgeFlush)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel({400, 300}, &recorder);
    Recorder *otherRecorder = nullptr;
    ShellSurface *other = makeMappedToplevel({400, 300}, &otherRecorder);
    shell->window()->setBounds(base::Rect(0, 0, 400, 300));
    other->window()->setBounds(base::Rect(400, 0, 400, 300));
    if (shell->hasPendingConfigures())
        ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));

    // A terminal committing a buffer rounded down to whole cells.
    attach(shell->rootSurface(), {392, 300});
    shell->rootSurface()->commit();

    EXPECT_EQ(base::Rect(8, 0, 392, 300), shell->window()->bounds());
    EXPECT_EQ(base::Rect(400, 0, 400, 300), other->window()->bounds());
}

TEST_F(ShellSurfaceTest, AClientRoundingItsSizeDownKeepsItsSharedBottomEdgeFlush)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel({400, 300}, &recorder);
    Recorder *otherRecorder = nullptr;
    ShellSurface *other = makeMappedToplevel({400, 300}, &otherRecorder);
    shell->window()->setBounds(base::Rect(0, 0, 400, 300));
    other->window()->setBounds(base::Rect(0, 300, 400, 300));
    if (shell->hasPendingConfigures())
        ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));

    attach(shell->rootSurface(), {400, 292});
    shell->rootSurface()->commit();

    EXPECT_EQ(base::Rect(0, 8, 400, 292), shell->window()->bounds());
    EXPECT_EQ(base::Rect(0, 300, 400, 300), other->window()->bounds());
}

TEST_F(ShellSurfaceTest, AResizingWindowStretchesItsSurfaceToTheWindowSize)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel({400, 300}, &recorder);
    Window *window = shell->window();
    compositor::Surface *surface = shell->rootSurface();
    ASSERT_EQ(base::Size(400, 300), surface->node()->geometry().size());

    // While the window is being resized interactively its surface follows
    // the window size even before the client commits a frame at it, so
    // its edges stay flush with shared-edge neighbours.
    const base::Rect bounds = window->bounds();
    ASSERT_TRUE(manager.eventHandler()->beginResize(
            window, ResizeEdge::Right, base::PointF(bounds.right() - 1, bounds.center().y())));
    window->setBounds(base::Rect(bounds.topLeft(), base::Size(500, 320)));
    EXPECT_EQ(base::Size(500, 320), surface->node()->geometry().size());

    attach(surface, {500, 320});
    surface->commit();
    EXPECT_EQ(base::Size(500, 320), surface->node()->geometry().size());

    manager.eventHandler()->onPointerButtonReleased();
    EXPECT_EQ(base::Size(500, 320), surface->node()->geometry().size());
    EXPECT_EQ(std::nullopt, surface->forcedSize());
}

TEST_F(ShellSurfaceTest, AWindowKeepingItsSizeOnRestoreIsTakenToHaveChosenIt)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();
    shell->maximize();
    shell->rootSurface()->commit();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), kOutput.size());
    shell->rootSurface()->commit();
    auto *animation = static_cast<scene::WindowAnimation *>(shell->window()->node());

    shell->unmaximize();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    auto keptBuffer = pool->createBuffer(kOutput.size(), 0, kOutput.width() * 4,
                                         render::PixelFormat::Bgrx8888, nullptr);
    shell->rootSurface()->attach(keptBuffer, {});
    shell->rootSurface()->commit();
    EXPECT_TRUE(animation->isWaitingForBoundsContent());

    EXPECT_TRUE(test::runUntil([animation] {
        return !animation->isWaitingForBoundsContent();
    }));
    EXPECT_EQ(WindowStateType::Normal, shell->window()->stateType());
    EXPECT_EQ(kOutput, shell->window()->bounds());
}

TEST_F(ShellSurfaceTest, AFrameDrawnBeforeTheRestoreConfigureIsNotTheSizeChosen)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();
    shell->maximize();
    shell->rootSurface()->commit();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), kOutput.size());
    shell->rootSurface()->commit();
    auto *animation = static_cast<scene::WindowAnimation *>(shell->window()->node());

    shell->unmaximize();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    auto staleBuffer = pool->createBuffer(kOutput.size(), 0, kOutput.width() * 4,
                                          render::PixelFormat::Bgrx8888, nullptr);
    shell->rootSurface()->attach(staleBuffer, {});
    shell->rootSurface()->commit();
    ASSERT_TRUE(animation->isWaitingForBoundsContent());

    auto chosenBuffer =
            pool->createBuffer({300, 200}, 0, 300 * 4, render::PixelFormat::Bgrx8888, nullptr);
    shell->rootSurface()->attach(chosenBuffer, {});
    shell->rootSurface()->commit();

    EXPECT_FALSE(animation->isWaitingForBoundsContent());
    EXPECT_EQ(base::Rect(350, 300, 300, 200), shell->window()->bounds());
}

TEST_F(ShellSurfaceTest, ConfiguresAreCoalescedIntoOnePerCommit)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);
    const size_t before = recorder->configures.size();

    shell->maximize();

    EXPECT_EQ(before + 1, recorder->configures.size());
}

TEST_F(ShellSurfaceTest, AcknowledgingDrainsEveryOlderConfigure)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);

    shell->maximize();
    shell->unmaximize();
    ASSERT_GE(shell->pendingConfigureCount(), 2u);

    const uint32_t newest = recorder->serials.back();
    EXPECT_TRUE(shell->acknowledgeConfigure(newest));
    EXPECT_EQ(0u, shell->pendingConfigureCount());
}

TEST_F(ShellSurfaceTest, AnAlreadySupersededAcknowledgementIsRejected)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);

    shell->maximize();
    shell->unmaximize();
    const uint32_t oldest = recorder->serials[recorder->serials.size() - 2];
    const uint32_t newest = recorder->serials.back();

    EXPECT_TRUE(shell->acknowledgeConfigure(newest));
    EXPECT_FALSE(shell->acknowledgeConfigure(oldest));
}

TEST_F(ShellSurfaceTest, AnUnknownAcknowledgementIsRejected)
{
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200));

    EXPECT_FALSE(shell->acknowledgeConfigure(0xdeadbeef));
}

TEST_F(ShellSurfaceTest, AcknowledgingTheSameSerialTwiceIsRejected)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);

    shell->maximize();
    const uint32_t serial = recorder->serials.back();

    EXPECT_TRUE(shell->acknowledgeConfigure(serial));
    EXPECT_FALSE(shell->acknowledgeConfigure(serial));
}

TEST_F(ShellSurfaceTest, TitleAndApplicationIdReachTheWindow)
{
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200));

    shell->setTitle("Editor");
    shell->setApplicationId("org.cutefish.Editor");

    EXPECT_EQ("Editor", shell->window()->title());
    EXPECT_EQ("org.cutefish.Editor", shell->window()->applicationId());
}

TEST_F(ShellSurfaceTest, TitleSetBeforeMappingSurvivesTheMap)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();
    shell->setTitle("Early");
    shell->rootSurface()->commit();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), base::Size(200, 100));
    shell->rootSurface()->commit();

    EXPECT_EQ("Early", shell->window()->title());
}

TEST_F(ShellSurfaceTest, MinimumAndMaximumSizeApplyAtTheNextCommit)
{
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200));

    shell->setMinimumSize(base::Size(120, 90));
    shell->setMaximumSize(base::Size(500, 400));
    EXPECT_EQ(base::Size(1, 1), shell->window()->minimumSize());

    shell->rootSurface()->commit();

    EXPECT_EQ(base::Size(120, 90), shell->window()->minimumSize());
    EXPECT_EQ(base::Size(500, 400), shell->window()->maximumSize());
    EXPECT_TRUE(shell->window()->isResizable());
}

TEST_F(ShellSurfaceTest, EqualMinimumAndMaximumSizeMakesTheWindowUnresizable)
{
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200));

    shell->setMinimumSize(base::Size(300, 200));
    shell->setMaximumSize(base::Size(300, 200));
    shell->rootSurface()->commit();

    EXPECT_FALSE(shell->window()->isResizable());
    shell->maximize();
    EXPECT_EQ(WindowStateType::Normal, shell->window()->stateType());
}

TEST_F(ShellSurfaceTest, MaximizeConfiguresTheWorkAreaSize)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);

    shell->maximize();

    EXPECT_EQ(WindowStateType::Maximized, recorder->last().stateType);
    EXPECT_EQ(kOutput.size(), recorder->last().size);
}

TEST_F(ShellSurfaceTest, UnmaximizeReturnsToTheRestoreBounds)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);
    const base::Rect original = shell->window()->bounds();

    shell->maximize();
    shell->unmaximize();

    EXPECT_EQ(WindowStateType::Normal, recorder->last().stateType);
    EXPECT_EQ(original, shell->window()->bounds());
}

TEST_F(ShellSurfaceTest, FullscreenRestoresIntoTheMaximizedStateItCameFrom)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);

    shell->maximize();
    shell->setFullscreen(true);

    EXPECT_EQ(WindowStateType::Fullscreen, recorder->last().stateType);
    EXPECT_EQ(WindowStateType::Maximized, recorder->last().restoreStateType);

    shell->setFullscreen(false);
    EXPECT_EQ(WindowStateType::Maximized, recorder->last().stateType);
}

TEST_F(ShellSurfaceTest, MinimizeHidesTheWindowAndDropsActivation)
{
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200));

    shell->minimize();

    EXPECT_EQ(WindowStateType::Minimized, shell->window()->stateType());
    EXPECT_FALSE(shell->window()->isVisible());
    EXPECT_FALSE(shell->window()->isActive());
}

TEST_F(ShellSurfaceTest, ActivationChangesAreConfigured)
{
    Recorder *first = nullptr;
    Recorder *second = nullptr;
    ShellSurface *a = makeMappedToplevel(base::Size(300, 200), &first);
    ShellSurface *b = makeMappedToplevel(base::Size(300, 200), &second);
    ASSERT_TRUE(b->window()->isActive());

    const size_t before = first->configures.size();
    manager.activation()->activate(a->window());

    EXPECT_TRUE(first->configures.size() > before);
    EXPECT_TRUE(first->last().activated);
    EXPECT_FALSE(second->last().activated);
}

TEST_F(ShellSurfaceTest, TheResizingStateIsConfiguredForTheDurationOfADrag)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);
    shell->window()->setBounds(base::Rect(100, 100, 300, 200));

    ASSERT_TRUE(manager.eventHandler()->beginResize(shell->window(), ResizeEdge::Right,
                                                    base::PointF(400, 200)));
    EXPECT_TRUE(recorder->last().resizing);

    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Success);
    EXPECT_FALSE(recorder->last().resizing);
}

TEST_F(ShellSurfaceTest, WindowGeometryDecidesTheWindowSize)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();
    shell->rootSurface()->commit();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));

    shell->setGeometry(base::Rect(10, 10, 300, 200));
    attach(shell->rootSurface(), base::Size(320, 220));
    shell->rootSurface()->commit();

    ASSERT_NE(nullptr, shell->window());
    EXPECT_EQ(base::Size(300, 200), shell->window()->bounds().size());
    EXPECT_EQ(base::Point(-10, -10), shell->window()->surfaceOrigin());
    EXPECT_EQ(shell->window()->bounds().topLeft() + base::Point(-10, -10), surfacePosition(shell));
}

TEST_F(ShellSurfaceTest, ClearingTheGeometryFallsBackToTheContentBounds)
{
    ShellSurface *shell = makeMappedToplevel(base::Size(320, 220));
    shell->setGeometry(base::Rect(10, 10, 300, 200));
    shell->rootSurface()->commit();
    ASSERT_EQ(base::Size(300, 200), shell->visibleBounds().size());

    shell->setGeometry(base::Rect());
    shell->rootSurface()->commit();

    EXPECT_EQ(base::Rect(0, 0, 320, 220), shell->visibleBounds());
}

TEST_F(ShellSurfaceTest, AClientResizeMovesTheWindowSizeWithIt)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    const base::Point origin = shell->window()->bounds().topLeft();

    attach(shell->rootSurface(), base::Size(400, 260));
    shell->rootSurface()->commit();

    EXPECT_EQ(base::Rect(origin, base::Size(400, 260)), shell->window()->bounds());
}

TEST_F(ShellSurfaceTest, AClientGrowingPastTheWorkAreaIsToldTheSizeItKeeps)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    const base::Rect workArea = manager.workAreaFor(shell->window());
    shell->window()->setBounds(base::Rect(100, workArea.top(), 300, 200));
    const size_t configures = recorder->configures.size();

    attach(shell->rootSurface(), base::Size(300, workArea.height() + 100));
    shell->rootSurface()->commit();

    EXPECT_EQ(base::Rect(100, workArea.top(), 300, workArea.height()), shell->window()->bounds());
    ASSERT_GT(recorder->configures.size(), configures);
    EXPECT_EQ(base::Size(300, workArea.height()), recorder->last().size);

    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), base::Size(300, workArea.height() + 50));
    shell->rootSurface()->commit();
    EXPECT_EQ(workArea.height(), shell->window()->bounds().height());
    EXPECT_EQ(base::Size(300, workArea.height()), recorder->last().size);
}

TEST_F(ShellSurfaceTest, AFixedSizeClientGrowingPastTheWorkAreaIsLimitedToo)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    const base::Rect workArea = manager.workAreaFor(shell->window());
    shell->window()->setBounds(base::Rect(100, workArea.top() + 40, 300, 200));

    const base::Size grown(300, workArea.height() + 100);
    shell->setMinimumSize(grown);
    shell->setMaximumSize(grown);
    shell->rootSurface()->commit();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), grown);
    shell->rootSurface()->commit();

    EXPECT_EQ(base::Rect(100, workArea.top() + 40, 300, workArea.height()), shell->window()->bounds());
    EXPECT_EQ(base::Size(300, workArea.height()), recorder->last().size);
}

TEST_F(ShellSurfaceTest, ACentreAnchoredClientResizeKeepsTheWindowCentre)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    shell->rootSurface()->setResizeAnchor(compositor::ResizeAnchor::Center);
    shell->window()->setBounds(base::Rect(300, 200, 300, 200));

    attach(shell->rootSurface(), base::Size(401, 261));
    shell->rootSurface()->commit();
    EXPECT_EQ(base::Rect(250, 170, 401, 261), shell->window()->bounds());
    EXPECT_EQ(base::Point(250, 170), surfacePosition(shell));

    attach(shell->rootSurface(), base::Size(300, 200));
    shell->rootSurface()->commit();
    EXPECT_EQ(base::Rect(300, 200, 300, 200), shell->window()->bounds());
}

TEST_F(ShellSurfaceTest, ACentreAnchoredClientResizeStaysInsideTheWorkArea)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    shell->rootSurface()->setResizeAnchor(compositor::ResizeAnchor::Center);
    shell->window()->setBounds(base::Rect(650, 20, 300, 200));

    attach(shell->rootSurface(), base::Size(500, 300));
    shell->rootSurface()->commit();

    const base::Rect workArea = manager.workAreaFor(shell->window());
    EXPECT_EQ(base::Rect(workArea.right() - 500, workArea.top(), 500, 300),
              shell->window()->bounds());
}

TEST_F(ShellSurfaceTest, AResizeFromTheLeftKeepsTheContentsInPlaceUntilTheClientCatchesUp)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);
    Window *window = shell->window();
    window->setBounds(base::Rect(400, 100, 300, 200));
    ASSERT_EQ(base::Point(400, 100), surfacePosition(shell));

    ASSERT_TRUE(manager.eventHandler()->beginResize(window, ResizeEdge::Left, base::PointF(400, 200)));
    manager.eventHandler()->onPointerMotion(base::PointF(350, 200));
    EXPECT_EQ(base::Rect(350, 100, 350, 200), window->bounds());
    EXPECT_EQ(base::Point(400, 100), surfacePosition(shell));

    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), base::Size(350, 200));
    shell->rootSurface()->commit();

    EXPECT_EQ(base::Point(350, 100), surfacePosition(shell));
}

TEST_F(ShellSurfaceTest, ResizeAnchorsCommittedPixelsWhenGeometryRunsAhead)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);
    Window *window = shell->window();
    window->setBounds(base::Rect(400, 100, 300, 200));
    shell->setGeometry({0, 0, 300, 200});
    shell->rootSurface()->commit();
    ASSERT_TRUE(manager.eventHandler()->beginResize(window, ResizeEdge::TopLeft, {400, 100}));

    for (const base::Size target : {base::Size(350, 250), base::Size(280, 180)}) {
        manager.compositor()->frameStarted(0);
        manager.eventHandler()->onPointerMotion(
                base::PointF(700 - target.width(), 300 - target.height()));
        ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
        shell->setGeometry(base::Rect(base::Point(), target));
        attach(shell->rootSurface(), {300, 200});
        shell->rootSurface()->commit();
        EXPECT_EQ(surfacePosition(shell) + base::Point(300, 200), base::Point(700, 300));

        attach(shell->rootSurface(), target);
        shell->rootSurface()->commit();
        EXPECT_EQ(surfacePosition(shell) + base::Point(target.width(), target.height()),
                  base::Point(700, 300));
    }
}

TEST_F(ShellSurfaceTest, AResizeFromTheRightLeavesTheOriginAlone)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);
    Window *window = shell->window();
    window->setBounds(base::Rect(400, 100, 300, 200));

    ASSERT_TRUE(manager.eventHandler()->beginResize(window, ResizeEdge::Right, base::PointF(700, 200)));
    manager.eventHandler()->onPointerMotion(base::PointF(750, 200));

    EXPECT_EQ(base::Rect(400, 100, 350, 200), window->bounds());
    EXPECT_EQ(base::Point(400, 100), surfacePosition(shell));
}

TEST_F(ShellSurfaceTest, SetParentMapsOntoTheTransientRelationship)
{
    ShellSurface *parent = makeMappedToplevel(base::Size(400, 300));
    ShellSurface *child = makeMappedToplevel(base::Size(200, 150));

    EXPECT_TRUE(child->setTransientParent(parent));

    EXPECT_EQ(parent->window(), child->window()->transientParent());
    ASSERT_EQ(1u, parent->window()->transientChildren().size());
    EXPECT_EQ(child->window(), parent->window()->transientChildren().front());
}

TEST_F(ShellSurfaceTest, SetParentBeforeMappingIsAppliedOnMap)
{
    ShellSurface *parent = makeMappedToplevel(base::Size(400, 300));

    Recorder *recorder = nullptr;
    ShellSurface *child = makeShell(&recorder);
    child->setToplevel();
    EXPECT_TRUE(child->setTransientParent(parent));
    child->rootSurface()->commit();
    ASSERT_TRUE(child->acknowledgeConfigure(recorder->serials.back()));
    attach(child->rootSurface(), base::Size(200, 150));
    child->rootSurface()->commit();

    EXPECT_EQ(parent->window(), child->window()->transientParent());
}

TEST_F(ShellSurfaceTest, SetParentRefusesACycle)
{
    ShellSurface *a = makeMappedToplevel(base::Size(400, 300));
    ShellSurface *b = makeMappedToplevel(base::Size(200, 150));
    ASSERT_TRUE(b->setTransientParent(a));

    EXPECT_FALSE(a->setTransientParent(a));
    EXPECT_FALSE(a->setTransientParent(b));
}

TEST_F(ShellSurfaceTest, CommittingANullBufferUnmapsTheWindow)
{
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200));
    ASSERT_EQ(1u, manager.windows().size());

    shell->rootSurface()->attach(nullptr, {});
    shell->rootSurface()->commit();

    EXPECT_EQ(nullptr, shell->window());
    EXPECT_TRUE(manager.windows().empty());
}

TEST_F(ShellSurfaceTest, ARemapStartsTheConfigureSequenceOver)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200), &recorder);
    shell->rootSurface()->attach(nullptr, {});
    shell->rootSurface()->commit();
    const size_t afterUnmap = recorder->configures.size();

    shell->rootSurface()->commit();
    ASSERT_EQ(afterUnmap + 1, recorder->configures.size());
    EXPECT_FALSE(recorder->last().activated);
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));

    attach(shell->rootSurface(), base::Size(300, 200));
    shell->rootSurface()->commit();

    ASSERT_NE(nullptr, shell->window());
    EXPECT_EQ(1u, manager.windows().size());
}

TEST_F(ShellSurfaceTest, DestroyingTheSurfaceDestroysTheWindow)
{
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200));
    compositor::Surface *surface = shell->rootSurface();
    ASSERT_EQ(1u, manager.windows().size());

    takeSurface(surface).reset();

    EXPECT_EQ(nullptr, shell->rootSurface());
    EXPECT_EQ(nullptr, shell->window());
    EXPECT_TRUE(manager.windows().empty());
}

TEST_F(ShellSurfaceTest, DestroyingTheShellSurfaceDestroysTheWindow)
{
    makeMappedToplevel(base::Size(300, 200));
    ASSERT_EQ(1u, manager.windows().size());

    takeShell(shells.back().get()).reset();

    EXPECT_TRUE(manager.windows().empty());
}

TEST_F(ShellSurfaceTest, AClosedWindowLeavesTheSceneWhenItsCloseAnimationEnds)
{
    SnapshotRenderer snapshots;
    for (int i = 0; i < 3; ++i) {
        ShellSurface *shell = makeMappedToplevel(base::Size(300, 200));
        scene.render(snapshots);
        compositor::Surface *surface = shell->rootSurface();
        takeShell(shell).reset();
        takeSurface(surface).reset();
        ASSERT_TRUE(manager.windows().empty());
    }

    scene.render(snapshots);
    EXPECT_EQ(3u, surfaceContainer->children().size());

    std::this_thread::sleep_for(std::chrono::milliseconds(
            scene::WindowAnimation::duration(scene::WindowAnimation::Type::Close, {}, {}) + 50));
    scene.render(snapshots);
    EXPECT_TRUE(surfaceContainer->children().empty());
}

TEST_F(ShellSurfaceTest, AWindowClosedBeforeItWasDrawnLeavesTheSceneWithTheNextFrame)
{
    scene.render(renderer);
    for (int i = 0; i < 3; ++i) {
        ShellSurface *shell = makeMappedToplevel(base::Size(300, 200));
        compositor::Surface *surface = shell->rootSurface();
        takeShell(shell).reset();
        takeSurface(surface).reset();
    }
    EXPECT_EQ(3u, surfaceContainer->children().size());

    ASSERT_TRUE(scene.hasDamage(renderer.outputContext()));
    scene.render(renderer);
    EXPECT_TRUE(surfaceContainer->children().empty());
}

TEST_F(ShellSurfaceTest, ANewToplevelCanBeCreatedWhileAnotherIsBeingDestroyed)
{
    ShellSurface *victim = makeMappedToplevel(base::Size(300, 200));
    ShellSurface *survivor = makeMappedToplevel(base::Size(200, 100));

    bool created = false;
    base::Subscription connection = manager.windowRemoved.connect([&](Window *) {
        if (created)
            return;
        created = true;
        makeMappedToplevel(base::Size(150, 150));
    });

    takeShell(victim).reset();
    connection.reset();

    EXPECT_TRUE(created);
    EXPECT_EQ(2u, manager.windows().size());
    EXPECT_NE(nullptr, survivor->window());
}

TEST_F(ShellSurfaceTest, TheShellSurfaceMayBeDestroyedFromInsideAConfigureCallback)
{
    ShellSurface *shell = makeMappedToplevel(base::Size(300, 200));

    std::unique_ptr<ShellSurface> owned;
    shell->setConfigureCallback([&](const ShellSurface::ConfigureState &) -> uint32_t {
        owned = takeShell(shell);
        owned.reset();
        return 0;
    });

    shell->maximize();

    EXPECT_TRUE(manager.windows().empty());
}

TEST_F(ShellSurfaceTest, TheShellSurfaceMayBeDestroyedFromInsideAnActivationConfigure)
{
    ShellSurface *first = makeMappedToplevel(base::Size(300, 200));
    makeMappedToplevel(base::Size(200, 150));

    std::unique_ptr<ShellSurface> owned;
    first->setConfigureCallback([&](const ShellSurface::ConfigureState &) -> uint32_t {
        owned = takeShell(first);
        owned.reset();
        return 0;
    });

    manager.activation()->activate(first->window());

    EXPECT_EQ(1u, manager.windows().size());
}
