// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cerrno>
#include <commit-timing-v1-client-protocol.h>
#include <limits>
#include <sys/timerfd.h>
#include <time.h>

#include "compositor/commit_timing.h"
#include "loop_test_util.h"
#include "presentation_wire_fixture.h"
#include "wayland/protocols/wl_subcompositor.h"
#include "wayland/protocols/wp_commit_timing.h"
#include "wayland/server.h"
#include "wayland/server_util.h"

namespace {

using namespace std::chrono_literals;

// Real Wayland transport, real SHM storage and CLOCK_MONOTONIC deadlines.
// The ordinary presentation fixture supplies wp_presentation with that clock.
// No DRM or predicted refresh timestamp is necessary to exercise readiness.
class CommitTimingProtocolTest : public PresentationProtocolTest
{
protected:
    std::unique_ptr<wayland::CommitTimingRegistry> timingRegistry;
    wl_registry *extraRegistry = nullptr;
    wp_commit_timing_manager_v1 *timingManager = nullptr;
    wp_commit_timer_v1 *timer = nullptr;
    wp_commit_timer_v1 *otherTimer = nullptr;
    wl_subcompositor *subcompositor = nullptr;
    wl_surface *child = nullptr;
    wl_subsurface *subsurface = nullptr;
    std::vector<wl_buffer *> extraBuffers;
    compositor::Surface *model = nullptr;
    uint32_t timingName = 0, timingVersion = 0;

    static std::chrono::nanoseconds monotonicNow()
    {
        timespec time {};
        if (clock_gettime(CLOCK_MONOTONIC, &time) != 0) {
            ADD_FAILURE() << "CLOCK_MONOTONIC is unavailable";
            return 0ns;
        }
        return std::chrono::seconds(time.tv_sec) + std::chrono::nanoseconds(time.tv_nsec);
    }

    void SetUp() override
    {
        ASSERT_NO_FATAL_FAILURE(PresentationProtocolTest::SetUp());
        ASSERT_EQ(clockId, uint32_t(CLOCK_MONOTONIC));
        ASSERT_TRUE(wayland::createSubcompositorGlobal(server));
        timingRegistry = std::make_unique<wayland::CommitTimingRegistry>(server, compositor, true);
        ASSERT_TRUE(timingRegistry->available());
        extraRegistry = wl_display_get_registry(client);
        static const wl_registry_listener listener = {
            [](void *data, wl_registry *r, uint32_t name, const char *iface, uint32_t version) {
                auto &self = *static_cast<CommitTimingProtocolTest *>(data);
                if (!std::strcmp(iface, "wp_commit_timing_manager_v1")) {
                    self.timingName = name;
                    self.timingVersion = version;
                } else if (!std::strcmp(iface, "wl_subcompositor")) {
                    self.subcompositor = static_cast<wl_subcompositor *>(wl_registry_bind(
                            r, name, &wl_subcompositor_interface, 1));
                }
            },
            [](void *, wl_registry *, uint32_t) {}};
        wl_registry_add_listener(extraRegistry, &listener, this);
        ASSERT_GE(roundtrip(), 0);
        ASSERT_EQ(timingVersion, 1u);
        ASSERT_NE(timingName, 0u);
        ASSERT_TRUE(subcompositor);
        ASSERT_NO_FATAL_FAILURE(rebindManager());
        ASSERT_EQ(compositor.surfaces().size(), 1u);
        model = compositor.surfaces().front();
        ASSERT_NO_FATAL_FAILURE(commit(surface)); // base's initial SHM attachment
        ASSERT_TRUE(model->buffer());
        ASSERT_TRUE(model->updateTexture(renderer));
        ASSERT_EQ(model->heldCommitCount(), 0u);
    }

    void rebindManager()
    {
        ASSERT_NE(timingName, 0u);
        ASSERT_FALSE(timingManager);
        timingManager = static_cast<wp_commit_timing_manager_v1 *>(wl_registry_bind(
                extraRegistry, timingName, &wp_commit_timing_manager_v1_interface, 1));
        ASSERT_TRUE(timingManager);
        ASSERT_GE(roundtrip(), 0);
    }

