// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cerrno>
#include <fifo-v1-client-protocol.h>

#include "loop_test_util.h"
#include "presentation_wire_fixture.h"
#include "wayland/protocols/wl_subcompositor.h"
#include "wayland/protocols/wp_fifo.h"

namespace {

// Wire lifecycle tests: a real libwayland socketpair and SHM attachments.
// The fixture supplies one typed pacing route and manually settles the exact
// selected latching opportunity. Native clock proof and real KMS acceptance
// are separately exercised through FifoPacingBridge in drm_output_test.
class FifoProtocolTest : public PresentationProtocolTest
{
protected:
    std::unique_ptr<wayland::FifoRegistry> fifoRegistry;
    wl_registry *extraRegistry = nullptr;
    wp_fifo_manager_v1 *fifoManager = nullptr;
    wp_fifo_v1 *fifo = nullptr;
    wp_fifo_v1 *otherFifo = nullptr;
    wl_subcompositor *subcompositor = nullptr;
    wl_surface *child = nullptr;
    wl_subsurface *subsurface = nullptr;
    std::vector<wl_buffer *> extraBuffers;
    compositor::Surface *model = nullptr;
    uint32_t fifoName = 0, fifoVersion = 0;
    uint64_t nextLatch = 0;

    void SetUp() override
    {
        ASSERT_NO_FATAL_FAILURE(PresentationProtocolTest::SetUp());
        ASSERT_TRUE(wayland::createSubcompositorGlobal(server));
        compositor.setFifoPacingOutputs({{"left", {0, 0, 200, 200}, true}});
        fifoRegistry = std::make_unique<wayland::FifoRegistry>(server, compositor);
        extraRegistry = wl_display_get_registry(client);
        static const wl_registry_listener listener = {
            [](void *data, wl_registry *r, uint32_t name, const char *iface, uint32_t version) {
                auto &self = *static_cast<FifoProtocolTest *>(data);
                if (!std::strcmp(iface, "wp_fifo_manager_v1")) {
                    self.fifoName = name;
                    self.fifoVersion = version;
                } else if (!std::strcmp(iface, "wl_subcompositor")) {
                    self.subcompositor = static_cast<wl_subcompositor *>(wl_registry_bind(
                            r, name, &wl_subcompositor_interface, 1));
                }
            },
            [](void *, wl_registry *, uint32_t) {}};
        wl_registry_add_listener(extraRegistry, &listener, this);
        ASSERT_GE(roundtrip(), 0);
        ASSERT_EQ(fifoVersion, 1u);
        ASSERT_NE(fifoName, 0u);
        ASSERT_TRUE(subcompositor);
        rebindManager();
        ASSERT_EQ(compositor.surfaces().size(), 1u);
        model = compositor.surfaces().front();
        // The base fixture supplies the first real wire attachment and role
        // placement, but deliberately leaves it uncommitted.
        commit(surface);
        ASSERT_TRUE(model->buffer());
        ASSERT_TRUE(model->updateTexture(renderer));
        ASSERT_EQ(compositor.fifoPacerFor(model), std::optional<std::string>("left"));
        ASSERT_FALSE(compositor.hasFifoBarriers());
    }

    void rebindManager()
    {
        ASSERT_NE(fifoName, 0u);
        ASSERT_FALSE(fifoManager);
        fifoManager = static_cast<wp_fifo_manager_v1 *>(wl_registry_bind(
                extraRegistry, fifoName, &wp_fifo_manager_v1_interface, 1));
        ASSERT_TRUE(fifoManager);
        ASSERT_GE(roundtrip(), 0);
    }

    void createFifo(wl_surface *target)
    {
        ASSERT_FALSE(fifo);
        fifo = wp_fifo_manager_v1_get_fifo(fifoManager, target);
        ASSERT_TRUE(fifo);
        ASSERT_GE(roundtrip(), 0);
    }

    void destroyFifo()
    {
        ASSERT_TRUE(fifo);
        wp_fifo_v1_destroy(fifo);
        fifo = nullptr;
        ASSERT_GE(roundtrip(), 0);
    }

    void commit(wl_surface *target)
    {
        wl_surface_commit(target);
        ASSERT_GE(roundtrip(), 0);
    }

