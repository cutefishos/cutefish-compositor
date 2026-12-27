// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "wayland/protocols/wp_commit_timing.h"

#include <commit-timing-v1-server-protocol.h>
#include <memory>
#include <new>
#include <utility>

#include "compositor/compositor.h"
#include "compositor/surface.h"
#include "core/logging.h"
#include "wayland/server_util.h"

namespace cutefish::wayland {
namespace {

class TimerObject
{
public:
    explicit TimerObject(compositor::Surface &surface) : m_surface(surface.lifetimeToken())
    {
        surface.setHasCommitTimer(true);
    }
    ~TimerObject()
    {
        // Only relinquish exclusivity, not any pending or committed timestamp.
        if (auto *surface = *m_surface)
            surface->setHasCommitTimer(false);
    }
    compositor::Surface *surface() const { return *m_surface; }

private:
    const std::shared_ptr<compositor::Surface *> m_surface;
};

void destroy(wl_client *, wl_resource *resource)
{
    wl_resource_destroy(resource);
}

void setTimestamp(wl_client *client, wl_resource *timer, uint32_t hi, uint32_t lo, uint32_t nanos)
{
    auto *surface = getUserDataAs<TimerObject>(timer)->surface();
    if (!surface) {
        wl_resource_post_error(timer, WP_COMMIT_TIMER_V1_ERROR_SURFACE_DESTROYED,
                               "the commit timer's surface has been destroyed");
        return;
    }
    using Result = compositor::Surface::TimestampResult;
    switch (surface->requestCommitTimestamp({(uint64_t(hi) << 32) | uint64_t(lo), nanos})) {
    case Result::Invalid:
        wl_resource_post_error(timer, WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP,
                               "nanoseconds must be less than one billion");
        break;
    case Result::Exists:
        wl_resource_post_error(timer, WP_COMMIT_TIMER_V1_ERROR_TIMESTAMP_EXISTS,
                               "a timestamp is already pending for the next commit");
        break;
    case Result::Unavailable:
        wl_client_post_implementation_error(client, "commit timing wakeup is unavailable");
        break;
    case Result::Accepted:
        break;
    }
}

const struct wp_commit_timer_v1_interface childImplementation = {setTimestamp, destroy};

void getTimer(wl_client *client, wl_resource *manager, uint32_t id, wl_resource *surfaceResource)
{
    auto *surface = getUserDataAs<compositor::Surface>(surfaceResource);
    if (surface->hasCommitTimer()) {
        wl_resource_post_error(manager, WP_COMMIT_TIMING_MANAGER_V1_ERROR_COMMIT_TIMER_EXISTS,
                               "the surface already has a commit timer");
        return;
    }
    auto *child = wl_resource_create(client, &wp_commit_timer_v1_interface, 1, id);
    if (!child) {
        wl_client_post_no_memory(client);
        return;
    }
    try {
        setImplementation(child, &childImplementation, std::make_unique<TimerObject>(*surface));
    } catch (const std::bad_alloc &) {
        wl_resource_destroy(child);
        wl_client_post_no_memory(client);
    }
}

const struct wp_commit_timing_manager_v1_interface managerImplementation = {destroy, getTimer};

void bind(wl_client *client, void *, uint32_t, uint32_t id)
{
    auto *manager = wl_resource_create(client, &wp_commit_timing_manager_v1_interface, 1, id);
    if (!manager) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(manager, &managerImplementation, nullptr, nullptr);
}

} // namespace

CommitTimingRegistry::CommitTimingRegistry(wl_display *display, compositor::Compositor &compositor,
                                             bool presentationClockAvailable)
{
    if (!presentationClockAvailable)
        return;
    if (!compositor.initializeCommitTiming()) {
        CF_WARNING(cfWayland) << "Cannot advertise wp_commit_timing_manager_v1: no timing wakeup";
        return;
    }
    m_global = wl_global_create(display, &wp_commit_timing_manager_v1_interface, 1, nullptr, bind);
    if (!m_global) {
        CF_WARNING(cfWayland) << "Cannot advertise wp_commit_timing_manager_v1";
        return;
    }
    m_unavailable = compositor.commitTimingUnavailable.connect([this] {
        if (m_global)
            wl_global_destroy(std::exchange(m_global, nullptr));
    });
    m_failure = compositor.commitTimingFailed.connect([](compositor::Surface *surface) {
        // This failure belongs to the client owning the outstanding update,
        // not necessarily the (possibly destroyed) timer object.
        if (auto *resource = getSurfaceResource(surface)) {
            auto *client = wl_resource_get_client(resource);
            if (!isClientDestroyed(client))
                wl_client_post_implementation_error(client, "commit timing wakeup failed");
        }
    });
}

CommitTimingRegistry::~CommitTimingRegistry()
{
    m_failure.reset();
    m_unavailable.reset();
    if (m_global)
        wl_global_destroy(m_global);
}

} // namespace cutefish::wayland
