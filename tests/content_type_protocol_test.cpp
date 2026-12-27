// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <atomic>
#include <chrono>
#include <content-type-v1-client-protocol.h>
#include <cstring>
#include <gtest/gtest.h>
#include <sys/socket.h>
#include <thread>
#include <wayland-client.h>
#include <wayland-server-core.h>

#include "compositor/compositor.h"
#include "compositor/surface.h"
#include "scene/scene.h"
#include "scene/surface_node.h"
#include "wayland/protocols/wl_compositor.h"
#include "wayland/protocols/wl_subcompositor.h"
#include "wayland/protocols/wp_content_type.h"

using namespace cutefish;

namespace {

using Type = compositor::Surface::ContentType;

class ContentTypeProtocolTest : public testing::Test
{
protected:
    scene::Scene scene;
    compositor::Compositor compositor {scene.root()};
    wl_display *server = nullptr;
    wl_display *client = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *surfaceFactory = nullptr;
    wl_subcompositor *subcompositor = nullptr;
    wp_content_type_manager_v1 *manager = nullptr;
    wp_content_type_v1 *content = nullptr;
    wp_content_type_v1 *secondContent = nullptr;
    wl_surface *surface = nullptr;
    wl_surface *child = nullptr;
    wl_subsurface *subsurface = nullptr;
    compositor::Surface *model = nullptr;
    uint32_t version = 0;
    uint32_t managerName = 0;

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
        ASSERT_TRUE(wayland::createContentTypeManagerGlobal(server));
        int sockets[2];
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets), 0);
        ASSERT_TRUE(wl_client_create(server, sockets[0]));
        client = wl_display_connect_to_fd(sockets[1]);
        ASSERT_TRUE(client);
        registry = wl_display_get_registry(client);
        static const wl_registry_listener listener = {
            [](void *data, wl_registry *registry, uint32_t name, const char *interface,
               uint32_t version) {
                auto &test = *static_cast<ContentTypeProtocolTest *>(data);
                if (!std::strcmp(interface, "wl_compositor"))
                    test.surfaceFactory = static_cast<wl_compositor *>(wl_registry_bind(
                            registry, name, &wl_compositor_interface, 4));
                else if (!std::strcmp(interface, "wl_subcompositor"))
                    test.subcompositor = static_cast<wl_subcompositor *>(wl_registry_bind(
                            registry, name, &wl_subcompositor_interface, 1));
                else if (!std::strcmp(interface, "wp_content_type_manager_v1")) {
                    test.version = version;
                    test.managerName = name;
                }
            },
            [](void *, wl_registry *, uint32_t) {}};
        wl_registry_add_listener(registry, &listener, this);
        ASSERT_GE(roundtrip(), 0);
        ASSERT_EQ(version, 1u);
        ASSERT_NE(managerName, 0u);
        ASSERT_TRUE(surfaceFactory);
        ASSERT_TRUE(subcompositor);
        manager = static_cast<wp_content_type_manager_v1 *>(wl_registry_bind(
                registry, managerName, &wp_content_type_manager_v1_interface, 1));
        surface = wl_compositor_create_surface(surfaceFactory);
        ASSERT_TRUE(surface);
        ASSERT_GE(roundtrip(), 0);
        ASSERT_EQ(compositor.surfaces().size(), 1u);
        model = compositor.surfaces().front();
    }

    void commit(wl_surface *target)
    {
        wl_surface_commit(target);
        ASSERT_GE(roundtrip(), 0);
    }

    void TearDown() override
    {
        if (secondContent)
            wp_content_type_v1_destroy(secondContent);
        if (content)
            wp_content_type_v1_destroy(content);
        if (subsurface)
            wl_subsurface_destroy(subsurface);
        if (child)
            wl_surface_destroy(child);
        if (surface)
            wl_surface_destroy(surface);
        if (manager)
            wp_content_type_manager_v1_destroy(manager);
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

TEST_F(ContentTypeProtocolTest, MetadataAndResetAreAppliedOnlyByCommit)
{
    content = wp_content_type_manager_v1_get_surface_content_type(manager, surface);
    ASSERT_TRUE(content);
    EXPECT_EQ(model->contentType(), Type::None);
    wp_content_type_v1_set_content_type(content, WP_CONTENT_TYPE_V1_TYPE_VIDEO);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(model->hasContentTypeObject());
    EXPECT_EQ(model->contentType(), Type::None);
    EXPECT_FALSE(model->node()->prefersMediaOverlay());
    commit(surface);
    EXPECT_EQ(model->contentType(), Type::Video);
    EXPECT_TRUE(model->node()->prefersMediaOverlay());
    const auto revision = model->node()->revision();
    commit(surface);
    EXPECT_EQ(model->contentType(), Type::Video);
    EXPECT_EQ(model->node()->revision(), revision);

    wp_content_type_manager_v1_destroy(manager);
    manager = nullptr;
    wp_content_type_v1_set_content_type(content, WP_CONTENT_TYPE_V1_TYPE_GAME);
    commit(surface);
    EXPECT_EQ(model->contentType(), Type::Game);
    EXPECT_EQ(model->node()->revision(), revision); // Same advisory ranking.

    wp_content_type_v1_destroy(content);
    content = nullptr;
    ASSERT_GE(roundtrip(), 0);
    EXPECT_FALSE(model->hasContentTypeObject());
    EXPECT_EQ(model->contentType(), Type::Game);
    commit(surface);
    EXPECT_EQ(model->contentType(), Type::None);
    EXPECT_FALSE(model->node()->prefersMediaOverlay());
    EXPECT_NE(model->node()->revision(), revision);

    manager = static_cast<wp_content_type_manager_v1 *>(wl_registry_bind(
            registry, managerName, &wp_content_type_manager_v1_interface, 1));
    content = wp_content_type_manager_v1_get_surface_content_type(manager, surface);
    wp_content_type_v1_set_content_type(content, WP_CONTENT_TYPE_V1_TYPE_PHOTO);
    commit(surface);
    EXPECT_EQ(model->contentType(), Type::Photo);
    EXPECT_FALSE(model->node()->prefersMediaOverlay());
}

TEST_F(ContentTypeProtocolTest, DuplicateObjectIsFatal)
{
    content = wp_content_type_manager_v1_get_surface_content_type(manager, surface);
    ASSERT_TRUE(content);
    ASSERT_GE(roundtrip(), 0);
    secondContent = wp_content_type_manager_v1_get_surface_content_type(manager, surface);
    ASSERT_TRUE(secondContent);
    EXPECT_LT(roundtrip(), 0);
    const wl_interface *interface = nullptr;
    uint32_t id = 0;
    EXPECT_EQ(wl_display_get_protocol_error(client, &interface, &id),
              WP_CONTENT_TYPE_MANAGER_V1_ERROR_ALREADY_CONSTRUCTED);
    ASSERT_TRUE(interface);
    EXPECT_STREQ(interface->name, wp_content_type_manager_v1_interface.name);
    EXPECT_EQ(id, wl_proxy_get_id(reinterpret_cast<wl_proxy *>(manager)));
}

TEST_F(ContentTypeProtocolTest, DestroyedSurfaceLeavesItsObjectInert)
{
    content = wp_content_type_manager_v1_get_surface_content_type(manager, surface);
    ASSERT_TRUE(content);
    ASSERT_GE(roundtrip(), 0);
    wl_surface_destroy(surface);
    surface = nullptr;
    ASSERT_GE(roundtrip(), 0);
    ASSERT_TRUE(compositor.surfaces().empty());
    surface = wl_compositor_create_surface(surfaceFactory);
    secondContent = wp_content_type_manager_v1_get_surface_content_type(manager, surface);
    wp_content_type_v1_set_content_type(secondContent, WP_CONTENT_TYPE_V1_TYPE_PHOTO);
    wp_content_type_v1_set_content_type(content, WP_CONTENT_TYPE_V1_TYPE_GAME);
    wp_content_type_v1_destroy(content);
    content = nullptr;
    commit(surface);
    ASSERT_EQ(compositor.surfaces().size(), 1u);
    model = compositor.surfaces().front();
    EXPECT_TRUE(model->hasContentTypeObject());
    EXPECT_EQ(model->contentType(), Type::Photo);
    EXPECT_FALSE(model->node()->prefersMediaOverlay());
}

TEST_F(ContentTypeProtocolTest, SynchronizedChildChangesOnlyWithItsParent)
{
    child = wl_compositor_create_surface(surfaceFactory);
    subsurface = wl_subcompositor_get_subsurface(subcompositor, child, surface);
    content = wp_content_type_manager_v1_get_surface_content_type(manager, child);
    wp_content_type_v1_set_content_type(content, WP_CONTENT_TYPE_V1_TYPE_VIDEO);
    commit(child);
    ASSERT_EQ(compositor.surfaces().size(), 2u);
    auto *childModel = compositor.surfaces().back();
    EXPECT_EQ(childModel->contentType(), Type::None);
    commit(surface);
    EXPECT_EQ(childModel->contentType(), Type::Video);
    EXPECT_TRUE(childModel->node()->prefersMediaOverlay());
    wp_content_type_v1_destroy(content);
    content = nullptr;
    commit(child);
    EXPECT_EQ(childModel->contentType(), Type::Video);
    commit(surface);
    EXPECT_EQ(childModel->contentType(), Type::None);
    EXPECT_FALSE(childModel->node()->prefersMediaOverlay());
}

TEST_F(ContentTypeProtocolTest, UnknownAdvisoryTypeDoesNotCorruptCommittedType)
{
    content = wp_content_type_manager_v1_get_surface_content_type(manager, surface);
    wp_content_type_v1_set_content_type(content, WP_CONTENT_TYPE_V1_TYPE_GAME);
    commit(surface);
    wp_content_type_v1_set_content_type(content, 0xffffffffu);
    commit(surface);
    EXPECT_EQ(model->contentType(), Type::Game);
    EXPECT_TRUE(model->node()->prefersMediaOverlay());
}

} // namespace