    void createTimer(wl_surface *target)
    {
        ASSERT_FALSE(timer);
        timer = wp_commit_timing_manager_v1_get_timer(timingManager, target);
        ASSERT_TRUE(timer);
        ASSERT_GE(roundtrip(), 0);
    }

    void destroyTimer()
    {
        ASSERT_TRUE(timer);
        wp_commit_timer_v1_destroy(timer);
        timer = nullptr;
        ASSERT_GE(roundtrip(), 0);
    }

    void timestamp(std::chrono::nanoseconds target)
    {
        ASSERT_TRUE(timer);
        ASSERT_GE(target.count(), 0);
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(target);
        const uint64_t sec = uint64_t(seconds.count());
        wp_commit_timer_v1_set_timestamp(timer, uint32_t(sec >> 32), uint32_t(sec),
                                         uint32_t((target - seconds).count()));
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
        if (otherTimer)
            wp_commit_timer_v1_destroy(otherTimer);
        if (timer)
            wp_commit_timer_v1_destroy(timer);
        if (subsurface)
            wl_subsurface_destroy(subsurface);
        if (child)
            wl_surface_destroy(child);
        for (auto *extra : extraBuffers)
            if (extra)
                wl_buffer_destroy(extra);
        if (timingManager)
            wp_commit_timing_manager_v1_destroy(timingManager);
        if (subcompositor)
            wl_subcompositor_destroy(subcompositor);
        if (extraRegistry)
            wl_registry_destroy(extraRegistry);
        // The registry owns the global, not pending/held surface constraints.
        timingRegistry.reset();
        PresentationProtocolTest::TearDown();
    }
};

TEST_F(CommitTimingProtocolTest, ManagerDestroyLeavesChildAndRealDeadlineIntact)
{
    ASSERT_NO_FATAL_FAILURE(createTimer(surface));
    auto first = model->buffer();
    auto *next = makeShmBuffer();
    ASSERT_TRUE(next);
    wp_commit_timing_manager_v1_destroy(timingManager);
    timingManager = nullptr;
    const auto deadline = monotonicNow() + 800ms;
    timestamp(deadline);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(model->heldCommitCount(), 0u); // Timestamp is pending until commit.
    attach(surface, next);
    ASSERT_NO_FATAL_FAILURE(commit(surface));
    const auto second = storage(next);
    ASSERT_TRUE(second);
    ASSERT_NE(first, second);
    ASSERT_LT(monotonicNow(), deadline);
    EXPECT_EQ(model->buffer(), first);
    ASSERT_EQ(model->heldCommitCount(), 1u);
    ASSERT_TRUE(test::runUntil([&] { return model->buffer() == second; }, 3s));
    EXPECT_GE(monotonicNow(), deadline);
    EXPECT_EQ(model->heldCommitCount(), 0u);
    ASSERT_GE(roundtrip(), 0);
}

TEST_F(CommitTimingProtocolTest, DuplicateTimerIsFatalEvenAcrossManagerBindings)
{
    ASSERT_NO_FATAL_FAILURE(createTimer(surface));
    wp_commit_timing_manager_v1_destroy(timingManager);
    timingManager = nullptr;
    ASSERT_NO_FATAL_FAILURE(rebindManager());
    const uint32_t id = wl_proxy_get_id(reinterpret_cast<wl_proxy *>(timingManager));
    otherTimer = wp_commit_timing_manager_v1_get_timer(timingManager, surface);
    ASSERT_TRUE(otherTimer);
    expectProtocolError(wp_commit_timing_manager_v1_interface,
                        WP_COMMIT_TIMING_MANAGER_V1_ERROR_COMMIT_TIMER_EXISTS, id);
}

TEST_F(CommitTimingProtocolTest, InvalidNanosecondsAreFatal)
{
    ASSERT_NO_FATAL_FAILURE(createTimer(surface));
    const uint32_t id = wl_proxy_get_id(reinterpret_cast<wl_proxy *>(timer));
    wp_commit_timer_v1_set_timestamp(timer, 0, 0, 1000000000u);
    expectProtocolError(wp_commit_timer_v1_interface, WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP, id);
}

TEST_F(CommitTimingProtocolTest, DuplicatePendingTimestampIsFatal)
{
    ASSERT_NO_FATAL_FAILURE(createTimer(surface));
    const uint32_t id = wl_proxy_get_id(reinterpret_cast<wl_proxy *>(timer));
    timestamp(0ns);
    ASSERT_GE(roundtrip(), 0);
    // Even an already elapsed pending timestamp counts until the next commit.
    timestamp(monotonicNow() + 1s);
    expectProtocolError(wp_commit_timer_v1_interface, WP_COMMIT_TIMER_V1_ERROR_TIMESTAMP_EXISTS, id);
}

TEST_F(CommitTimingProtocolTest, DestroyRecreateDoesNotErasePendingTimestampExclusivity)
{
    ASSERT_NO_FATAL_FAILURE(createTimer(surface));
    timestamp(monotonicNow() + 1s);
    ASSERT_NO_FATAL_FAILURE(destroyTimer());
    ASSERT_NO_FATAL_FAILURE(createTimer(surface));
    const uint32_t id = wl_proxy_get_id(reinterpret_cast<wl_proxy *>(timer));
    timestamp(0ns);
    expectProtocolError(wp_commit_timer_v1_interface, WP_COMMIT_TIMER_V1_ERROR_TIMESTAMP_EXISTS, id);
}

TEST_F(CommitTimingProtocolTest, TimestampAfterSurfaceDestroyIsFatalOnOldTimer)
{
    ASSERT_NO_FATAL_FAILURE(createTimer(surface));
    const uint32_t id = wl_proxy_get_id(reinterpret_cast<wl_proxy *>(timer));
    wl_surface_destroy(surface);
    surface = nullptr;
    ASSERT_GE(roundtrip(), 0);
    ASSERT_TRUE(compositor.surfaces().empty());
    // Reuse cannot make the old lifetime token refer to a new surface.
    surface = wl_compositor_create_surface(factory);
    otherTimer = wp_commit_timing_manager_v1_get_timer(timingManager, surface);
    ASSERT_TRUE(otherTimer);
    ASSERT_GE(roundtrip(), 0);
    timestamp(0ns);
    expectProtocolError(wp_commit_timer_v1_interface, WP_COMMIT_TIMER_V1_ERROR_SURFACE_DESTROYED, id);
}

TEST_F(CommitTimingProtocolTest, DestroyAfterSurfaceDestroyRemainsLegal)
{
    ASSERT_NO_FATAL_FAILURE(createTimer(surface));
    wl_surface_destroy(surface);
    surface = nullptr;
    ASSERT_GE(roundtrip(), 0);
    ASSERT_TRUE(compositor.surfaces().empty());
    ASSERT_NO_FATAL_FAILURE(destroyTimer());
    EXPECT_EQ(wl_display_get_error(client), 0);
}

TEST_F(CommitTimingProtocolTest, CommitConsumesPendingTimestampEvenWhileWaitingAndRecreatePreservesIt)
{
    ASSERT_NO_FATAL_FAILURE(createTimer(surface));
    const auto initial = model->buffer();
    auto *b = makeShmBuffer();
    auto *c = makeShmBuffer();
    ASSERT_TRUE(b && c);
    const auto firstDeadline = monotonicNow() + 1s;
    const auto secondDeadline = firstDeadline + 1200ms;
    timestamp(firstDeadline);
    ASSERT_NO_FATAL_FAILURE(destroyTimer()); // pending timestamp survives
    ASSERT_NO_FATAL_FAILURE(createTimer(surface));
    attach(surface, b);
    ASSERT_NO_FATAL_FAILURE(commit(surface));
    ASSERT_EQ(model->heldCommitCount(), 1u);
    EXPECT_EQ(model->buffer(), initial);
    // A new timestamp is legal now, even though the first commit did not run.
    timestamp(secondDeadline);
    attach(surface, c);
    ASSERT_NO_FATAL_FAILURE(commit(surface));
    const auto first = storage(b), second = storage(c);
    ASSERT_TRUE(first && second);
    ASSERT_NE(first, second);
    ASSERT_EQ(model->heldCommitCount(), 2u);
    ASSERT_NO_FATAL_FAILURE(destroyTimer()); // committed constraints survive
    ASSERT_NO_FATAL_FAILURE(createTimer(surface));
    ASSERT_LT(monotonicNow(), firstDeadline);
    EXPECT_EQ(model->buffer(), initial);
    ASSERT_TRUE(test::runUntil([&] { return model->buffer() == first; }, 3s));
    EXPECT_GE(monotonicNow(), firstDeadline);
    ASSERT_LT(monotonicNow(), secondDeadline);
    EXPECT_EQ(model->heldCommitCount(), 1u);
    ASSERT_TRUE(test::runUntil([&] { return model->buffer() == second; }, 3s));
    EXPECT_GE(monotonicNow(), secondDeadline);
    EXPECT_EQ(model->heldCommitCount(), 0u);
}

TEST_F(CommitTimingProtocolTest, PastTimestampAppliesImmediatelyAndDoesNotPersist)
{
    ASSERT_NO_FATAL_FAILURE(createTimer(surface));
    auto *b = makeShmBuffer();
    auto *c = makeShmBuffer();
    ASSERT_TRUE(b && c);
    timestamp(0ns);
    attach(surface, b);
    ASSERT_NO_FATAL_FAILURE(commit(surface));
    const auto first = storage(b);
    ASSERT_TRUE(first);
    EXPECT_EQ(model->buffer(), first);
    EXPECT_EQ(model->heldCommitCount(), 0u);
    attach(surface, c);
    ASSERT_NO_FATAL_FAILURE(commit(surface));
    const auto second = storage(c);
    ASSERT_TRUE(second);
    EXPECT_EQ(model->buffer(), second);
    EXPECT_EQ(model->heldCommitCount(), 0u);
}

TEST_F(CommitTimingProtocolTest, HugeLegalTimestampHoldsLaterUntimedCommitUntilSurfaceDestruction)
{
    ASSERT_NO_FATAL_FAILURE(createTimer(surface));
    const auto initial = model->buffer();
    auto *b = makeShmBuffer();
    auto *c = makeShmBuffer();
    ASSERT_TRUE(b && c);
    // Only an out-of-range nanosecond field is invalid. A legal uint64
    // seconds value beyond the kernel timer range must never wrap to now.
    constexpr auto max = std::numeric_limits<uint32_t>::max();
    wp_commit_timer_v1_set_timestamp(timer, max, max, 999999999u);
    attach(surface, b);
    ASSERT_NO_FATAL_FAILURE(commit(surface));
    ASSERT_NO_FATAL_FAILURE(destroyTimer());
    attach(surface, c); // Untimed state cannot bypass the earlier timestamp.
    ASSERT_NO_FATAL_FAILURE(commit(surface));
    ASSERT_EQ(model->heldCommitCount(), 2u);
    EXPECT_EQ(model->buffer(), initial);
    test::runFor(30ms);
    EXPECT_EQ(model->buffer(), initial);
    EXPECT_EQ(model->heldCommitCount(), 2u);
    const auto alive = model->lifetimeToken();
    wl_surface_destroy(surface);
    surface = nullptr;
    ASSERT_GE(roundtrip(), 0);
    EXPECT_FALSE(*alive);
    EXPECT_TRUE(compositor.surfaces().empty());
    test::processPendingEvents(); // No stale timeout or dangling lifetime token.
}

TEST_F(CommitTimingProtocolTest, TimedQueueLimitRejectsLaterUntimedUpdateWithoutChangingHead)
{
    ASSERT_NO_FATAL_FAILURE(createTimer(surface));
    const auto initial = model->buffer();
    auto *b = makeShmBuffer();
    auto *overflow = makeShmBuffer();
    ASSERT_TRUE(b && overflow);
    constexpr auto max = std::numeric_limits<uint32_t>::max();
    wp_commit_timer_v1_set_timestamp(timer, max, max, 999999999u);
    attach(surface, b);
    ASSERT_NO_FATAL_FAILURE(commit(surface));
    ASSERT_EQ(model->heldCommitCount(), 1u);
    // Per-root timed queue limit from the admission policy. Untimed updates
    // still consume the queue budget while a timed update is waiting.
    constexpr size_t limit = 128;
    for (size_t i = 1; i < limit; ++i)
        wl_surface_commit(surface);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_EQ(model->heldCommitCount(), limit);
    ASSERT_EQ(model->buffer(), initial);

    // A fatal wl_display error may destroy the client immediately. Read its
    // still-live applied head at the early destruction signal, as in the
    // FIFO wire exhaustion fixture; never dereference a dead model later.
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
    wl_surface_commit(surface);
    const int result = roundtrip();
    if (auto *target = *alive; target && !observation.observed) {
        observation.head = target->buffer().get();
        observation.held = target->heldCommitCount();
        observation.observed = true;
    }
    wl_list_remove(&observation.listener.link);
    EXPECT_LT(result, 0);
    EXPECT_EQ(wl_display_get_error(client), ENOMEM); // wl_display.no_memory
    EXPECT_TRUE(observation.observed);
    EXPECT_EQ(observation.head, initial.get());
    EXPECT_EQ(observation.held, limit);
}

TEST_F(CommitTimingProtocolTest, SynchronizedChildTimestampBlocksParentApplicationUntilDue)
{
    const auto parentBefore = model->buffer();
    child = wl_compositor_create_surface(factory);
    subsurface = wl_subcompositor_get_subsurface(subcompositor, child, surface);
    ASSERT_NO_FATAL_FAILURE(createTimer(child));
    ASSERT_EQ(compositor.surfaces().size(), 2u);
    auto *childModel = compositor.surfaces().back();
    auto *a = makeShmBuffer();
    auto *b = makeShmBuffer();
    ASSERT_TRUE(a && b);
    const auto deadline = monotonicNow() + 800ms;
    timestamp(deadline);
    attach(child, a);
    ASSERT_NO_FATAL_FAILURE(commit(child)); // synchronized, but timing is binding
    const auto expectedChild = storage(a);
    ASSERT_TRUE(expectedChild);
    EXPECT_FALSE(childModel->buffer());
    attach(surface, b);
    ASSERT_NO_FATAL_FAILURE(commit(surface));
    const auto expectedParent = storage(b);
    ASSERT_TRUE(expectedParent);
    ASSERT_LT(monotonicNow(), deadline);
    EXPECT_EQ(model->buffer(), parentBefore);
    EXPECT_FALSE(childModel->buffer());
    EXPECT_EQ(childModel->heldCommitCount(), 1u);
    EXPECT_EQ(model->heldCommitCount(), 1u);
    ASSERT_TRUE(test::runUntil([&] {
        return childModel->buffer() == expectedChild && model->buffer() == expectedParent;
    }, 3s));
    EXPECT_GE(monotonicNow(), deadline);
    EXPECT_EQ(childModel->heldCommitCount(), 0u);
    EXPECT_EQ(model->heldCommitCount(), 0u);
}

TEST_F(CommitTimingProtocolTest, TimestampReadinessDoesNotManufacturePresentationFeedback)
{
    ASSERT_NO_FATAL_FAILURE(createTimer(surface));
    const auto initial = model->buffer();
    auto *next = makeShmBuffer();
    ASSERT_TRUE(next);
    auto &feedback = request();
    const auto deadline = monotonicNow() + 800ms;
    timestamp(deadline);
    attach(surface, next);
    ASSERT_NO_FATAL_FAILURE(commit(surface));
    const auto expected = storage(next);
    ASSERT_TRUE(expected);
    ASSERT_LT(monotonicNow(), deadline);
    ASSERT_EQ(model->heldCommitCount(), 1u);
    EXPECT_EQ(model->buffer(), initial);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(serverFeedbackCount(), 1u);
    // An ordinary submission of old content cannot present the held update.
    submit(1);
    complete(1);
    EXPECT_TRUE(feedback.events.empty());
    ASSERT_TRUE(test::runUntil([&] { return model->buffer() == expected; }, 3s));
    EXPECT_GE(monotonicNow(), deadline);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(feedback.events.empty()); // deadline readiness is not presentation
    EXPECT_EQ(serverFeedbackCount(), 1u);
    submit(2);
    // Supply an explicit fixture presentation result stamped in the advertised
    // clock domain, not a deadline-derived timestamp or a readiness callback.
    const auto observed = std::chrono::duration_cast<std::chrono::microseconds>(monotonicNow());
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(observed);
    ASSERT_TRUE(tracker.complete(2, uint32_t(seconds.count()),
                                 uint32_t((observed - seconds).count()), 43,
                                 true, 75, output.presentation));
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(feedback.events, (std::vector<char>{'p'}));
    EXPECT_EQ(feedback.seqLo, 43u);
    EXPECT_EQ(serverFeedbackCount(), 0u);
    EXPECT_FALSE(tracker.complete(2, 555, 1, 999, true, 60, output.presentation));
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(feedback.events, (std::vector<char>{'p'}));
}


// Use the actual Server's ClientTracker rather than a bare wl_display: only
// a tracked live client is entitled to the asynchronous implementation error.
class CommitTimingFailureWireTest : public testing::Test
{
protected:
    scene::Scene scene;
    compositor::Compositor compositor {scene.root()};
    wayland::Server server;
    std::unique_ptr<wayland::CommitTimingRegistry> registry;

