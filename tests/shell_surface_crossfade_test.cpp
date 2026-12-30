// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/shell_surface_unittest.cc
//           chromium/src/components/exo/xdg_shell_surface_unittest.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "shell_surface_test_fixture.h"

TEST_F(ShellSurfaceTest, BoundsAnimationWaitsForCommitAfterLatestConfigureAcknowledgement)
{
    class SnapshotRenderer : public testsupport::FakeRenderer
    {
    public:
        int captures = 0;

        bool renderToTexture(std::unique_ptr<render::Texture> &texture, const base::Rect &bounds,
                             const std::function<void()> &) override
        {
            ++captures;
            std::vector<uint8_t> pixels(bounds.width() * bounds.height() * 4);
            texture = createTexture(bounds.size(), pixels.data(), bounds.width() * 4,
                                    render::PixelFormat::Bgrx8888);
            return bool(texture);
        }
    } snapshots;

    Recorder *recorder = nullptr;
    auto *shell = makeMappedToplevel({400, 300}, &recorder);
    auto *animation = dynamic_cast<scene::WindowAnimation *>(shell->window()->node());
    ASSERT_NE(animation, nullptr);
    animation->finish();
    animation->render(snapshots);
    shell->maximize();
    EXPECT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), kOutput.size());
    shell->rootSurface()->commit();
    animation->finish();
    animation->render(snapshots);
    const auto original = snapshots.calls.back();
    const int captures = snapshots.captures;

    shell->unmaximize();
    const auto firstSerial = recorder->serials.back();
    manager.activation()->deactivate(shell->window());
    ASSERT_NE(firstSerial, recorder->serials.back());
    EXPECT_TRUE(shell->acknowledgeConfigure(firstSerial));
    shell->rootSurface()->commit();
    animation->render(snapshots);
    EXPECT_EQ(snapshots.captures, captures);
    EXPECT_EQ(snapshots.calls.back().rect, original.rect);

    EXPECT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    animation->render(snapshots);
    EXPECT_EQ(snapshots.captures, captures);
    const base::Rect restoredBounds = shell->window()->bounds();
    shell->rootSurface()->commit();
    animation->render(snapshots);
    EXPECT_EQ(snapshots.captures, captures);
    EXPECT_EQ(shell->window()->bounds(), restoredBounds);
    EXPECT_EQ(snapshots.calls.back().rect, original.rect);
    auto resizedBuffer =
            pool->createBuffer({400, 300}, 0, 400 * 4, render::PixelFormat::Bgrx8888, nullptr);
    shell->rootSurface()->attach(resizedBuffer, {});
    shell->rootSurface()->commit();
    animation->render(snapshots);
    EXPECT_EQ(snapshots.captures, captures + 1);
    EXPECT_EQ(snapshots.calls.back().texture, original.texture);
    EXPECT_TRUE(original.rect.contains(snapshots.calls.back().rect));
}

TEST_F(ShellSurfaceTest, DraggingOutOfMaximizedHoldsTheCrossFadeUntilTheClientRedraws)
{
    Recorder *recorder = nullptr;
    auto *shell = makeMappedToplevel({400, 300}, &recorder);
    auto *animation = dynamic_cast<scene::WindowAnimation *>(shell->window()->node());
    ASSERT_NE(animation, nullptr);

    shell->maximize();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    auto maximizedBuffer = pool->createBuffer(kOutput.size(), 0, kOutput.width() * 4,
                                              render::PixelFormat::Bgrx8888, nullptr);
    shell->setGeometry({base::Point(), kOutput.size()});
    shell->rootSurface()->attach(maximizedBuffer, {});
    shell->rootSurface()->commit();
    ASSERT_FALSE(animation->isWaitingForBoundsContent());

    Window *window = shell->window();
    ASSERT_TRUE(manager.eventHandler()->beginMove(window, base::PointF(kOutput.width() / 2, 10)));
    manager.eventHandler()->onPointerMotion(base::PointF(kOutput.width() / 2, 300));
    ASSERT_LT(window->bounds().width(), kOutput.width());
    EXPECT_TRUE(animation->isWaitingForBoundsContent());

    shell->rootSurface()->attach(maximizedBuffer, {});
    shell->rootSurface()->commit();
    manager.eventHandler()->onPointerMotion(base::PointF(kOutput.width() / 2 + 40, 320));
    EXPECT_TRUE(animation->isWaitingForBoundsContent());

    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    shell->rootSurface()->commit();
    test::runFor(std::chrono::milliseconds(150));
    EXPECT_TRUE(animation->isWaitingForBoundsContent());
    EXPECT_LT(window->bounds().width(), kOutput.width());

    shell->setGeometry({0, 0, 400, 300});
    auto restoredBuffer =
            pool->createBuffer({400, 300}, 0, 400 * 4, render::PixelFormat::Bgrx8888, nullptr);
    shell->rootSurface()->attach(restoredBuffer, {});
    shell->rootSurface()->commit();
    EXPECT_FALSE(animation->isWaitingForBoundsContent());

    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Success);
    EXPECT_EQ(WindowStateType::Normal, window->stateType());
    EXPECT_FALSE(animation->isWaitingForBoundsContent());
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    shell->rootSurface()->commit();
    EXPECT_FALSE(animation->isWaitingForBoundsContent());
}

