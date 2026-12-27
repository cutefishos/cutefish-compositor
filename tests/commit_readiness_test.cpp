// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <sys/timerfd.h>
#include <unistd.h>

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "compositor/buffer.h"
#include "compositor/compositor.h"
#include "compositor/sub_surface.h"
#include "compositor/surface.h"
#include "compositor/surface_observer.h"
#include "fake_fence.h"
#include "fake_renderer.h"
#include "shm_test_util.h"
#include "loop_test_util.h"
#include "render/drm_syncobj.h"
#include "scene/scene.h"
#include "scene/surface_node.h"

using namespace cutefish;
using namespace cutefish::compositor;
using cutefish::testsupport::FakeFence;

namespace {

class FencedBuffer final : public Buffer
{
public:
    explicit FencedBuffer(bool renderable = false) : m_renderable(renderable) { }
    cutefish::base::Size size() const override { return {64, 64}; }
    render::PixelFormat format() const override { return render::PixelFormat::Bgrx8888; }
    const uint8_t *pixels() const override
    {
        static const std::array<uint8_t, 64 * 64 * 4> pixels {};
        return m_renderable ? pixels.data() : nullptr;
    }
    int stride() const override { return 256; }
    bool supportsExplicitSync() const override { return true; }

    std::vector<render::SyncFence> implicitFences() const override
    {
        ++implicitFenceQueries;
        return std::move(fences);
    }

    mutable std::vector<render::SyncFence> fences;
    mutable int implicitFenceQueries = 0;

private:
    bool m_renderable;
};

class RecordingRelease final : public BufferRelease
{
public:
    void signal(render::SyncFence) override { ++signalCount; }

    int signalCount = 0;
};

class RoleObserver final : public SurfaceObserver
{
public:
    explicit RoleObserver(Surface *surface)
        : m_surface(surface)
    {
        m_surface->addSurfaceObserver(this);
    }

    ~RoleObserver() override
    {
        if (m_surface)
            m_surface->removeSurfaceObserver(this);
    }

    void onSurfaceDestroying(Surface *surface) override
    {
        surface->removeSurfaceObserver(this);
        m_surface = nullptr;
    }

    std::function<void()> onSurfaceCommitRequested(Surface *) override
    {
        return [this, value = pending] {
            installed = value;
        };
    }

    void onSurfaceCommit(Surface *) override { applied.push_back(installed); }

    int pending = 0;
    int installed = -1;
    std::vector<int> applied;

private:
    Surface *m_surface;
};

class CommitActionObserver final : public SurfaceObserver
{
public:
    CommitActionObserver(Surface *surface, std::function<void()> action)
        : m_surface(surface), m_action(std::move(action))
    {
        surface->addSurfaceObserver(this);
    }

    ~CommitActionObserver() override
    {
        if (m_surface)
            m_surface->removeSurfaceObserver(this);
    }

    void onSurfaceDestroying(Surface *surface) override
    {
        surface->removeSurfaceObserver(this);
        m_surface = nullptr;
    }

    void onSurfaceCommit(Surface *) override { m_action(); }

private:
    Surface *m_surface;
    std::function<void()> m_action;
};

bool waitFor(const std::function<bool()> &condition)
{
    return cutefish::test::runUntil(condition, std::chrono::seconds(2));
}

class CommitReadinessTest : public testing::Test
{
protected:
    void SetUp() override { m_surface = m_compositor.createSurface(); }

    std::shared_ptr<FencedBuffer> commitFenced(Surface *surface, FakeFence &fence)
    {
        auto buffer = std::make_shared<FencedBuffer>();
        surface->attach(buffer, base::Point());
        surface->setAcquireFence(fence.take());
        surface->commit();
        return buffer;
    }

    void fifoOutputs()
    {
        m_scene.setSize({200, 100});
        m_compositor.setFifoPacingOutputs({{"left", {0, 0, 100, 100}},
                                           {"right", {100, 0, 100, 100}}});
    }

    Compositor::FifoOpportunity prepareFifoLatch(const std::string &output, uint64_t generation)
    {
        testsupport::FakeRenderer renderer;
        m_compositor.updateTextures(renderer);
        return m_compositor.captureFifoOpportunity(output, generation,
                                                    Compositor::FifoOpportunityKind::Image);
    }

    std::shared_ptr<FencedBuffer> mapFifo(Surface *surface, const base::Point &position = {})
    {
        auto buffer = std::make_shared<FencedBuffer>(true);
        surface->setPosition(position);
        surface->attach(buffer, {});
        EXPECT_TRUE(surface->commit());
        EXPECT_TRUE(surface->isMapped());
        return buffer;
    }

    // Outlives the surfaces, whose destructors cancel callbacks that write here.
    std::vector<std::optional<uint32_t>> m_fired;