    struct Connection {
        wl_display *display = nullptr;
        wl_client *serverClient = nullptr;
        wl_registry *watch = nullptr;
        wl_compositor *factory = nullptr;
        wp_commit_timing_manager_v1 *manager = nullptr;
        wp_commit_timer_v1 *timer = nullptr;
        wl_surface *surface = nullptr;
        uint32_t timingName = 0;
        unsigned announcements = 0, removals = 0;

        ~Connection()
        {
            if (timer)
                wp_commit_timer_v1_destroy(timer);
            if (surface)
                wl_surface_destroy(surface);
            if (manager)
                wp_commit_timing_manager_v1_destroy(manager);
            if (factory)
                wl_compositor_destroy(factory);
            if (watch)
                wl_registry_destroy(watch);
            if (display)
                wl_display_disconnect(display);
        }
    };
    std::unique_ptr<Connection> requester, observer;

    int roundtrip(Connection &connection)
    {
        std::atomic<bool> done = false;
        int result = -1;
        std::thread worker([&] {
            result = wl_display_roundtrip(connection.display);
            done = true;
        });
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (!done && std::chrono::steady_clock::now() < deadline) {
            server.dispatch(1ms);
            server.flush();
        }
        if (!done)
            shutdown(wl_display_get_fd(connection.display), SHUT_RDWR);
        worker.join();
        return result;
    }