TEST_F(ShellSurfaceTest, RestoredBufferDoesNotWaitForLaterActivationConfigure)
{
    Recorder *recorder = nullptr;
    auto *shell = makeMappedToplevel({400, 300}, &recorder);
    auto *window = shell->window();
    auto *animation = static_cast<scene::WindowAnimation *>(window->node());
    shell->maximize();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    auto maximizedBuffer = pool->createBuffer(kOutput.size(), 0, kOutput.width() * 4,
                                              render::PixelFormat::Bgrx8888, nullptr);
    shell->rootSurface()->attach(maximizedBuffer, {});
    shell->rootSurface()->commit();
    ASSERT_TRUE(manager.eventHandler()->beginMove(window, base::PointF(kOutput.width() / 2, 10)));
    manager.eventHandler()->onPointerMotion(base::PointF(kOutput.width() / 2, 300));
    const auto restoreSerial = recorder->serials.back();
    ASSERT_EQ(recorder->configures.back().stateType, WindowStateType::Normal);
    ASSERT_EQ(recorder->configures.back().size, base::Size(400, 300));
    manager.activation()->deactivate(window);
    ASSERT_NE(restoreSerial, recorder->serials.back());
    ASSERT_TRUE(shell->acknowledgeConfigure(restoreSerial));
    auto restoredBuffer =
            pool->createBuffer({400, 300}, 0, 400 * 4, render::PixelFormat::Bgrx8888, nullptr);
    shell->rootSurface()->attach(restoredBuffer, {});
    shell->rootSurface()->commit();
    ASSERT_EQ(shell->rootSurface()->contentSize(), base::Size(400, 300));
    ASSERT_TRUE(shell->hasPendingConfigures());
    EXPECT_FALSE(animation->isWaitingForBoundsContent());
    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Success);
    EXPECT_FALSE(animation->isWaitingForBoundsContent());
}

TEST_F(ShellSurfaceTest, ACrossFadeWaitsForAMovedDesynchronizedSubsurfaceToRedraw)
{
    Recorder *recorder = nullptr;
    auto *shell = makeMappedToplevel({400, 300}, &recorder);
    auto *animation = static_cast<scene::WindowAnimation *>(shell->window()->node());
    compositor::Surface *content = makeSurface();
    std::unique_ptr<compositor::SubSurface> sub =
            compositor::SubSurface::create(content, shell->rootSurface());
    sub->setPosition({20, 20});
    sub->setCommitBehavior(false);
    auto contentBuffer =
            pool->createBuffer({360, 260}, 0, 360 * 4, render::PixelFormat::Bgrx8888, nullptr);
    content->attach(contentBuffer, {});
    content->commit();
    shell->rootSurface()->commit();

    shell->maximize();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    sub->setPosition({0, 0});
    auto maximizedBuffer = pool->createBuffer(kOutput.size(), 0, kOutput.width() * 4,
                                              render::PixelFormat::Bgrx8888, nullptr);
    shell->rootSurface()->attach(maximizedBuffer, {});
    shell->rootSurface()->commit();
    EXPECT_TRUE(content->isMovedAheadOfContent());
    EXPECT_TRUE(animation->isWaitingForBoundsContent());

    content->commit();
    EXPECT_TRUE(animation->isWaitingForBoundsContent());

    auto maximizedContent = pool->createBuffer(kOutput.size(), 0, kOutput.width() * 4,
                                               render::PixelFormat::Bgrx8888, nullptr);
    content->attach(maximizedContent, {});
    content->commit();
    EXPECT_FALSE(content->isMovedAheadOfContent());
    EXPECT_FALSE(animation->isWaitingForBoundsContent());
}