    scene::Scene m_scene;
    Compositor m_compositor {m_scene.root()};
    std::unique_ptr<Surface> m_surface;
};

TEST_F(CommitReadinessTest, FifoSetAndWaitHoldForTheRelevantDistinctLatch)
{
    fifoOutputs();
    auto a = mapFifo(m_surface.get());
    m_surface->requestFifoBarrier();
    ASSERT_TRUE(m_surface->commit()); // An empty set still has a latch obligation.
    EXPECT_TRUE(m_compositor.needsFifoOpportunity("left"));
    EXPECT_FALSE(m_compositor.needsFifoOpportunity("right"));

    auto b = std::make_shared<FencedBuffer>(true);
    m_surface->attach(b, {});
    m_surface->requestFifoWait();
    m_surface->requestFifoBarrier();
    ASSERT_TRUE(m_surface->commit());
    auto c = std::make_shared<FencedBuffer>(true);
    m_surface->attach(c, {});
    m_surface->requestFifoWait();
    ASSERT_TRUE(m_surface->commit());
    ASSERT_EQ(m_surface->heldCommitCount(), 2u);
    EXPECT_EQ(m_surface->buffer(), a);

    auto unprepared = m_compositor.captureFifoOpportunity(
            "left", 1, Compositor::FifoOpportunityKind::Image);
    m_compositor.completeFifoOpportunity(unprepared, "left", 1, true);
    auto idleTooSoon = m_compositor.captureFifoOpportunity(
            "left", 2, Compositor::FifoOpportunityKind::Idle);
    m_compositor.completeFifoOpportunity(idleTooSoon, "left", 2, true);
    EXPECT_EQ(m_surface->heldCommitCount(), 2u);
    auto wrong = prepareFifoLatch("right", 3);
    m_compositor.completeFifoOpportunity(wrong, "right", 3, true);
    auto rejected = prepareFifoLatch("left", 4);
    m_compositor.completeFifoOpportunity(rejected, "left", 4, false);
    m_compositor.completeFifoOpportunity(rejected, "left", 4, true); // late success for a discard
    auto original = prepareFifoLatch("left", 5);
    auto first = std::move(original);
    m_compositor.completeFifoOpportunity(original, "left", 5, true);
    m_compositor.completeFifoOpportunity(first, "right", 5, true);
    m_compositor.completeFifoOpportunity(first, "left", 6, true);
    m_compositor.frameDrawn(20, 90);
    m_compositor.frameDiscarded(91);
    m_compositor.finishIdleFrameCallbacks({0, 0, 100, 100}, 20, 92);
    EXPECT_EQ(m_surface->heldCommitCount(), 2u);
    EXPECT_EQ(m_surface->buffer(), a);

    m_compositor.completeFifoOpportunity(first, "left", 5, true);
    // Never drain client commits inline from a display notification.
    EXPECT_EQ(m_surface->heldCommitCount(), 2u);
    ASSERT_TRUE(waitFor([&] { return m_surface->buffer() == b; }));
    ASSERT_EQ(m_surface->heldCommitCount(), 1u);
    m_compositor.completeFifoOpportunity(first, "left", 5, true);
    EXPECT_EQ(m_surface->buffer(), b);
    auto second = prepareFifoLatch("left", 6);
    m_compositor.completeFifoOpportunity(second, "left", 6, true);
    ASSERT_TRUE(waitFor([&] { return m_surface->buffer() == c; }));
    EXPECT_EQ(m_surface->heldCommitCount(), 0u);
}

TEST_F(CommitReadinessTest, FifoWaitAndAcquireFenceAreBothRequired)
{
    fifoOutputs();
    auto a = mapFifo(m_surface.get());
    for (const bool fenceFirst : {false, true}) {
        SCOPED_TRACE(fenceFirst);
        m_surface->requestFifoBarrier();
        ASSERT_TRUE(m_surface->commit());
        auto b = std::make_shared<FencedBuffer>(true);
        FakeFence fence;
        m_surface->attach(b, {});
        m_surface->setAcquireFence(fence.take());
        m_surface->requestFifoWait();
        ASSERT_TRUE(m_surface->commit());
        const auto token = fenceFirst ? 2u : 1u;
        auto latch = prepareFifoLatch("left", token);
        if (fenceFirst)
            fence.signal();
        else
            m_compositor.completeFifoOpportunity(latch, "left", token, true);
        test::runFor(std::chrono::milliseconds(20));
        ASSERT_EQ(m_surface->heldCommitCount(), 1u);
        EXPECT_EQ(m_surface->buffer(), a);
        if (fenceFirst)
            m_compositor.completeFifoOpportunity(latch, "left", token, true);
        else
            fence.signal();
        ASSERT_TRUE(waitFor([&] { return m_surface->buffer() == b; }));
        a = std::move(b);
    }
}

TEST_F(CommitReadinessTest, EmptyFifoSetNeedsAnOpportunityButNotAnImageOrCallback)
{
    fifoOutputs();
    auto pool = testsupport::makePool(4096);
    ASSERT_TRUE(pool);
    auto pixels = pool->createBuffer({8, 8}, 0, 32, render::PixelFormat::Bgra8888, nullptr);
    ASSERT_TRUE(pixels);
    m_surface->attach(pixels, {});
    ASSERT_TRUE(m_surface->commit());
    testsupport::FakeRenderer renderer;
    ASSERT_TRUE(m_surface->updateTexture(renderer));
    m_surface->requestFifoBarrier();
    ASSERT_TRUE(m_surface->commit());
    EXPECT_EQ(m_compositor.frameDemand({0, 0, 100, 100}), render::FrameDemand::None);
    EXPECT_TRUE(m_compositor.needsFifoOpportunity("left"));
    m_surface->requestFifoWait();
    ASSERT_TRUE(m_surface->commit());
    ASSERT_EQ(m_surface->heldCommitCount(), 1u);
    // The adapter may report the actual following non-tearing latching
    // deadline without submitting an image or manufacturing presentation.
    auto latch = m_compositor.captureFifoOpportunity(
            "left", 1, Compositor::FifoOpportunityKind::Idle);
    m_compositor.completeFifoOpportunity(latch, "left", 1, true);
    ASSERT_TRUE(waitFor([&] { return m_surface->heldCommitCount() == 0; }));
    EXPECT_EQ(m_compositor.frameDemand({0, 0, 100, 100}), render::FrameDemand::None);
}

TEST_F(CommitReadinessTest, FifoHeldDamageIsPublishedOnlyAtAdmission)
{
    fifoOutputs();
    auto pixels = mapFifo(m_surface.get());
    testsupport::FakeRenderer renderer;
    ASSERT_TRUE(m_surface->updateTexture(renderer));
    auto *node = m_surface->node();
    const base::Region first(base::Rect(1, 2, 3, 4));
    const base::Region second(base::Rect(11, 12, 3, 4));
    m_surface->damage({1, 2, 3, 4});
    ASSERT_TRUE(m_surface->commit());
    const auto before = node->contentRevision();
    ASSERT_EQ(m_surface->damageRegion(), first);
    // The image has already consumed the first damage; the surface's
    // accumulated API retains it without requiring another image.
    const render::OutputRenderContext left {"left", {0, 0, 100, 100}, {100, 100}};
    renderer.setOutputContext(left);
    m_scene.render(renderer);
    ASSERT_FALSE(m_scene.hasDamage(left));
    m_surface->requestFifoBarrier();
    ASSERT_TRUE(m_surface->commit());
    m_surface->requestFifoWait();
    m_surface->damage({11, 12, 3, 4});
    ASSERT_TRUE(m_surface->commit());
    ASSERT_EQ(m_surface->heldCommitCount(), 1u);
    EXPECT_EQ(node->contentRevision(), before);
    EXPECT_EQ(m_surface->damageRegion(), first);
    ASSERT_FALSE(m_scene.hasDamage(left));
    auto latch = m_compositor.captureFifoOpportunity(
            "left", 1, Compositor::FifoOpportunityKind::Idle);
    m_compositor.completeFifoOpportunity(latch, "left", 1, true);
    ASSERT_TRUE(waitFor([&] { return m_surface->heldCommitCount() == 0; }));
    EXPECT_EQ(node->contentRevision(), before + 1);
    EXPECT_EQ(node->damageSince(before), second);
    EXPECT_EQ(m_surface->damageRegion(), first + second);
    ASSERT_TRUE(m_surface->commit());
    EXPECT_EQ(node->contentRevision(), before + 1);
}

TEST_F(CommitReadinessTest, FifoWorkTargetsOnlyItsOwnerAndNeverAPlainRepaint)
{
    fifoOutputs();
    auto a = mapFifo(m_surface.get(), {110, 0});
    testsupport::FakeRenderer renderer;
    ASSERT_TRUE(m_surface->updateTexture(renderer));
    std::vector<std::string> owners;
    unsigned repaints = 0;
    auto requests = m_compositor.fifoOpportunityNeeded.connect(
            [&](const std::string &owner) { owners.push_back(owner); });
    auto repaint = m_compositor.repaintNeeded.connect([&](bool) { ++repaints; });
    m_surface->requestFifoBarrier();
    ASSERT_TRUE(m_surface->commit());
    ASSERT_TRUE(waitFor([&] { return !owners.empty(); }));
    EXPECT_EQ(owners, std::vector<std::string> {"right"});
    EXPECT_EQ(repaints, 0u);
    m_surface->requestFifoWait();
    ASSERT_TRUE(m_surface->commit());
    auto latch = m_compositor.captureFifoOpportunity(
            "right", 1, Compositor::FifoOpportunityKind::Idle);
    m_compositor.completeFifoOpportunity(latch, "right", 1, true);
    ASSERT_TRUE(waitFor([&] { return !m_compositor.hasFifoBarriers(); }));
    ASSERT_TRUE(waitFor([&] { return m_surface->heldCommitCount() == 0; }));
    EXPECT_EQ(owners.size(), 1u);
}

TEST_F(CommitReadinessTest, DetachedSurfaceAndFailedCurrentUploadAreExplicitProgressExemptions)
{
    fifoOutputs();
    auto a = mapFifo(m_surface.get());
    testsupport::FakeRenderer renderer;
    ASSERT_TRUE(m_surface->updateTexture(renderer));
    m_surface->requestFifoBarrier();
    ASSERT_TRUE(m_surface->commit());
    m_surface->requestFifoWait();
    ASSERT_TRUE(m_surface->commit());
    ASSERT_EQ(m_surface->heldCommitCount(), 1u);
    m_surface->reparentNode(nullptr);
    ASSERT_TRUE(waitFor([&] { return m_surface->heldCommitCount() == 0; }));
    EXPECT_FALSE(m_compositor.hasFifoBarriers());
    m_surface->reparentNode(m_scene.root());
    auto failed = std::make_shared<FencedBuffer>();
    m_surface->attach(failed, {});
    m_surface->requestFifoBarrier();
    ASSERT_TRUE(m_surface->commit());
    m_surface->requestFifoWait();
    ASSERT_TRUE(m_surface->commit());
    ASSERT_EQ(m_surface->heldCommitCount(), 1u);
    auto tooSoon = m_compositor.captureFifoOpportunity(
            "left", 1, Compositor::FifoOpportunityKind::Image);
    EXPECT_TRUE(tooSoon.empty());
    EXPECT_FALSE(m_surface->updateTexture(renderer));
    EXPECT_FALSE(m_compositor.hasFifoBarriers());
    ASSERT_TRUE(waitFor([&] { return m_surface->heldCommitCount() == 0; }));
    EXPECT_EQ(m_surface->buffer(), failed);
}

TEST_F(CommitReadinessTest, FifoPacingUsesStableOwnerAndMakesProgressAfterOutputLoss)
{
    fifoOutputs();
    auto a = mapFifo(m_surface.get(), {68, 0}); // Same overlap with the two heads.
    m_surface->requestFifoBarrier();
    ASSERT_TRUE(m_surface->commit());
    EXPECT_TRUE(m_compositor.needsFifoOpportunity("left"));
    auto b = std::make_shared<FencedBuffer>(true);
    m_surface->attach(b, {});
    m_surface->requestFifoWait();
    ASSERT_TRUE(m_surface->commit());

    auto obsolete = prepareFifoLatch("left", 1);
    m_compositor.setFifoPacingOutputs({{"left", {0, 0, 100, 100}, false},
                                       {"right", {100, 0, 100, 100}, true}});
    EXPECT_TRUE(m_compositor.needsFifoOpportunity("right"));
    m_compositor.setFifoPacingOutputs({{"right", {100, 0, 100, 100}, false},
                                       {"left", {0, 0, 100, 100}, true}});
    EXPECT_TRUE(m_compositor.needsFifoOpportunity("left"));
    m_compositor.completeFifoOpportunity(obsolete, "left", 1, true);
    EXPECT_EQ(m_surface->buffer(), a);
    // All heads gone/DPMS-off: no future deadline can progress this client.
    m_compositor.setFifoPacingOutputs({});
    EXPECT_EQ(m_surface->heldCommitCount(), 1u);
    ASSERT_TRUE(waitFor([&] { return m_surface->buffer() == b; }));
    EXPECT_FALSE(m_compositor.needsFifoOpportunity("left"));
}

TEST_F(CommitReadinessTest, HiddenSurfaceDoesNotStrandItsFifoWait)
{
    fifoOutputs();
    auto a = mapFifo(m_surface.get());
    m_surface->requestFifoBarrier();
    ASSERT_TRUE(m_surface->commit());
    auto b = std::make_shared<FencedBuffer>(true);
    m_surface->attach(b, {});
    m_surface->requestFifoWait();
    ASSERT_TRUE(m_surface->commit());
    ASSERT_EQ(m_surface->heldCommitCount(), 1u);
    m_surface->setHidden(true);
    EXPECT_EQ(m_surface->buffer(), a);
    ASSERT_TRUE(waitFor([&] { return m_surface->buffer() == b; }));
    EXPECT_FALSE(m_compositor.needsFifoOpportunity("left"));
}

TEST_F(CommitReadinessTest, MovedOffEveryOutputDoesNotStrandItsFifoWait)
{
    fifoOutputs();
    auto a = mapFifo(m_surface.get());
    m_surface->requestFifoBarrier();
    ASSERT_TRUE(m_surface->commit());
    auto b = std::make_shared<FencedBuffer>(true);
    m_surface->attach(b, {});
    m_surface->requestFifoWait();
    ASSERT_TRUE(m_surface->commit());
    ASSERT_EQ(m_surface->heldCommitCount(), 1u);
    m_surface->setPosition({400, 400});
    m_compositor.takeMovedSurfaces();
    EXPECT_EQ(m_surface->buffer(), a);
    ASSERT_TRUE(waitFor([&] { return m_surface->buffer() == b; }));
}

TEST_F(CommitReadinessTest, SynchronizedChildIgnoresFifoWaitUntilDesynchronization)
{
    fifoOutputs();
    auto parent = mapFifo(m_surface.get());
    auto child = m_compositor.createSurface();
    auto role = SubSurface::create(child.get(), m_surface.get());
    ASSERT_TRUE(role);
    auto a = std::make_shared<FencedBuffer>(true);
    child->attach(a, {});
    child->requestFifoBarrier();
    ASSERT_TRUE(child->commit());
    ASSERT_TRUE(m_surface->commit());
    ASSERT_EQ(child->buffer(), a);
    ASSERT_TRUE(child->isSynchronized());
    auto b = std::make_shared<FencedBuffer>(true);
    child->attach(b, {});
    child->requestFifoWait();
    ASSERT_TRUE(child->commit());
    EXPECT_EQ(child->heldCommitCount(), 0u);
    EXPECT_EQ(child->buffer(), a);
    ASSERT_TRUE(m_surface->commit());
    EXPECT_EQ(child->buffer(), b);

    ASSERT_TRUE(role->setCommitBehavior(false));
    auto c = std::make_shared<FencedBuffer>(true);
    child->attach(c, {});
    child->requestFifoWait();
    ASSERT_TRUE(child->commit());
    EXPECT_EQ(child->heldCommitCount(), 1u);
    auto latch = prepareFifoLatch("left", 1);
    m_compositor.completeFifoOpportunity(latch, "left", 1, true);
    ASSERT_TRUE(waitFor([&] { return child->buffer() == c; }));
}

TEST_F(CommitReadinessTest, DestroyedSurfaceCannotReceiveAStaleFifoOpportunity)
{
    fifoOutputs();
    auto a = mapFifo(m_surface.get());
    m_surface->requestFifoBarrier();
    ASSERT_TRUE(m_surface->commit());
    m_surface->requestFifoWait();
    ASSERT_TRUE(m_surface->commit());
    auto obsolete = prepareFifoLatch("left", 1);
    m_surface.reset();

    m_surface = m_compositor.createSurface();
    auto b = mapFifo(m_surface.get());
    m_surface->requestFifoBarrier();
    ASSERT_TRUE(m_surface->commit());
    m_surface->requestFifoWait();
    ASSERT_TRUE(m_surface->commit());
    m_compositor.completeFifoOpportunity(obsolete, "left", 1, true);
    test::runFor(std::chrono::milliseconds(10));
    ASSERT_EQ(m_surface->heldCommitCount(), 1u);
    auto fresh = prepareFifoLatch("left", 2);
    m_compositor.completeFifoOpportunity(fresh, "left", 2, true);
    ASSERT_TRUE(waitFor([&] { return m_surface->heldCommitCount() == 0; }));
}

TEST_F(CommitReadinessTest, FifoCompletionDefersRoleCallbacksThatDestroyAnotherSurface)
{
    fifoOutputs();
    auto a = mapFifo(m_surface.get());
    auto other = m_compositor.createSurface();
    auto b = mapFifo(other.get(), {20, 0});
    for (auto *surface : {m_surface.get(), other.get()}) {
        surface->requestFifoBarrier();
        ASSERT_TRUE(surface->commit());
        surface->requestFifoWait();
        ASSERT_TRUE(surface->commit());
        EXPECT_EQ(surface->heldCommitCount(), 1u);
    }
    CommitActionObserver observer(m_surface.get(), [&] { other.reset(); });
    auto latch = prepareFifoLatch("left", 1);
    m_compositor.completeFifoOpportunity(latch, "left", 1, true);
    ASSERT_TRUE(other);
    EXPECT_EQ(m_surface->heldCommitCount(), 1u);
    ASSERT_TRUE(waitFor([&] { return !other && m_surface->heldCommitCount() == 0; }));
    EXPECT_EQ(m_surface->buffer(), a);
}

TEST_F(CommitReadinessTest, RemovingFifoBlockingChildOrRoleDrainsSurvivingRootAndPeer)
{
    for (const bool destroyRole : {false, true}) {
        SCOPED_TRACE(destroyRole);
        fifoOutputs();
        auto rootBuffer = mapFifo(m_surface.get());
        auto child = m_compositor.createSurface();
        auto peer = m_compositor.createSurface();
        auto role = SubSurface::create(child.get(), m_surface.get());
        auto peerRole = SubSurface::create(peer.get(), m_surface.get());
        ASSERT_TRUE(role);
        ASSERT_TRUE(peerRole);
        ASSERT_TRUE(role->setCommitBehavior(false));
        ASSERT_TRUE(peerRole->setCommitBehavior(false));
        auto childBuffer = mapFifo(child.get());
        auto peerBuffer = mapFifo(peer.get(), {20, 0});
        child->requestFifoBarrier();
        ASSERT_TRUE(child->commit());
        child->requestFifoWait();
        ASSERT_TRUE(child->commit());
        RoleObserver rootState(m_surface.get()), peerState(peer.get());
        rootState.pending = 11;
        peerState.pending = 12;
        ASSERT_TRUE(m_surface->commit());
        ASSERT_TRUE(peer->commit());
        ASSERT_EQ(child->heldCommitCount(), 1u);
        ASSERT_EQ(m_surface->heldCommitCount(), 1u);
        ASSERT_EQ(peer->heldCommitCount(), 1u);
        auto obsolete = prepareFifoLatch("left", destroyRole ? 2 : 1);

        if (destroyRole)
            role.reset();
        else
            child.reset();
        // Role removal must not apply arbitrary client commits from inside
        // the protocol destructor. Neither surviving tree needs a new fence.
        EXPECT_EQ(m_surface->heldCommitCount(), 1u);
        EXPECT_EQ(peer->heldCommitCount(), 1u);
        ASSERT_TRUE(waitFor([&] {
            return m_surface->heldCommitCount() == 0 && peer->heldCommitCount() == 0
                    && (!child || child->heldCommitCount() == 0);
        }));
        EXPECT_EQ(rootState.applied, std::vector<int> {11});
        EXPECT_EQ(peerState.applied, std::vector<int> {12});
        m_compositor.completeFifoOpportunity(obsolete, "left", destroyRole ? 2 : 1, true);
        if (child)
            EXPECT_FALSE(child->isMapped());
    }
}

TEST_F(CommitReadinessTest, ReentrantNestedRemovalDuringFifoDrainLeavesReadyRootWorkProgressing)
{
    enum class Removal { InvokingLeaf, ItsAncestor, AncestorRole };
    uint64_t generation = 0;
    for (auto removal : {Removal::InvokingLeaf, Removal::ItsAncestor, Removal::AncestorRole}) {
        SCOPED_TRACE(int(removal));
        fifoOutputs();
        auto rootBuffer = mapFifo(m_surface.get());
        auto middle = m_compositor.createSurface();
        auto leaf = m_compositor.createSurface();
        auto peer = m_compositor.createSurface();
        auto middleRole = SubSurface::create(middle.get(), m_surface.get());
        auto leafRole = SubSurface::create(leaf.get(), middle.get());
        auto peerRole = SubSurface::create(peer.get(), m_surface.get());
        ASSERT_TRUE(middleRole);
        ASSERT_TRUE(leafRole);
        ASSERT_TRUE(peerRole);
        ASSERT_TRUE(middleRole->setCommitBehavior(false));
        ASSERT_TRUE(leafRole->setCommitBehavior(false));
        ASSERT_TRUE(peerRole->setCommitBehavior(false));
        auto middleBuffer = mapFifo(middle.get());
        auto leafBuffer = mapFifo(leaf.get());
        auto peerBuffer = mapFifo(peer.get(), {20, 0});
        leaf->requestFifoBarrier();
        ASSERT_TRUE(leaf->commit());
        leaf->requestFifoWait();
        ASSERT_TRUE(leaf->commit());
        RoleObserver rootState(m_surface.get()), peerState(peer.get());
        rootState.pending = 21;
        peerState.pending = 22;
        ASSERT_TRUE(m_surface->commit());
        ASSERT_TRUE(peer->commit());
        ASSERT_EQ(leaf->heldCommitCount(), 1u);
        ASSERT_EQ(m_surface->heldCommitCount(), 1u);
        int destructions = 0;
        CommitActionObserver observer(leaf.get(), [&] {
            ++destructions;
            switch (removal) {
            case Removal::InvokingLeaf:
                leaf.reset();
                break;
            case Removal::ItsAncestor:
                middle.reset();
                break;
            case Removal::AncestorRole:
                middleRole.reset();
                break;
            }
        });

        auto latch = prepareFifoLatch("left", ++generation);
        m_compositor.completeFifoOpportunity(latch, "left", generation, true);
        EXPECT_EQ(destructions, 0); // Never inside display completion.
        ASSERT_TRUE(waitFor([&] {
            return destructions == 1 && m_surface->heldCommitCount() == 0
                    && peer->heldCommitCount() == 0 && (!leaf || leaf->heldCommitCount() == 0);
        }));
        EXPECT_EQ(rootState.applied, std::vector<int> {21});
        EXPECT_EQ(peerState.applied, std::vector<int> {22});
    }
}

TEST_F(CommitReadinessTest, FifoHeldBudgetCoversTheWholeRootHierarchyAndRoleChanges)
{
    fifoOutputs();
    auto a = mapFifo(m_surface.get());
    auto child = m_compositor.createSurface();
    auto role = SubSurface::create(child.get(), m_surface.get());
    ASSERT_TRUE(role);
    m_surface->requestFifoBarrier();
    ASSERT_TRUE(m_surface->commit());
    m_surface->requestFifoWait();
    ASSERT_TRUE(m_surface->commit());
    for (size_t i = 1; i < Surface::kMaxFifoHeldCommits; ++i)
        ASSERT_TRUE((i % 2 ? child.get() : m_surface.get())->commit());
    EXPECT_EQ(m_surface->heldCommitCount() + child->heldCommitCount(),
              Surface::kMaxFifoHeldCommits);
    EXPECT_FALSE(child->commit());
    EXPECT_FALSE(role->setCommitBehavior(false));
    EXPECT_TRUE(child->isSynchronized());
    EXPECT_EQ(m_surface->heldCommitCount() + child->heldCommitCount(),
              Surface::kMaxFifoHeldCommits);

    // Tests can drive the limit without disconnecting. The wire caller posts
    // wl_display.no_memory rather than bypassing root commit ordering.
    auto latch = prepareFifoLatch("left", 1);
    m_compositor.completeFifoOpportunity(latch, "left", 1, true);
    ASSERT_TRUE(waitFor([&] {
        return m_surface->heldCommitCount() == 0 && child->heldCommitCount() == 0;
    }));
}

CommitTimestamp futureTime(unsigned milliseconds)
{
    const auto now = CommitTimestamp::now().value();
    const uint64_t nanos = uint64_t(now.nanos) + milliseconds * uint64_t(1000000);
    return {now.seconds + nanos / 1000000000, uint32_t(nanos % 1000000000)};
}

TEST(CommitTimestampTest, WireClockRangeAndKernelRangeAreDistinct)
{
    constexpr uint64_t maxNs = std::numeric_limits<int64_t>::max();
    const CommitTimestamp end {maxNs / 1000000000, uint32_t(maxNs % 1000000000)};
    const CommitTimestamp beyond {end.seconds, end.nanos + 1};
    const CommitTimestamp huge {std::numeric_limits<uint64_t>::max(), 999999999};
    const CommitTimestamp invalid {0, 1000000000};
    EXPECT_TRUE(end.valid());
    if (end.seconds <= uint64_t(std::numeric_limits<time_t>::max()))
        EXPECT_TRUE(end.kernelDeadline());
    EXPECT_FALSE(beyond.kernelDeadline());
    EXPECT_TRUE(huge.valid());
    EXPECT_FALSE(huge.kernelDeadline());
    EXPECT_GT(huge, end);
    EXPECT_FALSE(invalid.valid());
    EXPECT_FALSE(invalid.kernelDeadline());
    EXPECT_TRUE((CommitTimestamp{0, 0} < CommitTimestamp::now().value()));
}

TEST_F(CommitReadinessTest, TimedDamageAndQueuedEmptyCommitPublishOnlyUponAdmission)
{
    fifoOutputs();
    ASSERT_TRUE(m_compositor.initializeCommitTiming());
    auto pixels = mapFifo(m_surface.get());
    testsupport::FakeRenderer renderer;
    ASSERT_TRUE(m_surface->updateTexture(renderer));
    auto *node = m_surface->node();
    const base::Region first(base::Rect(1, 2, 3, 4));
    const base::Region second(base::Rect(11, 12, 3, 4));
    m_surface->damage({1, 2, 3, 4});
    ASSERT_TRUE(m_surface->commit());
    ASSERT_EQ(m_surface->damageRegion(), first);
    const render::OutputRenderContext left {"left", {0, 0, 100, 100}, {100, 100}};
    renderer.setOutputContext(left);
    m_scene.render(renderer);
    ASSERT_FALSE(m_scene.hasDamage(left));
    const auto before = node->contentRevision();

    // Real monotonic timer admission, not a predicted frame or fabricated
    // presentation. The later untimed empty commit is queued behind it.
    const auto target = futureTime(300);
    ASSERT_EQ(m_surface->requestCommitTimestamp(target), Surface::TimestampResult::Accepted);
    m_surface->damage({11, 12, 3, 4});
    ASSERT_TRUE(m_surface->commit());
    ASSERT_TRUE(m_surface->commit());
    ASSERT_EQ(m_surface->heldCommitCount(), 2u);
    test::runFor(std::chrono::milliseconds(20));
    ASSERT_LT(CommitTimestamp::now().value(), target);
    EXPECT_EQ(m_surface->heldCommitCount(), 2u);
    EXPECT_EQ(node->contentRevision(), before);
    EXPECT_EQ(m_surface->damageRegion(), first);
    EXPECT_FALSE(m_scene.hasDamage(left));

    ASSERT_TRUE(waitFor([&] { return m_surface->heldCommitCount() == 0; }));
    EXPECT_GE(CommitTimestamp::now().value(), target);
    EXPECT_EQ(node->contentRevision(), before + 1);
    EXPECT_EQ(node->damageSince(before), second);
    EXPECT_EQ(m_surface->damageRegion(), first + second);
    EXPECT_TRUE(m_scene.hasDamage(left));
    m_scene.render(renderer);
    ASSERT_FALSE(m_scene.hasDamage(left));
    ASSERT_TRUE(m_surface->commit());
    EXPECT_EQ(node->contentRevision(), before + 1);
    EXPECT_FALSE(m_scene.hasDamage(left));
}

TEST_F(CommitReadinessTest, TimestampFenceAndFifoAreConjunctiveInEitherOrder)
{
    fifoOutputs();
    ASSERT_TRUE(m_compositor.initializeCommitTiming());
    auto a = mapFifo(m_surface.get());
    for (const bool timeFirst : {false, true}) {
        SCOPED_TRACE(timeFirst);
        m_surface->requestFifoBarrier();
        ASSERT_TRUE(m_surface->commit());
        auto b = std::make_shared<FencedBuffer>(true);
        FakeFence fence;
        m_surface->attach(b, {});
        m_surface->setAcquireFence(fence.take());
        m_surface->requestFifoWait();
        const auto target = futureTime(300);
        ASSERT_EQ(m_surface->requestCommitTimestamp(target), Surface::TimestampResult::Accepted);
        ASSERT_TRUE(m_surface->commit());
        const auto token = timeFirst ? 2u : 1u;
        auto latch = prepareFifoLatch("left", token);
        if (timeFirst)
            ASSERT_TRUE(waitFor([&] { return CommitTimestamp::now().value() >= target; }));
        else {
            fence.signal();
            m_compositor.completeFifoOpportunity(latch, "left", token, true);
            test::runFor(std::chrono::milliseconds(20));
            ASSERT_LT(CommitTimestamp::now().value(), target);
        }
        EXPECT_EQ(m_surface->heldCommitCount(), 1u);
        EXPECT_EQ(m_surface->buffer(), a);
        if (timeFirst) {
            fence.signal();
            m_compositor.completeFifoOpportunity(latch, "left", token, true);
        }
        ASSERT_TRUE(waitFor([&] { return m_surface->buffer() == b; }));
        EXPECT_GE(CommitTimestamp::now().value(), target);
        a = std::move(b);
    }
}

TEST_F(CommitReadinessTest, HiddenOrOffscreenFifoProgressDoesNotClearTheTimestamp)
{
    fifoOutputs();
    ASSERT_TRUE(m_compositor.initializeCommitTiming());
    auto previous = mapFifo(m_surface.get());
    for (const bool hidden : {false, true}) {
        SCOPED_TRACE(hidden);
        m_surface->requestFifoBarrier();
        ASSERT_TRUE(m_surface->commit());
        auto content = std::make_shared<FencedBuffer>(true);
        m_surface->attach(content, {});
        m_surface->requestFifoWait();
        const auto target = futureTime(200);
        ASSERT_EQ(m_surface->requestCommitTimestamp(target), Surface::TimestampResult::Accepted);
        ASSERT_TRUE(m_surface->commit());
        ASSERT_TRUE(m_compositor.hasFifoBarriers());
        if (hidden)
            m_surface->setHidden(true);
        else {
            m_surface->setPosition({500, 0});
            m_compositor.takeMovedSurfaces();
        }
        ASSERT_TRUE(waitFor([&] { return !m_compositor.hasFifoBarriers(); }));
        ASSERT_LT(CommitTimestamp::now().value(), target);
        EXPECT_EQ(m_surface->buffer(), previous);
        EXPECT_EQ(m_surface->heldCommitCount(), 1u);
        ASSERT_TRUE(waitFor([&] { return m_surface->buffer() == content; }));
        EXPECT_GE(CommitTimestamp::now().value(), target);
        previous = content;
        m_surface->setHidden(false);
        m_surface->setPosition({});
        m_compositor.takeMovedSurfaces();
        // Give the next barrier a real prepared attachment again.
        testsupport::FakeRenderer renderer;
        m_compositor.updateTextures(renderer);
    }
}

TEST_F(CommitReadinessTest, TimestampDeadlineDoesNotBypassNewOlderRootOnMergeOrDetach)
{
    ASSERT_TRUE(m_compositor.initializeCommitTiming());
    FakeFence fence;
    auto parentBuffer = commitFenced(m_surface.get(), fence);
    auto child = m_compositor.createSurface();
    auto childBuffer = std::make_shared<FencedBuffer>();
    child->attach(childBuffer, {});
    const auto target = futureTime(200);
    ASSERT_EQ(child->requestCommitTimestamp(target), Surface::TimestampResult::Accepted);
    ASSERT_TRUE(child->commit());
    auto role = SubSurface::create(child.get(), m_surface.get());
    ASSERT_TRUE(role);
    ASSERT_TRUE(waitFor([&] { return CommitTimestamp::now().value() >= target; }));
    EXPECT_EQ(child->heldCommitCount(), 1u);
    EXPECT_EQ(child->buffer(), nullptr);
    // The role's destruction is a real root split; the surviving child's own
    // due timestamp is now eligible, without inventing a parent commit.
    role.reset();
    ASSERT_TRUE(waitFor([&] { return child->buffer() == childBuffer; }));
    EXPECT_EQ(m_surface->heldCommitCount(), 1u);
    EXPECT_EQ(m_surface->buffer(), nullptr);
    fence.signal();
    ASSERT_TRUE(waitFor([&] { return m_surface->buffer() == parentBuffer; }));
}

TEST_F(CommitReadinessTest, TimedBudgetIncludesOlderFenceAndPreventsMergingUnboundedRoots)
{
    ASSERT_TRUE(m_compositor.initializeCommitTiming());
    FakeFence fence;
    auto pure = commitFenced(m_surface.get(), fence);
    for (size_t i = 1; i <= Surface::kMaxTimedHeldCommits; ++i)
        ASSERT_TRUE(m_surface->commit()); // existing pure fence policy
    ASSERT_EQ(m_surface->heldCommitCount(), Surface::kMaxTimedHeldCommits + 1);
    const CommitTimestamp huge {std::numeric_limits<uint64_t>::max(), 999999999};
    ASSERT_EQ(m_surface->requestCommitTimestamp(huge), Surface::TimestampResult::Accepted);
    EXPECT_FALSE(m_surface->commit());
    EXPECT_TRUE(m_surface->commit()); // rejected timed update did not change pure policy

    auto timed = m_compositor.createSurface();
    auto child = m_compositor.createSurface();
    auto role = SubSurface::create(child.get(), timed.get());
    ASSERT_TRUE(role);
    ASSERT_EQ(timed->requestCommitTimestamp(huge), Surface::TimestampResult::Accepted);
    ASSERT_TRUE(timed->commit());
    bool exhausted = false;
    EXPECT_FALSE(SubSurface::create(timed.get(), m_surface.get(), &exhausted));
    EXPECT_TRUE(exhausted);
    EXPECT_EQ(timed->parentSurface(), nullptr);
    for (size_t i = 1; i < Surface::kMaxTimedHeldCommits; ++i)
        ASSERT_TRUE(child->commit());
    EXPECT_FALSE(child->commit());
    EXPECT_FALSE(role->setCommitBehavior(false));
    EXPECT_EQ(timed->heldCommitCount() + child->heldCommitCount(), Surface::kMaxTimedHeldCommits);
    EXPECT_EQ(m_surface->heldCommitCount(), Surface::kMaxTimedHeldCommits + 2);
    auto other = m_compositor.createSurface();
    auto live = std::make_shared<FencedBuffer>();
    other->attach(live, {});
    ASSERT_TRUE(other->commit());
    EXPECT_EQ(other->buffer(), live);
    EXPECT_EQ(m_surface->buffer(), nullptr);
}

TEST_F(CommitReadinessTest, OneAbsoluteTimerRearmsAfterEarliestOwnerDies)
{
    auto programmed = std::make_shared<std::vector<itimerspec>>();
    ASSERT_TRUE(m_compositor.initializeCommitTiming(std::make_unique<CommitTiming>(
            m_compositor, [programmed](int fd, const itimerspec &value) {
                programmed->push_back(value);
                return timerfd_settime(fd, TFD_TIMER_ABSTIME, &value, nullptr);
            })));
    auto later = m_compositor.createSurface();
    const auto earlyTarget = futureTime(150);
    const auto lateTarget = futureTime(350);
    ASSERT_EQ(m_surface->requestCommitTimestamp(earlyTarget), Surface::TimestampResult::Accepted);
    ASSERT_TRUE(m_surface->commit());
    ASSERT_EQ(later->requestCommitTimestamp(lateTarget), Surface::TimestampResult::Accepted);
    ASSERT_TRUE(later->commit());
    ASSERT_EQ(programmed->size(), 2u); // startup disarm + only the earliest
    m_surface.reset();
    ASSERT_EQ(programmed->size(), 3u);
    EXPECT_EQ(uint64_t(programmed->back().it_value.tv_sec), lateTarget.seconds);
    EXPECT_EQ(uint32_t(programmed->back().it_value.tv_nsec), lateTarget.nanos);
    ASSERT_TRUE(waitFor([&] { return later->heldCommitCount() == 0; }));
    EXPECT_GE(CommitTimestamp::now().value(), lateTarget);
    EXPECT_EQ(programmed->size(), 3u); // one shot, no periodic wake or rearm
}

TEST_F(CommitReadinessTest, ReachableTimerProgrammingFailureFailsAllTimedClientsClosed)
{
    auto programs = std::make_shared<unsigned>(0);
    unsigned failed = 0, unavailable = 0;
    ASSERT_TRUE(m_compositor.initializeCommitTiming(std::make_unique<CommitTiming>(
            m_compositor, [programs](int fd, const itimerspec &value) {
                if (++*programs > 1) {
                    errno = EIO;
                    return -1;
                }
                return timerfd_settime(fd, TFD_TIMER_ABSTIME, &value, nullptr);
            })));
    auto signal = m_compositor.commitTimingFailed.connect([&](Surface *) { ++failed; });
    auto lost = m_compositor.commitTimingUnavailable.connect([&] { ++unavailable; });
    auto other = m_compositor.createSurface();
    FakeFence fence;
    auto first = commitFenced(other.get(), fence);
    ASSERT_EQ(other->requestCommitTimestamp({UINT64_MAX, 999999999}),
              Surface::TimestampResult::Accepted);
    ASSERT_TRUE(other->commit()); // hidden behind older fence, no timer registered
    auto a = mapFifo(m_surface.get());
    auto b = std::make_shared<FencedBuffer>(true);
    m_surface->attach(b, {});
    ASSERT_EQ(m_surface->requestCommitTimestamp(futureTime(100)),
              Surface::TimestampResult::Accepted);
    ASSERT_TRUE(m_surface->commit());
    ASSERT_FALSE(m_compositor.commitTimingAvailable());
    ASSERT_TRUE(waitFor([&] { return failed == 2 && unavailable == 1; }));
    EXPECT_EQ(m_surface->buffer(), a);
    EXPECT_EQ(m_surface->heldCommitCount(), 1u);
    EXPECT_EQ(other->heldCommitCount(), 2u);
    EXPECT_EQ(m_surface->requestCommitTimestamp({0, 0}), Surface::TimestampResult::Unavailable);
    EXPECT_EQ(*programs, 2u);
}

TEST_F(CommitReadinessTest, ACommitWaitsForItsAcquireFence)
{
    FakeFence fence;
    auto buffer = commitFenced(m_surface.get(), fence);

    EXPECT_EQ(nullptr, m_surface->buffer());
    EXPECT_EQ(1u, m_surface->heldCommitCount());
    EXPECT_FALSE(buffer->isReleased());
    EXPECT_FALSE(m_surface->hasPendingAttachedBuffer());

    fence.signal();
    ASSERT_TRUE(waitFor([&] {
        return m_surface->buffer() == buffer;
    }));
    EXPECT_EQ(0u, m_surface->heldCommitCount());
}

TEST_F(CommitReadinessTest, ASignalledFenceAppliesAtOnce)
{
    FakeFence fence;
    fence.signal();
    auto buffer = commitFenced(m_surface.get(), fence);

    EXPECT_EQ(buffer, m_surface->buffer());
    EXPECT_EQ(0u, m_surface->heldCommitCount());
}

TEST_F(CommitReadinessTest, ImplicitFencesHoldTheCommit)
{
    FakeFence fence;
    auto buffer = std::make_shared<FencedBuffer>();
    buffer->fences.push_back(fence.take());
    m_surface->attach(buffer, base::Point());
    m_surface->commit();
    EXPECT_EQ(nullptr, m_surface->buffer());

    fence.signal();
    ASSERT_TRUE(waitFor([&] {
        return m_surface->buffer() == buffer;
    }));
}

TEST_F(CommitReadinessTest, ExplicitSyncIgnoresImplicitFences)
{
    FakeFence implicit;
    FakeFence acquire;
    acquire.signal();
    auto buffer = std::make_shared<FencedBuffer>();
    buffer->fences.push_back(implicit.take());
    m_surface->attach(buffer, base::Point());
    m_surface->setAcquireFence(acquire.take());
    m_surface->commit();

    EXPECT_EQ(buffer, m_surface->buffer());
    EXPECT_EQ(0, buffer->implicitFenceQueries);
}

TEST_F(CommitReadinessTest, LaterCommitsWaitBehindAHeldOne)
{
    FakeFence fence;
    m_surface->requestFrameCallback([this](std::optional<uint32_t> time) {
        m_fired.push_back(time);
    });
    auto buffer = commitFenced(m_surface.get(), fence);

    m_surface->damage(base::Rect(0, 0, 8, 8));
    m_surface->requestFrameCallback([this](std::optional<uint32_t> time) {
        m_fired.push_back(time);
    });
    m_surface->commit();
    EXPECT_EQ(2u, m_surface->heldCommitCount());
    EXPECT_EQ(0u, m_surface->committedFrameCallbackCount());

    fence.signal();
    ASSERT_TRUE(waitFor([&] {
        return m_surface->heldCommitCount() == 0;
    }));
    EXPECT_EQ(buffer, m_surface->buffer());
    EXPECT_EQ(2u, m_surface->committedFrameCallbackCount());
    EXPECT_TRUE(m_fired.empty());
}

TEST_F(CommitReadinessTest, AcquireHeldDamageAndLaterEmptyCommitDoNotReplayDamage)
{
    auto pixels = mapFifo(m_surface.get());
    testsupport::FakeRenderer renderer;
    ASSERT_TRUE(m_surface->updateTexture(renderer));
    auto *node = m_surface->node();
    const base::Region first(base::Rect(3, 4, 5, 6));
    const base::Region second(base::Rect(14, 15, 5, 6));
    m_surface->damage({3, 4, 5, 6});
    ASSERT_TRUE(m_surface->commit());
    const auto before = node->contentRevision();
    FakeFence acquire;
    auto next = std::make_shared<FencedBuffer>(true);
    m_surface->attach(next, {});
    m_surface->setAcquireFence(acquire.take());
    m_surface->damage({14, 15, 5, 6});
    ASSERT_TRUE(m_surface->commit());
    ASSERT_TRUE(m_surface->commit());
    ASSERT_EQ(m_surface->heldCommitCount(), 2u);
    EXPECT_EQ(node->contentRevision(), before);
    EXPECT_EQ(m_surface->damageRegion(), first);
    acquire.signal();
    ASSERT_TRUE(waitFor([&] { return m_surface->heldCommitCount() == 0; }));
    EXPECT_EQ(m_surface->buffer(), next);
    EXPECT_EQ(node->contentRevision(), before + 1);
    EXPECT_EQ(node->damageSince(before), second);
    EXPECT_EQ(m_surface->damageRegion(), first + second);
    EXPECT_EQ(m_surface->frameDemand(), render::FrameDemand::Draw);
}

TEST_F(CommitReadinessTest, RoleStateIsTakenWhenTheClientCommits)
{
    RoleObserver role(m_surface.get());
    FakeFence fence;
    role.pending = 1;
    commitFenced(m_surface.get(), fence);
    role.pending = 2;
    m_surface->commit();
    role.pending = 3;
    EXPECT_TRUE(role.applied.empty());

    fence.signal();
    ASSERT_TRUE(waitFor([&] {
        return role.applied.size() == 2;
    }));
    EXPECT_EQ((std::vector<int> {1, 2}), role.applied);
}

TEST_F(CommitReadinessTest, ARemovedObserverDropsItsHeldRoleState)
{
    auto role = std::make_unique<RoleObserver>(m_surface.get());
    FakeFence fence;
    commitFenced(m_surface.get(), fence);
    role.reset();

    fence.signal();
    EXPECT_TRUE(waitFor([&] {
        return m_surface->heldCommitCount() == 0;
    }));
}

TEST_F(CommitReadinessTest, OtherSurfacesDoNotWait)
{
    FakeFence fence;
    commitFenced(m_surface.get(), fence);

    std::unique_ptr<Surface> other = m_compositor.createSurface();
    auto buffer = std::make_shared<FencedBuffer>();
    other->attach(buffer, base::Point());
    other->commit();
    EXPECT_EQ(buffer, other->buffer());
    EXPECT_EQ(1u, m_surface->heldCommitCount());
}

TEST_F(CommitReadinessTest, ADesynchronizedChildWaitsBehindItsParent)
{
    std::unique_ptr<Surface> child = m_compositor.createSurface();
    std::unique_ptr<SubSurface> sub = SubSurface::create(child.get(), m_surface.get());
    sub->setCommitBehavior(false);

    FakeFence fence;
    auto parentBuffer = commitFenced(m_surface.get(), fence);
    auto childBuffer = std::make_shared<FencedBuffer>();
    child->attach(childBuffer, base::Point());
    child->commit();
    EXPECT_EQ(nullptr, child->buffer());
    EXPECT_EQ(1u, child->heldCommitCount());

    fence.signal();
    ASSERT_TRUE(waitFor([&] {
        return child->buffer() == childBuffer;
    }));
    EXPECT_EQ(parentBuffer, m_surface->buffer());
}

TEST_F(CommitReadinessTest, ASynchronizedChildCommitWaitsForTheParentsHeldCommit)
{
    std::unique_ptr<Surface> child = m_compositor.createSurface();
    std::unique_ptr<SubSurface> sub = SubSurface::create(child.get(), m_surface.get());

    FakeFence fence;
    auto childBuffer = std::make_shared<FencedBuffer>();
    child->attach(childBuffer, base::Point());
    child->commit();
    auto parentBuffer = commitFenced(m_surface.get(), fence);
    EXPECT_EQ(nullptr, child->buffer());

    fence.signal();
    ASSERT_TRUE(waitFor([&] {
        return m_surface->buffer() == parentBuffer;
    }));
    EXPECT_EQ(childBuffer, child->buffer());
}

TEST_F(CommitReadinessTest, SetDesyncAppliesTheCacheInOrder)
{
    std::unique_ptr<Surface> child = m_compositor.createSurface();
    std::unique_ptr<SubSurface> sub = SubSurface::create(child.get(), m_surface.get());

    FakeFence fence;
    commitFenced(m_surface.get(), fence);
    auto childBuffer = std::make_shared<FencedBuffer>();
    child->attach(childBuffer, base::Point());
    child->commit();
    sub->setCommitBehavior(false);
    EXPECT_EQ(nullptr, child->buffer());

    fence.signal();
    ASSERT_TRUE(waitFor([&] {
        return child->buffer() == childBuffer;
    }));
    EXPECT_EQ(0u, child->heldCommitCount());
}

TEST_F(CommitReadinessTest, AWaitingSynchronizedCommitStaysCachedAfterSetDesync)
{
    std::unique_ptr<Surface> child = m_compositor.createSurface();
    std::unique_ptr<SubSurface> sub = SubSurface::create(child.get(), m_surface.get());

    FakeFence childFence;
    FakeFence parentFence;
    auto resized = commitFenced(child.get(), childFence);
    auto parentBuffer = commitFenced(m_surface.get(), parentFence);
    sub->setCommitBehavior(false);
    auto next = std::make_shared<FencedBuffer>();
    child->attach(next, base::Point());
    child->commit();

    childFence.signal();
    ASSERT_TRUE(waitFor([&] {
        return child->heldCommitCount() == 2;
    }));
    EXPECT_NE(resized, child->buffer());
    EXPECT_EQ(nullptr, child->buffer());

    parentFence.signal();
    ASSERT_TRUE(waitFor([&] {
        return m_surface->buffer() == parentBuffer;
    }));
    EXPECT_EQ(next, child->buffer());
    EXPECT_EQ(0u, child->heldCommitCount());
    EXPECT_FALSE(child->isSynchronized());
}

TEST_F(CommitReadinessTest, AChildLeavingTheTreeStopsWaiting)
{
    std::unique_ptr<Surface> child = m_compositor.createSurface();
    std::unique_ptr<SubSurface> sub = SubSurface::create(child.get(), m_surface.get());
    sub->setCommitBehavior(false);

    FakeFence fence;
    commitFenced(m_surface.get(), fence);
    auto childBuffer = std::make_shared<FencedBuffer>();
    child->attach(childBuffer, base::Point());
    child->commit();
    EXPECT_EQ(nullptr, child->buffer());

    sub.reset();
    ASSERT_TRUE(waitFor([&] {
        return child->buffer() == childBuffer;
    }));
    EXPECT_EQ(1u, m_surface->heldCommitCount());
}

TEST_F(CommitReadinessTest, DestroyingTheSurfaceSettlesItsHeldCommits)
{
    FakeFence fence;
    auto release = std::make_shared<RecordingRelease>();
    m_surface->requestFrameCallback([this](std::optional<uint32_t> time) {
        m_fired.push_back(time);
    });
    m_surface->setBufferRelease(release);
    auto buffer = commitFenced(m_surface.get(), fence);
    ASSERT_EQ(1u, m_surface->heldCommitCount());

    m_surface.reset();
    ASSERT_EQ(1u, m_fired.size());
    EXPECT_EQ(std::nullopt, m_fired.front());
    EXPECT_EQ(1, release->signalCount);
    EXPECT_EQ(0u, buffer->attachCount());
    EXPECT_TRUE(buffer->isReleased());
}

TEST_F(CommitReadinessTest, AHeldBufferSurvivesItsWlBuffer)
{
    FakeFence fence;
    auto buffer = commitFenced(m_surface.get(), fence);
    const std::weak_ptr<FencedBuffer> weak = buffer;
    buffer.reset();
    EXPECT_FALSE(weak.expired());

    fence.signal();
    ASSERT_TRUE(waitFor([&] {
        return m_surface->heldCommitCount() == 0;
    }));
    EXPECT_TRUE(m_surface->hasContents());
}

TEST_F(CommitReadinessTest, AnAcquirePointIsWaitedForUntilItSignals)
{
    const ScopedFd node(::open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC));
    if (!node.isValid())
        GTEST_SKIP() << "No render node for DRM syncobj timelines";
    std::shared_ptr<render::DrmSyncobj> timeline = render::DrmSyncobj::create(node.get());
    if (!timeline || !timeline->signalEventFd(1).isValid())
        GTEST_SKIP() << "The render node cannot wait on timeline points";

    auto buffer = std::make_shared<FencedBuffer>();
    m_surface->attach(buffer, base::Point());
    m_surface->setAcquirePoint(timeline, 1);
    m_surface->commit();
    EXPECT_EQ(nullptr, m_surface->buffer());
    EXPECT_EQ(0, buffer->implicitFenceQueries);

    ASSERT_TRUE(timeline->signal(1, render::SyncFence()));
    ASSERT_TRUE(waitFor([&] {
        return m_surface->buffer() == buffer;
    }));
}

} // namespace
