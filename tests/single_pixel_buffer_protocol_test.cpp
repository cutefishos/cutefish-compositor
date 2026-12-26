// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <atomic>
#include <chrono>
#include <cstring>
#include <gtest/gtest.h>
#include <limits>
#include <single-pixel-buffer-v1-client-protocol.h>
#include <sys/socket.h>
#include <thread>
#include <viewporter-client-protocol.h>
#include <wayland-client.h>
#include <wayland-server-core.h>

#include "compositor/compositor.h"
#include "compositor/single_pixel_buffer.h"
#include "compositor/surface.h"
#include "fake_renderer.h"
#include "scene/scene.h"
#include "scene/surface_node.h"
#include "wayland/protocols/wl_compositor.h"
#include "wayland/protocols/wl_subcompositor.h"
#include "wayland/protocols/wp_single_pixel_buffer.h"
#include "wayland/protocols/wp_viewporter.h"

using namespace cutefish;

namespace {

constexpr uint32_t kMax = std::numeric_limits<uint32_t>::max();

class SinglePixelBufferProtocolTest : public testing::Test
{
protected:
    scene::Scene scene;
    compositor::Compositor compositor {scene.root()};
    wl_display *server = nullptr;
    wl_display *client = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *surfaceFactory = nullptr;
    wl_subcompositor *subcompositor = nullptr;
    wp_single_pixel_buffer_manager_v1 *manager = nullptr;
    wp_viewporter *viewporter = nullptr;
    wl_surface *surface = nullptr;
    wl_surface *child = nullptr;
    wl_subsurface *subsurface = nullptr;
    wp_viewport *viewport = nullptr;
    wl_buffer *buffer = nullptr;
    compositor::Surface *model = nullptr;
    testsupport::FakeRenderer renderer;
    int releases = 0;
    uint32_t version = 0;

    int roundtrip()
    {
        std::atomic<bool> done = false;
        int result = -1;
        std::thread worker([&] {
            result = wl_display_roundtrip(client);
            done = true;
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!done && std::chrono::steady_clock::now() < deadline) {
            wl_event_loop_dispatch(wl_display_get_event_loop(server), 1);
            wl_display_flush_clients(server);
        }
        if (!done)
            shutdown(wl_display_get_fd(client), SHUT_RDWR);
        worker.join();
        return result;
    }

    void SetUp() override
    {
        scene.setSize({200, 200});
        server = wl_display_create();
        ASSERT_TRUE(server);
        ASSERT_TRUE(wayland::createCompositorGlobal(server, &compositor));
        ASSERT_TRUE(wayland::createSubcompositorGlobal(server));
        ASSERT_TRUE(wayland::createViewporterGlobal(server));
        ASSERT_TRUE(wayland::createSinglePixelBufferManagerGlobal(server));
        int sockets[2];
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets), 0);
        ASSERT_TRUE(wl_client_create(server, sockets[0]));
        client = wl_display_connect_to_fd(sockets[1]);
        ASSERT_TRUE(client);
        registry = wl_display_get_registry(client);
        static const wl_registry_listener listener = {
            [](void *data, wl_registry *registry, uint32_t name, const char *interface,
               uint32_t version) {
                auto &test = *static_cast<SinglePixelBufferProtocolTest *>(data);
                if (!std::strcmp(interface, "wl_compositor"))
                    test.surfaceFactory = static_cast<wl_compositor *>(wl_registry_bind(
                            registry, name, &wl_compositor_interface, 4));
                else if (!std::strcmp(interface, "wl_subcompositor"))
                    test.subcompositor = static_cast<wl_subcompositor *>(wl_registry_bind(
                            registry, name, &wl_subcompositor_interface, 1));
                else if (!std::strcmp(interface, "wp_viewporter"))
                    test.viewporter = static_cast<wp_viewporter *>(wl_registry_bind(
                            registry, name, &wp_viewporter_interface, 1));
                else if (!std::strcmp(interface, "wp_single_pixel_buffer_manager_v1")) {
                    test.version = version;
                    test.manager = static_cast<wp_single_pixel_buffer_manager_v1 *>(wl_registry_bind(
                            registry, name, &wp_single_pixel_buffer_manager_v1_interface, 1));
                }
            },
            [](void *, wl_registry *, uint32_t) {}};
        wl_registry_add_listener(registry, &listener, this);
        ASSERT_GE(roundtrip(), 0);
        ASSERT_EQ(version, 1u);
        ASSERT_TRUE(manager);
        ASSERT_TRUE(surfaceFactory);
        ASSERT_TRUE(subcompositor);
        ASSERT_TRUE(viewporter);
        surface = wl_compositor_create_surface(surfaceFactory);
        ASSERT_GE(roundtrip(), 0);
        ASSERT_EQ(compositor.surfaces().size(), 1u);
        model = compositor.surfaces().front();
    }