TEST_F(ShellSurfaceTest, ACrossFadeDoesNotWaitForAMovedSubsurfaceWithoutContent)
{
    Recorder *recorder = nullptr;
    auto *shell = makeMappedToplevel({400, 300}, &recorder);
    auto *animation = static_cast<scene::WindowAnimation *>(shell->window()->node());
    compositor::Surface *empty = makeSurface();
    std::unique_ptr<compositor::SubSurface> sub =
            compositor::SubSurface::create(empty, shell->rootSurface());
    sub->setPosition({-200, -200});
    sub->setCommitBehavior(false);
    shell->rootSurface()->commit();

    shell->maximize();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    sub->setPosition({-198, -198});
    auto maximizedBuffer = pool->createBuffer(kOutput.size(), 0, kOutput.width() * 4,
                                              render::PixelFormat::Bgrx8888, nullptr);
    shell->rootSurface()->attach(maximizedBuffer, {});
    shell->rootSurface()->commit();

    EXPECT_FALSE(animation->isWaitingForBoundsContent());
}

TEST_F(ShellSurfaceTest, ACrossFadeStopsWaitingForASubsurfaceThatNeverRedraws)
{
    Recorder *recorder = nullptr;
    auto *shell = makeMappedToplevel({400, 300}, &recorder);
    auto *animation = static_cast<scene::WindowAnimation *>(shell->window()->node());
    compositor::Surface *content = makeSurface();
    std::unique_ptr<compositor::SubSurface> sub =
            compositor::SubSurface::create(content, shell->rootSurface());
    sub->setPosition({20, 20});
    sub->setCommitBehavior(false);
    auto contentBuffer =
            pool->createBuffer({360, 260}, 0, 360 * 4, render::PixelFormat::Bgrx8888, nullptr);
    content->attach(contentBuffer, {});
    content->commit();
    shell->rootSurface()->commit();

    shell->maximize();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    sub->setPosition({0, 0});
    auto maximizedBuffer = pool->createBuffer(kOutput.size(), 0, kOutput.width() * 4,
                                              render::PixelFormat::Bgrx8888, nullptr);
    shell->rootSurface()->attach(maximizedBuffer, {});
    shell->rootSurface()->commit();
    ASSERT_TRUE(animation->isWaitingForBoundsContent());

    EXPECT_TRUE(test::runUntil([animation] {
        return !animation->isWaitingForBoundsContent();
    }));
}

TEST_F(ShellSurfaceTest, SnappingWithoutAnotherClientFrameReleasesTheSnapshot)
{
    Recorder *recorder = nullptr;
    auto *shell = makeMappedToplevel({400, 300}, &recorder);
    auto *animation = static_cast<scene::WindowAnimation *>(shell->window()->node());
    shell->maximize();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), kOutput.size());
    shell->rootSurface()->commit();

    auto *handler = manager.eventHandler();
    ASSERT_TRUE(handler->beginMove(shell->window(), base::PointF(kOutput.width() / 2, 10)));
    handler->onPointerMotion(base::PointF(20, 300));
    handler->onPointerButtonReleased();
    ASSERT_EQ(WindowStateType::PrimarySnapped, shell->window()->stateType());
    ASSERT_TRUE(animation->isWaitingForBoundsContent());
    EXPECT_TRUE(test::runUntil([animation] {
        return !animation->isWaitingForBoundsContent();
    }));
}

