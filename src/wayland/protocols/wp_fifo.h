// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#pragma once

#include <wayland-server-core.h>

#include "base/signal.h"

namespace cutefish::compositor {
class Compositor;
}

namespace cutefish::wayland {

// Announced once, after a real fixed-refresh pacing output was first proved.
// Losing a route releases waits for progress; it does not revoke client objects.
class FifoRegistry
{
public:
    FifoRegistry(wl_display *display, compositor::Compositor &compositor);
    ~FifoRegistry();
    FifoRegistry(const FifoRegistry &) = delete;
    FifoRegistry &operator=(const FifoRegistry &) = delete;

private:
    void advertise(wl_display *display);
    wl_global *m_global = nullptr;
    base::Subscription m_proof;
};

} // namespace cutefish::wayland
