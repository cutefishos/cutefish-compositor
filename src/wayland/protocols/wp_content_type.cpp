// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "wayland/protocols/wp_content_type.h"

#include <content-type-v1-server-protocol.h>

#include <memory>
#include <new>

#include "compositor/surface.h"
#include "wayland/server_util.h"

namespace cutefish::wayland {

namespace {

using compositor::Surface;

// The protocol child remains valid when its manager is destroyed, and
// becomes inert when its surface is destroyed, even if that address is reused.
class ContentTypeObject
{
public:
    explicit ContentTypeObject(Surface *surface)
        : m_surface(surface->lifetimeToken())
    {
        surface->setHasContentTypeObject(true);
    }

    ~ContentTypeObject()
    {
        if (auto *surface = *m_surface) {
            surface->setContentType(Surface::ContentType::None);
            surface->setHasContentTypeObject(false);
        }
    }

    Surface *surface() const { return *m_surface; }

private:
    const std::shared_ptr<Surface *> m_surface;
};

void destroy(wl_client *, wl_resource *resource)
{
    wl_resource_destroy(resource);
}

void setContentType(wl_client *, wl_resource *resource, uint32_t type)
{
    auto *surface = getUserDataAs<ContentTypeObject>(resource)->surface();
    if (!surface)
        return;
    switch (type) {
    case WP_CONTENT_TYPE_V1_TYPE_NONE:
        surface->setContentType(Surface::ContentType::None);
        break;
    case WP_CONTENT_TYPE_V1_TYPE_PHOTO:
        surface->setContentType(Surface::ContentType::Photo);
        break;
    case WP_CONTENT_TYPE_V1_TYPE_VIDEO:
        surface->setContentType(Surface::ContentType::Video);
        break;
    case WP_CONTENT_TYPE_V1_TYPE_GAME:
        surface->setContentType(Surface::ContentType::Game);
        break;
    default:
        // The protocol defines no error for an unknown advisory type.
        break;
    }
}

const struct wp_content_type_v1_interface surfaceImplementation = {destroy, setContentType};

void getContentType(wl_client *client, wl_resource *manager, uint32_t id,
                    wl_resource *surfaceResource)
{
    auto *surface = getUserDataAs<Surface>(surfaceResource);
    if (surface->hasContentTypeObject()) {
        wl_resource_post_error(manager, WP_CONTENT_TYPE_MANAGER_V1_ERROR_ALREADY_CONSTRUCTED,
                               "surface already has a content type object");
        return;
    }
    auto *resource = wl_resource_create(client, &wp_content_type_v1_interface, 1, id);
    if (!resource) {
        wl_resource_post_no_memory(manager);
        return;
    }
    try {
        setImplementation(resource, &surfaceImplementation, std::make_unique<ContentTypeObject>(surface));
    } catch (const std::bad_alloc &) {
        wl_resource_destroy(resource);
        wl_resource_post_no_memory(manager);
    }
}

const struct wp_content_type_manager_v1_interface implementation = {destroy, getContentType};

void bind(wl_client *client, void *, uint32_t, uint32_t id)
{
    auto *resource = wl_resource_create(client, &wp_content_type_manager_v1_interface, 1, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &implementation, nullptr, nullptr);
}

} // namespace

wl_global *createContentTypeManagerGlobal(wl_display *display)
{
    return wl_global_create(display, &wp_content_type_manager_v1_interface, 1, nullptr, bind);
}

} // namespace cutefish::wayland