TEST_F(ShellSurfaceTest, LeftSnapPositionsContentBeforeALateClientCommit)
{
    manager.setWorkArea({64, 28, 936, 772});
    Recorder *recorder = nullptr;
    auto *shell = makeMappedToplevel({520, 480}, &recorder);
    auto *window = shell->window();
    auto *animation = static_cast<scene::WindowAnimation *>(window->node());
    auto *handler = manager.eventHandler();
    const base::Point start = window->bounds().topLeft() + base::Point(380, 10);
    ASSERT_TRUE(handler->beginMove(window, base::PointF(start)));
    handler->onPointerMotion(base::PointF(0, 200));
    ASSERT_LT(window->bounds().x(), 0);
    ASSERT_TRUE(handler->onPointerButtonReleased());
    ASSERT_EQ(WindowStateType::PrimarySnapped, window->stateType());
    ASSERT_EQ(base::Rect(64, 28, 468, 772), window->bounds());
    ASSERT_TRUE(test::runUntil([animation] {
        return !animation->isWaitingForBoundsContent();
    }));
    EXPECT_EQ(base::Point(), window->surfaceOrigin());

    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), {468, 772});
    shell->rootSurface()->commit();
    EXPECT_EQ(base::Point(), window->surfaceOrigin());
}

TEST_F(ShellSurfaceTest, DragReleaseBeforeCsdRedrawKeepsWaitingUntilRestoredBuffer)
{
    Recorder *recorder = nullptr;
    auto *shell = makeMappedToplevel({400, 300}, &recorder);
    auto *window = shell->window();
    auto *animation = static_cast<scene::WindowAnimation *>(window->node());
    shell->maximize();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    auto maximizedBuffer = pool->createBuffer(kOutput.size(), 0, kOutput.width() * 4,
                                              render::PixelFormat::Bgrx8888, nullptr);
    shell->setGeometry(base::Rect(base::Point(), kOutput.size()));
    shell->rootSurface()->attach(maximizedBuffer, {});
    shell->rootSurface()->commit();
    ASSERT_TRUE(manager.eventHandler()->beginMove(window, base::PointF(kOutput.width() / 2, 10)));
    manager.eventHandler()->onPointerMotion(base::PointF(kOutput.width() / 2, 300));
    const auto restoreSerial = recorder->serials.back();
    manager.eventHandler()->completeDrag(ToplevelEventHandler::DragResult::Success);
    ASSERT_TRUE(shell->acknowledgeConfigure(restoreSerial));
    shell->rootSurface()->commit();
    EXPECT_TRUE(animation->isWaitingForBoundsContent());
    shell->rootSurface()->attach(maximizedBuffer, {});
    shell->rootSurface()->commit();
    EXPECT_TRUE(animation->isWaitingForBoundsContent());

    auto restoredBuffer =
            pool->createBuffer({424, 324}, 0, 424 * 4, render::PixelFormat::Bgrx8888, nullptr);
    shell->setGeometry({12, 12, 400, 300});
    shell->rootSurface()->attach(restoredBuffer, {});
    shell->rootSurface()->commit();
    EXPECT_FALSE(animation->isWaitingForBoundsContent());
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    shell->rootSurface()->commit();
    EXPECT_FALSE(animation->isWaitingForBoundsContent());
}

TEST_F(ShellSurfaceTest, ReversingRestoreCanReuseTheStillMaximizedBuffer)
{
    Recorder *recorder = nullptr;
    auto *shell = makeMappedToplevel({400, 300}, &recorder);
    auto *animation = dynamic_cast<scene::WindowAnimation *>(shell->window()->node());
    ASSERT_NE(animation, nullptr);
    shell->maximize();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    auto buffer = pool->createBuffer(kOutput.size(), 0, kOutput.width() * 4,
                                     render::PixelFormat::Bgrx8888, nullptr);
    shell->setGeometry({base::Point(), kOutput.size()});
    shell->rootSurface()->attach(buffer, {});
    shell->rootSurface()->commit();
    EXPECT_FALSE(animation->isWaitingForBoundsContent());

    shell->unmaximize();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    shell->setGeometry({0, 0, 400, 300});
    shell->rootSurface()->attach(buffer, {});
    shell->rootSurface()->commit();
    EXPECT_TRUE(animation->isWaitingForBoundsContent());

    shell->maximize();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    shell->setGeometry({base::Point(), kOutput.size()});
    shell->rootSurface()->attach(buffer, {});
    shell->rootSurface()->commit();
    EXPECT_FALSE(animation->isWaitingForBoundsContent());
}