    wl_buffer *makeShmBuffer()
    {
        const int fd = testsupport::makeMemfd(4096);
        if (fd < 0) {
            ADD_FAILURE() << "Cannot allocate SHM fixture";
            return nullptr;
        }
        auto *pool = wl_shm_create_pool(shm, fd, 4096);
        close(fd);
        auto *result = wl_shm_pool_create_buffer(pool, 0, 16, 16, 64, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
        extraBuffers.push_back(result);
        return result;
    }

    wayland::BufferRef storage(wl_buffer *wireBuffer)
    {
        const auto id = wl_proxy_get_id(reinterpret_cast<wl_proxy *>(wireBuffer));
        return wayland::bufferFromResource(wl_client_get_object(serverClient, id));
    }

    void attach(wl_surface *target, wl_buffer *attachment)
    {
        ASSERT_TRUE(attachment);
        wl_surface_attach(target, attachment, 0, 0);
        wl_surface_damage_buffer(target, 0, 0, 16, 16);
    }

    void latch(compositor::Compositor::FifoOpportunityKind kind =
               compositor::Compositor::FifoOpportunityKind::Idle)
    {
        const auto generation = ++nextLatch;
        auto ticket = compositor.captureFifoOpportunity("left", generation, kind);
        ASSERT_FALSE(ticket.empty());
        compositor.completeFifoOpportunity(ticket, "left", generation, true);
    }

    void expectProtocolError(const wl_interface &expected, uint32_t code, uint32_t objectId)
    {
        ASSERT_LT(roundtrip(), 0);
        EXPECT_EQ(wl_display_get_error(client), EPROTO);
        const wl_interface *iface = nullptr;
        uint32_t id = 0;
        EXPECT_EQ(wl_display_get_protocol_error(client, &iface, &id), code);
        ASSERT_TRUE(iface);
        EXPECT_STREQ(iface->name, expected.name);
        EXPECT_EQ(id, objectId);
    }

    void TearDown() override
    {
        if (otherFifo)
            wp_fifo_v1_destroy(otherFifo);
        if (fifo)
            wp_fifo_v1_destroy(fifo);
        if (subsurface)
            wl_subsurface_destroy(subsurface);
        if (child)
            wl_surface_destroy(child);
        for (auto *extra : extraBuffers)
            if (extra)
                wl_buffer_destroy(extra);
        if (fifoManager)
            wp_fifo_manager_v1_destroy(fifoManager);
        if (subcompositor)
            wl_subcompositor_destroy(subcompositor);
        if (extraRegistry)
            wl_registry_destroy(extraRegistry);
        // On fatal-error paths the base fixture disconnects the client, but
        // the server registry must always die while its wl_display is alive.
        fifoRegistry.reset();
        PresentationProtocolTest::TearDown();
    }
};

TEST_F(FifoProtocolTest, DestroyingManagerDoesNotDestroyChildOrItsCommits)
{
    ASSERT_NO_FATAL_FAILURE(createFifo(surface));
    auto first = model->buffer();
    wp_fifo_manager_v1_destroy(fifoManager);
    fifoManager = nullptr;
    wp_fifo_v1_set_barrier(fifo);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_FALSE(compositor.hasFifoBarriers()); // state is double-buffered
    commit(surface);
    ASSERT_TRUE(compositor.hasFifoBarriers());
    ASSERT_TRUE(compositor.needsFifoOpportunity("left"));
    auto *next = makeShmBuffer();
    ASSERT_TRUE(next);
    attach(surface, next);
    wp_fifo_v1_wait_barrier(fifo);
    commit(surface);
    auto second = storage(next);
    ASSERT_TRUE(second);
    ASSERT_NE(first, second);
    ASSERT_EQ(model->heldCommitCount(), 1u);
    EXPECT_EQ(model->buffer(), first);
    ASSERT_NO_FATAL_FAILURE(latch());
    ASSERT_TRUE(test::runUntil([&] { return model->heldCommitCount() == 0; }));
    EXPECT_EQ(model->buffer(), second);
    EXPECT_FALSE(compositor.hasFifoBarriers());
    ASSERT_GE(roundtrip(), 0);
}

TEST_F(FifoProtocolTest, DuplicatePerSurfaceIsFatalEvenAcrossManagers)
{
    ASSERT_NO_FATAL_FAILURE(createFifo(surface));
    wp_fifo_manager_v1_destroy(fifoManager);
    fifoManager = nullptr;
    ASSERT_NO_FATAL_FAILURE(rebindManager());
    const uint32_t objectId = wl_proxy_get_id(reinterpret_cast<wl_proxy *>(fifoManager));
    otherFifo = wp_fifo_manager_v1_get_fifo(fifoManager, surface);
    ASSERT_TRUE(otherFifo);
    expectProtocolError(wp_fifo_manager_v1_interface, WP_FIFO_MANAGER_V1_ERROR_ALREADY_EXISTS,
                        objectId);
}

TEST_F(FifoProtocolTest, SetAfterSurfaceDestroyIsFatalOnOldChild)
{
    ASSERT_NO_FATAL_FAILURE(createFifo(surface));
    const uint32_t oldId = wl_proxy_get_id(reinterpret_cast<wl_proxy *>(fifo));
    wl_surface_destroy(surface);
    surface = nullptr;
    ASSERT_GE(roundtrip(), 0);
    ASSERT_TRUE(compositor.surfaces().empty());
    // A newly allocated surface/child cannot make the old child valid again.
    surface = wl_compositor_create_surface(factory);
    otherFifo = wp_fifo_manager_v1_get_fifo(fifoManager, surface);
    ASSERT_TRUE(otherFifo);
    ASSERT_GE(roundtrip(), 0);
    wp_fifo_v1_set_barrier(fifo);
    expectProtocolError(wp_fifo_v1_interface, WP_FIFO_V1_ERROR_SURFACE_DESTROYED, oldId);
}

TEST_F(FifoProtocolTest, WaitAfterSurfaceDestroyIsFatalOnOldChild)
{
    ASSERT_NO_FATAL_FAILURE(createFifo(surface));
    const uint32_t oldId = wl_proxy_get_id(reinterpret_cast<wl_proxy *>(fifo));
    wl_surface_destroy(surface);
    surface = nullptr;
    ASSERT_GE(roundtrip(), 0);
    ASSERT_TRUE(compositor.surfaces().empty());
    wp_fifo_v1_wait_barrier(fifo);
    expectProtocolError(wp_fifo_v1_interface, WP_FIFO_V1_ERROR_SURFACE_DESTROYED, oldId);
}

TEST_F(FifoProtocolTest, DestroyAfterSurfaceDestroyIsLegal)
{
    ASSERT_NO_FATAL_FAILURE(createFifo(surface));
    wl_surface_destroy(surface);
    surface = nullptr;
    ASSERT_GE(roundtrip(), 0);
    ASSERT_TRUE(compositor.surfaces().empty());
    ASSERT_NO_FATAL_FAILURE(destroyFifo());
    EXPECT_EQ(wl_display_get_error(client), 0);
}

TEST_F(FifoProtocolTest, DestroyRecreatePreservesUncommittedSetAndWait)
{
    ASSERT_NO_FATAL_FAILURE(createFifo(surface));
    auto first = model->buffer();
    wp_fifo_v1_set_barrier(fifo);
    ASSERT_NO_FATAL_FAILURE(destroyFifo());
    EXPECT_FALSE(compositor.hasFifoBarriers());
    ASSERT_NO_FATAL_FAILURE(createFifo(surface)); // pending set still belongs to surface
    commit(surface);
    ASSERT_TRUE(compositor.needsFifoOpportunity("left"));
    auto *next = makeShmBuffer();
    ASSERT_TRUE(next);
    attach(surface, next);
    wp_fifo_v1_wait_barrier(fifo);
    ASSERT_NO_FATAL_FAILURE(destroyFifo()); // preserve pending wait and active barrier
    EXPECT_EQ(model->heldCommitCount(), 0u);
    EXPECT_EQ(model->buffer(), first);
    ASSERT_NO_FATAL_FAILURE(createFifo(surface));
    commit(surface);
    auto second = storage(next);
    ASSERT_TRUE(second);
    ASSERT_NE(first, second);
    EXPECT_EQ(model->buffer(), first);
    ASSERT_EQ(model->heldCommitCount(), 1u);
    ASSERT_NO_FATAL_FAILURE(latch());
    ASSERT_TRUE(test::runUntil([&] { return model->heldCommitCount() == 0; }));
    EXPECT_EQ(model->buffer(), second);
}

TEST_F(FifoProtocolTest, DestroyRecreatePreservesCommittedBarrierAndAlreadyHeldUpdate)
{
    ASSERT_NO_FATAL_FAILURE(createFifo(surface));
    wp_fifo_v1_set_barrier(fifo);
    commit(surface);
    ASSERT_TRUE(compositor.hasFifoBarriers());
    auto first = model->buffer();
    auto *next = makeShmBuffer();
    ASSERT_TRUE(next);
    attach(surface, next);
    wp_fifo_v1_wait_barrier(fifo);
    commit(surface);
    auto second = storage(next);
    ASSERT_TRUE(second);
    ASSERT_NE(first, second);
    ASSERT_EQ(model->heldCommitCount(), 1u);
    ASSERT_NO_FATAL_FAILURE(destroyFifo());
    EXPECT_EQ(model->buffer(), first);
    ASSERT_EQ(model->heldCommitCount(), 1u);
    ASSERT_TRUE(compositor.needsFifoOpportunity("left"));
    ASSERT_NO_FATAL_FAILURE(createFifo(surface));
    EXPECT_EQ(model->buffer(), first);
    ASSERT_EQ(model->heldCommitCount(), 1u);
    ASSERT_NO_FATAL_FAILURE(latch());
    ASSERT_TRUE(test::runUntil([&] { return model->heldCommitCount() == 0; }));
    EXPECT_EQ(model->buffer(), second);
    EXPECT_FALSE(compositor.hasFifoBarriers());
}

TEST_F(FifoProtocolTest, SynchronizedSubsurfaceIgnoresWaitButStillAppliesWithParent)
{
    child = wl_compositor_create_surface(factory);
    subsurface = wl_subcompositor_get_subsurface(subcompositor, child, surface);
    ASSERT_NO_FATAL_FAILURE(createFifo(child));
    ASSERT_EQ(compositor.surfaces().size(), 2u);
    auto *childModel = compositor.surfaces().back();
    auto *a = makeShmBuffer();
    ASSERT_TRUE(a);
    attach(child, a);
    wp_fifo_v1_set_barrier(fifo);
    commit(child);
    // Synchronized children cache their commits, including the set request.
    EXPECT_FALSE(childModel->buffer());
    EXPECT_FALSE(compositor.hasFifoBarriers());
    commit(surface);
    auto first = storage(a);
    ASSERT_TRUE(first);
    ASSERT_EQ(childModel->buffer(), first);
    ASSERT_TRUE(childModel->updateTexture(renderer));
    ASSERT_EQ(compositor.fifoPacerFor(childModel), std::optional<std::string>("left"));
    ASSERT_TRUE(compositor.needsFifoOpportunity("left"));
    auto *b = makeShmBuffer();
    ASSERT_TRUE(b);
    attach(child, b);
    wp_fifo_v1_wait_barrier(fifo);
    commit(child);
    auto second = storage(b);
    ASSERT_TRUE(second);
    ASSERT_NE(first, second);
    // Wait is ignored in synchronized mode, not reported as a held commit.
    EXPECT_EQ(childModel->heldCommitCount(), 0u);
    EXPECT_EQ(childModel->buffer(), first);
    commit(surface);
    EXPECT_EQ(childModel->heldCommitCount(), 0u);
    EXPECT_EQ(childModel->buffer(), second);
    EXPECT_TRUE(compositor.hasFifoBarriers()); // no fake latch occurred
}

TEST_F(FifoProtocolTest, SameCommitWaitAndSetNeedsTheNextDistinctLatch)
{
    ASSERT_NO_FATAL_FAILURE(createFifo(surface));
    auto first = model->buffer();
    wp_fifo_v1_set_barrier(fifo);
    commit(surface);
    ASSERT_TRUE(compositor.needsFifoOpportunity("left"));
    auto *b = makeShmBuffer();
    auto *c = makeShmBuffer();
    ASSERT_TRUE(b && c);
    attach(surface, b);
    wp_fifo_v1_wait_barrier(fifo);
    wp_fifo_v1_set_barrier(fifo);
    commit(surface);
    attach(surface, c);
    wp_fifo_v1_wait_barrier(fifo);
    commit(surface);
    const auto second = storage(b), third = storage(c);
    ASSERT_TRUE(first && second && third);
    ASSERT_NE(first, second);
    ASSERT_NE(second, third);
    ASSERT_EQ(model->heldCommitCount(), 2u);
    EXPECT_EQ(model->buffer(), first);
    // The first latch clears A's barrier, making B ready to set its own.
    // It cannot simultaneously clear the newly applied barrier for C.
    ASSERT_NO_FATAL_FAILURE(latch());
    EXPECT_EQ(model->heldCommitCount(), 2u); // draining stays outside the latch callback
    ASSERT_TRUE(test::runUntil([&] { return model->buffer() == second; }));
    ASSERT_EQ(model->heldCommitCount(), 1u);
    ASSERT_TRUE(compositor.needsFifoOpportunity("left"));
    ASSERT_TRUE(model->updateTexture(renderer));
    ASSERT_NO_FATAL_FAILURE(latch(compositor::Compositor::FifoOpportunityKind::Image));
    ASSERT_TRUE(test::runUntil([&] { return model->heldCommitCount() == 0; }));
    EXPECT_EQ(model->buffer(), third);
    EXPECT_FALSE(compositor.hasFifoBarriers());
}

TEST_F(FifoProtocolTest, FifoHeldResourceLimitReportsNoMemoryWithoutReplacingAppliedHead)
{
    ASSERT_NO_FATAL_FAILURE(createFifo(surface));
    const auto first = model->buffer();
    wp_fifo_v1_set_barrier(fifo);
    commit(surface);
    auto *b = makeShmBuffer();
    auto *overflow = makeShmBuffer();
    ASSERT_TRUE(b && overflow);
    attach(surface, b);
    wp_fifo_v1_wait_barrier(fifo);
    commit(surface);
    ASSERT_EQ(model->heldCommitCount(), 1u);
    for (size_t i = 1; i < compositor::Surface::kMaxFifoHeldCommits; ++i) {
        wp_fifo_v1_wait_barrier(fifo);
        wl_surface_commit(surface);
    }
    ASSERT_GE(roundtrip(), 0);
    ASSERT_EQ(model->heldCommitCount(), compositor::Surface::kMaxFifoHeldCommits);
    ASSERT_EQ(model->buffer(), first);
    ASSERT_TRUE(compositor.needsFifoOpportunity("left"));

    // libwayland may immediately destroy a fatal-error client. Observe the
    // actual selected head at the early client-destroy signal, before its
    // resources are torn down; never dereference a dead surface afterwards.
    const auto alive = model->lifetimeToken();
    struct Observation {
        wl_listener listener {};
        const std::shared_ptr<compositor::Surface *> *alive = nullptr;
        const compositor::Buffer *head = nullptr;
        size_t held = 0;
        bool observed = false;
    } observation;
    observation.alive = &alive;
    observation.listener.notify = [](wl_listener *listener, void *) {
        auto &o = *reinterpret_cast<Observation *>(listener);
        if (auto *target = **o.alive) {
            o.head = target->buffer().get();
            o.held = target->heldCommitCount();
            o.observed = true;
        }
        wl_list_remove(&listener->link);
        wl_list_init(&listener->link);
    };
    wl_client_add_destroy_listener(serverClient, &observation.listener);
    attach(surface, overflow);
    wp_fifo_v1_wait_barrier(fifo);
    wl_surface_commit(surface);
    const int result = roundtrip();
    // A fatal error can have been delivered before disconnection; capture the
    // unchanged state while the surface still exists in that case.
    if (auto *target = *alive; target && !observation.observed) {
        observation.head = target->buffer().get();
        observation.held = target->heldCommitCount();
        observation.observed = true;
    }
    // Unlink even if the client is unexpectedly still alive; no stack
    // listener may outlive its test. A fired listener already self-unlinked.
    wl_list_remove(&observation.listener.link);
    EXPECT_LT(result, 0);
    // wl_display.error(no_memory) is exposed as ENOMEM, not a FIFO-specific
    // protocol error or a silent successful commit.
    EXPECT_EQ(wl_display_get_error(client), ENOMEM);
    EXPECT_TRUE(observation.observed);
    EXPECT_EQ(observation.head, first.get());
    EXPECT_EQ(observation.held, compositor::Surface::kMaxFifoHeldCommits);
}

TEST_F(FifoProtocolTest, FifoLatchDoesNotManufacturePresentationFeedback)
{
    ASSERT_NO_FATAL_FAILURE(createFifo(surface));
    auto &feedback = request();
    wp_fifo_v1_set_barrier(fifo);
    commit(surface);
    ASSERT_TRUE(compositor.hasFifoBarriers());
    ASSERT_EQ(serverFeedbackCount(), 1u);
    auto *next = makeShmBuffer();
    ASSERT_TRUE(next);
    attach(surface, next);
    wp_fifo_v1_wait_barrier(fifo);
    commit(surface);
    auto second = storage(next);
    ASSERT_TRUE(second);
    ASSERT_EQ(model->heldCommitCount(), 1u);
    // Same real renderer/presentation tracker as the ordinary wire fixture.
    // It collects the feedback for A, but presentation completion is not
    // performed by the FIFO latch or by forwarding B's readiness.
    submit(1);
    ASSERT_NO_FATAL_FAILURE(latch(compositor::Compositor::FifoOpportunityKind::Image));
    ASSERT_TRUE(test::runUntil([&] { return model->heldCommitCount() == 0; }));
    ASSERT_EQ(model->buffer(), second);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(feedback.events.empty());
    EXPECT_EQ(serverFeedbackCount(), 1u);
    complete(1, 43);
    EXPECT_EQ(feedback.events, (std::vector<char>{'p'}));
    EXPECT_EQ(feedback.seqLo, 43u);
    EXPECT_EQ(serverFeedbackCount(), 0u);
    EXPECT_FALSE(tracker.complete(1, 555, 1, 999, true, 60, output.presentation));
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(feedback.events, (std::vector<char>{'p'}));
}

} // namespace