    void connect(std::unique_ptr<Connection> &out)
    {
        out = std::make_unique<Connection>();
        int sockets[2];
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets), 0);
        out->serverClient = wl_client_create(server.display(), sockets[0]);
        ASSERT_TRUE(out->serverClient);
        out->display = wl_display_connect_to_fd(sockets[1]);
        ASSERT_TRUE(out->display);
        ASSERT_FALSE(server.isClientDestroyed(out->serverClient));
        ASSERT_FALSE(wayland::isClientDestroyed(out->serverClient));
        out->watch = wl_display_get_registry(out->display);
        static const wl_registry_listener listener = {
            [](void *data, wl_registry *r, uint32_t name, const char *iface, uint32_t version) {
                auto &c = *static_cast<Connection *>(data);
                if (!strcmp(iface, "wl_compositor"))
                    c.factory = static_cast<wl_compositor *>(wl_registry_bind(
                            r, name, &wl_compositor_interface, 4));
                else if (!strcmp(iface, "wp_commit_timing_manager_v1")) {
                    c.timingName = name;
                    ++c.announcements;
                    EXPECT_EQ(version, 1u);
                }
            },
            [](void *data, wl_registry *, uint32_t name) {
                auto &c = *static_cast<Connection *>(data);
                if (name == c.timingName)
                    ++c.removals;
            }};
        ASSERT_EQ(wl_registry_add_listener(out->watch, &listener, out.get()), 0);
        ASSERT_GE(roundtrip(*out), 0);
    }

    void SetUp() override
    {
        ASSERT_TRUE(server.display());
        ASSERT_TRUE(wayland::createCompositorGlobal(server.display(), &compositor));
        scene.setSize({200, 200});
    }

    void TearDown() override
    {
        // Keep the real tracked display alive until all registry/listener and
        // surface resources have been destroyed.
        requester.reset();
        observer.reset();
        registry.reset();
        if (server.display())
            wl_display_destroy_clients(server.display());
    }
};