TEST_F(ShellSurfaceTest, AViewportResizeWithoutANewBufferEndsTheCrossFade)
{
    Recorder *recorder = nullptr;
    ShellSurface *shell = makeShell(&recorder);
    shell->setToplevel();
    shell->rootSurface()->commit();
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), {1, 1});
    shell->rootSurface()->setViewport(base::Size(400, 300));
    shell->rootSurface()->commit();
    auto *animation = static_cast<scene::WindowAnimation *>(shell->window()->node());
    animation->finish();

    shell->maximize();
    ASSERT_TRUE(animation->isRunning());
    ASSERT_EQ(scene::WindowAnimation::Type::Bounds, animation->type());
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    shell->rootSurface()->commit();
    EXPECT_TRUE(animation->isWaitingForBoundsContent());

    shell->rootSurface()->setViewport(kOutput.size());
    shell->rootSurface()->commit();

    EXPECT_FALSE(animation->isWaitingForBoundsContent());
}

TEST_F(ShellSurfaceTest, ACrossFadeStopsWaitingForContentThatNeverArrives)
{
    Recorder *recorder = nullptr;
    auto *shell = makeMappedToplevel({400, 300}, &recorder);
    auto *animation = static_cast<scene::WindowAnimation *>(shell->window()->node());

    shell->maximize();
    ASSERT_TRUE(animation->isWaitingForBoundsContent());
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    // Acknowledged, but no buffer at the new size ever follows: the wait
    // must still end, not hold the cross-fade (and its repaints) forever.
    shell->rootSurface()->commit();
    EXPECT_TRUE(animation->isWaitingForBoundsContent());

    EXPECT_TRUE(test::runUntil([animation] {
        return !animation->isWaitingForBoundsContent();
    }));
}

TEST_F(ShellSurfaceTest, SnappingBetweenHalvesDoesNotWaitForANewBufferAtTheSameSize)
{
    Recorder *recorder = nullptr;
    auto *shell = makeMappedToplevel({400, 300}, &recorder);
    auto *window = shell->window();
    auto *animation = static_cast<scene::WindowAnimation *>(window->node());

    window->snapPrimary();
    ASSERT_EQ(WindowStateType::PrimarySnapped, window->stateType());
    ASSERT_EQ(base::Rect(0, 0, 500, 800), window->bounds());
    ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
    attach(shell->rootSurface(), {500, 800});
    shell->rootSurface()->commit();
    ASSERT_FALSE(animation->isWaitingForBoundsContent());

    // Both halves are the same size, so a client that only acknowledges the
    // configure and commits without attaching a new buffer has nothing to
    // wait for: the current buffer already has the target size.
    for (int round = 0; round < 3; ++round) {
        window->snapSecondary();
        ASSERT_EQ(WindowStateType::SecondarySnapped, window->stateType());
        ASSERT_EQ(base::Rect(500, 0, 500, 800), window->bounds());
        EXPECT_FALSE(animation->isWaitingForBoundsContent());
        EXPECT_EQ(base::RectF(500, 0, 500, 800), animation->targetBounds());
        ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
        shell->rootSurface()->commit();
        EXPECT_FALSE(animation->isWaitingForBoundsContent());

        window->snapPrimary();
        ASSERT_EQ(WindowStateType::PrimarySnapped, window->stateType());
        ASSERT_EQ(base::Rect(0, 0, 500, 800), window->bounds());
        EXPECT_FALSE(animation->isWaitingForBoundsContent());
        EXPECT_EQ(base::RectF(0, 0, 500, 800), animation->targetBounds());
        ASSERT_TRUE(shell->acknowledgeConfigure(recorder->serials.back()));
        shell->rootSurface()->commit();
        EXPECT_FALSE(animation->isWaitingForBoundsContent());
    }
}
