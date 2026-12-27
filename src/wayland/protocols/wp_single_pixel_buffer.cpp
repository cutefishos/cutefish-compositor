// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "wayland/protocols/wp_single_pixel_buffer.h"

#include <single-pixel-buffer-v1-server-protocol.h>
#include <wayland-server-protocol.h>

#include <memory>
#include <new>

#include "compositor/single_pixel_buffer.h"
#include "wayland/protocols/wl_shm.h"
#include "wayland/server_util.h"

namespace cutefish::wayland {

namespace {

void destroy(wl_client *, wl_resource *resource)
{
    wl_resource_destroy(resource);
}

const struct wl_buffer_interface bufferImplementation = {destroy};

void createBuffer(wl_client *client, wl_resource *manager, uint32_t id,
                  uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
    wl_resource *resource = wl_resource_create(client, &wl_buffer_interface, 1, id);
    if (!resource) {
        wl_resource_post_no_memory(manager);
        return;
    }
    try {
        auto buffer = std::make_shared<compositor::SinglePixelBuffer>(r, g, b, a);
        buffer->setReleaseCallback([resource] {
            auto *owner = wl_resource_get_client(resource);
            wl_buffer_send_release(resource);
            if (!isClientDestroyed(owner))
                wl_client_flush(owner);
        });
        setBufferImplementation(resource, &bufferImplementation, std::move(buffer));
    } catch (const std::bad_alloc &) {
        wl_resource_destroy(resource);
        wl_resource_post_no_memory(manager);
    }
}

const struct wp_single_pixel_buffer_manager_v1_interface implementation = {destroy, createBuffer};

void bind(wl_client *client, void *, uint32_t, uint32_t id)
{
    auto *resource = wl_resource_create(client, &wp_single_pixel_buffer_manager_v1_interface, 1, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &implementation, nullptr, nullptr);
}

} // namespace

wl_global *createSinglePixelBufferManagerGlobal(wl_display *display)
{
    return wl_global_create(display, &wp_single_pixel_buffer_manager_v1_interface, 1, nullptr, bind);
}

} // namespace cutefish::wayland