    void makeBuffer(uint32_t r, uint32_t g, uint32_t b, uint32_t a)
    {
        if (buffer)
            wl_buffer_destroy(buffer);
        buffer = wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(manager, r, g, b, a);
        ASSERT_TRUE(buffer);
        static const wl_buffer_listener listener = {[](void *data, wl_buffer *) {
            ++static_cast<SinglePixelBufferProtocolTest *>(data)->releases;
        }};
        ASSERT_EQ(wl_buffer_add_listener(buffer, &listener, this), 0);
    }

    void attach(wl_surface *target, wl_buffer *attachment)
    {
        wl_surface_attach(target, attachment, 0, 0);
        wl_surface_damage_buffer(target, 0, 0, 1, 1);
        wl_surface_commit(target);
        ASSERT_GE(roundtrip(), 0);
    }

    void TearDown() override
    {
        if (buffer)
            wl_buffer_destroy(buffer);
        if (viewport)
            wp_viewport_destroy(viewport);
        if (subsurface)
            wl_subsurface_destroy(subsurface);
        if (child)
            wl_surface_destroy(child);
        if (surface)
            wl_surface_destroy(surface);
        if (manager)
            wp_single_pixel_buffer_manager_v1_destroy(manager);
        if (viewporter)
            wp_viewporter_destroy(viewporter);
        if (subcompositor)
            wl_subcompositor_destroy(subcompositor);
        if (surfaceFactory)
            wl_compositor_destroy(surfaceFactory);
        if (registry)
            wl_registry_destroy(registry);
        if (client)
            wl_display_disconnect(client);
        if (server) {
            wl_display_destroy_clients(server);
            wl_display_destroy(server);
        }
    }
};

TEST_F(SinglePixelBufferProtocolTest, ManagerDestructionDoesNotDestroyItsPixelBuffer)
{
    makeBuffer(0, 0x40000000u, 0x80000000u, 0x80000000u);
    wp_single_pixel_buffer_manager_v1_destroy(manager);
    manager = nullptr;
    viewport = wp_viewporter_get_viewport(viewporter, surface);
    wp_viewport_set_destination(viewport, 100, 50);
    attach(surface, buffer);
    const auto storage = model->buffer();
    ASSERT_TRUE(storage);
    EXPECT_EQ(storage->size(), base::Size(1, 1));
    EXPECT_EQ(storage->stride(), 4);
    EXPECT_FALSE(storage->retainsClientStorage());
    EXPECT_FALSE(storage->supportsExplicitSync());
    EXPECT_EQ(storage->scanoutBuffer(), nullptr);
    EXPECT_FALSE(std::dynamic_pointer_cast<compositor::ShmBuffer>(storage));
    EXPECT_EQ(model->contentSize(), base::Size(100, 50));
    EXPECT_FALSE(model->isFullyOpaque());
    ASSERT_TRUE(model->updateTexture(renderer));
    auto *texture = dynamic_cast<testsupport::FakeTexture *>(model->node()->texture());
    ASSERT_TRUE(texture);
    EXPECT_EQ(texture->size(), base::Size(1, 1));
    EXPECT_EQ(texture->format(), render::PixelFormat::Rgba8888);
    EXPECT_EQ(texture->pixels(), (std::vector<uint8_t> {0, 64, 128, 128}));
    EXPECT_FALSE(model->node()->scanoutBuffer());
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(releases, 1);
    const auto feedback = std::make_shared<std::vector<render::PresentationResult>>();
    model->requestPresentationCallback([feedback](const auto &result) { feedback->push_back(result); });
    attach(surface, buffer);
    ASSERT_TRUE(model->updateTexture(renderer));
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(releases, 2);
    ASSERT_TRUE(feedback->empty());
    auto *node = model->node();
    ASSERT_NE(node, nullptr);
    ASSERT_EQ(node->parent(), nullptr); // A bare wire surface has no visible role.
    const auto content = node->presentationContent();
    ASSERT_TRUE(content);
    ASSERT_TRUE(content->isPending());
    const base::Rect output(0, 0, 200, 200);
    renderer.setOutputContext({"test-output", output, output.size()});
    render::PresentationSubmission detached;
    renderer.presentationSubmission = &detached;
    scene.render(renderer);
    renderer.presentationSubmission = nullptr;
    EXPECT_FALSE(detached.contains(content));
    EXPECT_TRUE(feedback->empty());

    // As in the regular presentation wire fixture, simulate the role owner's
    // placement before testing the renderer's real feedback submission.
    model->reparentNode(compositor.surfaceContainer());
    model->setPosition({0, 0});
    ASSERT_EQ(node->parent(), compositor.surfaceContainer());
    ASSERT_TRUE(model->isMapped());
    ASSERT_TRUE(node->isEffectivelyVisible());
    ASSERT_TRUE(output.contains(node->absoluteGeometry()));
    ASSERT_EQ(node->presentationContent(), content);
    ASSERT_TRUE(content->isPending());

    render::PresentationSubmission submission;
    renderer.presentationSubmission = &submission;
    scene.render(renderer);
    renderer.presentationSubmission = nullptr;
    ASSERT_TRUE(submission.contains(content));
    ASSERT_TRUE(feedback->empty());
    render::PresentationResult result;
    result.presented = true;
    submission.complete(result);
    ASSERT_EQ(feedback->size(), 1u);
    EXPECT_TRUE(feedback->front().valid());
}

