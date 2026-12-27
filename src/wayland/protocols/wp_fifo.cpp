// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "wayland/protocols/wp_fifo.h"

#include <fifo-v1-server-protocol.h>

#include <memory>
#include <new>

#include "compositor/compositor.h"
#include "compositor/surface.h"
#include "core/logging.h"
#include "wayland/server_util.h"

namespace cutefish::wayland {
namespace {

class FifoObject
{
public:
    explicit FifoObject(compositor::Surface &surface) : m_surface(surface.lifetimeToken())
    {
        surface.setHasFifoObject(true);
    }

    ~FifoObject()
    {
        // The XML explicitly preserves state already requested by this object.
        // Only its exclusivity ends, including when a new object is constructed
        // before the next wl_surface.commit.
        if (auto *surface = *m_surface)
            surface->setHasFifoObject(false);
    }

    compositor::Surface *surface() const { return *m_surface; }

private:
    const std::shared_ptr<compositor::Surface *> m_surface;
};

void destroy(wl_client *, wl_resource *resource)
{
    wl_resource_destroy(resource);
}

compositor::Surface *liveSurface(wl_resource *fifo)
{
    auto *surface = getUserDataAs<FifoObject>(fifo)->surface();
    if (!surface)
        wl_resource_post_error(fifo, WP_FIFO_V1_ERROR_SURFACE_DESTROYED,
                               "the FIFO surface has been destroyed");
    return surface;
}

void setBarrier(wl_client *, wl_resource *fifo)
{
    if (auto *surface = liveSurface(fifo))
        surface->requestFifoBarrier();
}

void waitBarrier(wl_client *, wl_resource *fifo)
{
    if (auto *surface = liveSurface(fifo))
        surface->requestFifoWait();
}

const struct wp_fifo_v1_interface childImplementation = {setBarrier, waitBarrier, destroy};

void getFifo(wl_client *client, wl_resource *manager, uint32_t id, wl_resource *surfaceResource)
{
    auto *surface = getUserDataAs<compositor::Surface>(surfaceResource);
    if (surface->hasFifoObject()) {
        wl_resource_post_error(manager, WP_FIFO_MANAGER_V1_ERROR_ALREADY_EXISTS,
                               "the surface already has a FIFO object");
        return;
    }
    auto *child = wl_resource_create(client, &wp_fifo_v1_interface, 1, id);
    if (!child) {
        wl_client_post_no_memory(client);
        return;
    }
    try {
        setImplementation(child, &childImplementation, std::make_unique<FifoObject>(*surface));
    } catch (const std::bad_alloc &) {
        wl_resource_destroy(child);
        wl_client_post_no_memory(client);
    }
}

const struct wp_fifo_manager_v1_interface managerImplementation = {destroy, getFifo};

void bind(wl_client *client, void *, uint32_t, uint32_t id)
{
    auto *manager = wl_resource_create(client, &wp_fifo_manager_v1_interface, 1, id);
    if (!manager) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(manager, &managerImplementation, nullptr, nullptr);
}

} // namespace

FifoRegistry::FifoRegistry(wl_display *display, compositor::Compositor &compositor)
{
    if (compositor.hasProvenFifoPacing())
        advertise(display);
    else
        m_proof = compositor.fifoPacingProven.connect([this, display] { advertise(display); });
}

FifoRegistry::~FifoRegistry()
{
    m_proof.reset();
    if (m_global)
        wl_global_destroy(m_global);
}

void FifoRegistry::advertise(wl_display *display)
{
    if (!m_global) {
        m_global = wl_global_create(display, &wp_fifo_manager_v1_interface, 1, nullptr, bind);
        if (!m_global)
            CF_WARNING(cfWayland) << "Cannot advertise wp_fifo_manager_v1";
    }
}

} // namespace cutefish::wayland