TEST_F(CommitTimingFailureWireTest, MissingPresentationClockDoesNotAdvertiseOrInitializeTiming)
{
    registry = std::make_unique<wayland::CommitTimingRegistry>(server.display(), compositor, false);
    EXPECT_FALSE(registry->available());
    EXPECT_FALSE(compositor.commitTimingAvailable());
    ASSERT_NO_FATAL_FAILURE(connect(observer));
    EXPECT_EQ(observer->announcements, 0u);
}

TEST_F(CommitTimingFailureWireTest, RuntimeTimerProgrammingFailureFailsClientAndWithdrawsGlobal)
{
    ASSERT_TRUE(wayland::createPresentationGlobal(server.display()));
    unsigned programs = 0;
    ASSERT_TRUE(compositor.initializeCommitTiming(std::make_unique<compositor::CommitTiming>(
            compositor, [&](int fd, const itimerspec &value) {
                if (++programs > 1) {
                    errno = EIO;
                    return -1; // actual reachable deadline programming failure
                }
                return timerfd_settime(fd, TFD_TIMER_ABSTIME, &value, nullptr);
            })));
    registry = std::make_unique<wayland::CommitTimingRegistry>(server.display(), compositor, true);
    ASSERT_TRUE(registry->available());
    ASSERT_NO_FATAL_FAILURE(connect(requester));
    ASSERT_NO_FATAL_FAILURE(connect(observer));
    ASSERT_EQ(requester->announcements, 1u);
    ASSERT_EQ(observer->announcements, 1u);
    ASSERT_NE(requester->timingName, 0u);
    ASSERT_EQ(requester->timingName, observer->timingName);
    ASSERT_TRUE(requester->factory);
    requester->manager = static_cast<wp_commit_timing_manager_v1 *>(wl_registry_bind(
            requester->watch, requester->timingName, &wp_commit_timing_manager_v1_interface, 1));
    requester->surface = wl_compositor_create_surface(requester->factory);
    requester->timer = wp_commit_timing_manager_v1_get_timer(requester->manager, requester->surface);
    ASSERT_TRUE(requester->timer);
    ASSERT_GE(roundtrip(*requester), 0);
    ASSERT_EQ(compositor.surfaces().size(), 1u);
    auto *model = compositor.surfaces().front();
    const auto target = compositor::CommitTimestamp::now();
    ASSERT_TRUE(target);
    const uint64_t seconds = target->seconds + 30;
    wp_commit_timer_v1_set_timestamp(requester->timer, uint32_t(seconds >> 32), uint32_t(seconds),
                                     target->nanos);
    // Failure must be attached to the live surface's client even if the
    // timer object was destroyed before its pending timestamp was committed.
    wp_commit_timer_v1_destroy(requester->timer);
    requester->timer = nullptr;
    wl_surface_commit(requester->surface);
    ASSERT_GE(roundtrip(*requester), 0); // failure report is deferred on core loop
    ASSERT_EQ(model->heldCommitCount(), 1u); // never applied early
    EXPECT_FALSE(compositor.commitTimingAvailable());
    EXPECT_EQ(programs, 2u);
    ASSERT_TRUE(test::runUntil([&] { return !registry->available(); }));
    // The unaffected observer must see the actual withdrawal and remain usable.
    ASSERT_GE(roundtrip(*observer), 0);
    EXPECT_EQ(observer->removals, 1u);
    EXPECT_EQ(wl_display_get_error(observer->display), 0);
    ASSERT_LT(roundtrip(*requester), 0);
    EXPECT_EQ(wl_display_get_error(requester->display), EPROTO);
    const wl_interface *iface = nullptr;
    uint32_t id = 0;
    EXPECT_EQ(wl_display_get_protocol_error(requester->display, &iface, &id),
              WL_DISPLAY_ERROR_IMPLEMENTATION);
    ASSERT_TRUE(iface);
    EXPECT_STREQ(iface->name, wl_display_interface.name);
    EXPECT_EQ(id, 1u);
    EXPECT_EQ(programs, 2u);
}

} // namespace