TEST_F(SinglePixelBufferProtocolTest, FullRangeComponentsAreRoundedAndOpaqueOnlyAtExactAlpha)
{
    makeBuffer(kMax, 0x80000000u, 0, kMax);
    attach(surface, buffer);
    EXPECT_TRUE(model->isFullyOpaque());
    ASSERT_TRUE(model->updateTexture(renderer));
    auto *opaque = dynamic_cast<testsupport::FakeTexture *>(model->node()->texture());
    ASSERT_TRUE(opaque);
    EXPECT_EQ(opaque->format(), render::PixelFormat::Rgbx8888);
    EXPECT_EQ(opaque->pixels(), (std::vector<uint8_t> {255, 128, 0, 255}));
    ASSERT_GE(roundtrip(), 0);

    makeBuffer(kMax - 1, 0, 0x01010101u, kMax - 1);
    attach(surface, buffer);
    EXPECT_FALSE(model->isFullyOpaque());
    ASSERT_TRUE(model->updateTexture(renderer));
    auto *nearOpaque = dynamic_cast<testsupport::FakeTexture *>(model->node()->texture());
    ASSERT_TRUE(nearOpaque);
    EXPECT_EQ(nearOpaque->format(), render::PixelFormat::Rgba8888);
    EXPECT_EQ(nearOpaque->pixels(), (std::vector<uint8_t> {255, 0, 1, 255}));
}

TEST_F(SinglePixelBufferProtocolTest, DestroyedResourceKeepsCommittedPixelUntilUpload)
{
    makeBuffer(0, 0, 0, 0);
    attach(surface, buffer);
    wl_buffer_destroy(buffer);
    buffer = nullptr;
    ASSERT_GE(roundtrip(), 0);
    ASSERT_TRUE(model->updateTexture(renderer));
    auto *texture = dynamic_cast<testsupport::FakeTexture *>(model->node()->texture());
    ASSERT_TRUE(texture);
    EXPECT_EQ(texture->pixels(), (std::vector<uint8_t> {0, 0, 0, 0}));
    EXPECT_TRUE(model->isMapped());
    EXPECT_EQ(model->bufferSize(), base::Size(1, 1));
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(releases, 0);
}

TEST_F(SinglePixelBufferProtocolTest, SynchronizedChildRetainsItsPixelUntilParentCommits)
{
    makeBuffer(kMax, 0, 0, kMax);
    attach(surface, buffer);
    ASSERT_TRUE(model->updateTexture(renderer));
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(releases, 1);

    child = wl_compositor_create_surface(surfaceFactory);
    subsurface = wl_subcompositor_get_subsurface(subcompositor, child, surface);
    makeBuffer(0, kMax, 0, kMax);
    attach(child, buffer);
    ASSERT_EQ(compositor.surfaces().size(), 2u);
    auto *childModel = compositor.surfaces().back();
    EXPECT_FALSE(childModel->isMapped());
    EXPECT_FALSE(childModel->updateTexture(renderer));
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(childModel->isMapped());
    ASSERT_TRUE(childModel->updateTexture(renderer));
    auto *texture = dynamic_cast<testsupport::FakeTexture *>(childModel->node()->texture());
    ASSERT_TRUE(texture);
    EXPECT_EQ(texture->pixels(), (std::vector<uint8_t> {0, 255, 0, 255}));
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(releases, 2);
}

TEST_F(SinglePixelBufferProtocolTest, CachedCommittedPixelSurvivesResourceDestructionBeforeParentCommit)
{
    makeBuffer(0, 0, 0, kMax);
    attach(surface, buffer);
    ASSERT_TRUE(model->updateTexture(renderer));
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(releases, 1);

    child = wl_compositor_create_surface(surfaceFactory);
    subsurface = wl_subcompositor_get_subsurface(subcompositor, child, surface);
    makeBuffer(0x40000000u, 0, 0, 0x80000000u);
    attach(child, buffer);
    ASSERT_EQ(compositor.surfaces().size(), 2u);
    auto *childModel = compositor.surfaces().back();
    EXPECT_FALSE(childModel->isMapped());
    wl_buffer_destroy(buffer);
    buffer = nullptr;
    ASSERT_GE(roundtrip(), 0);
    EXPECT_FALSE(childModel->updateTexture(renderer));
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(childModel->isMapped());
    ASSERT_TRUE(childModel->updateTexture(renderer));
    auto *texture = dynamic_cast<testsupport::FakeTexture *>(childModel->node()->texture());
    ASSERT_TRUE(texture);
    EXPECT_EQ(texture->pixels(), (std::vector<uint8_t> {64, 0, 0, 128}));
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(releases, 1); // No release may target a destroyed resource.
}

} // namespace
