// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include "base/signal.h"
#include <wayland-server-core.h>

namespace cutefish::compositor {
class Compositor;
}

namespace cutefish::wayland {

// Advertise only after the real presentation clock is exposed and the
// compositor's independent monotonic deadline wakeup is usable.
class CommitTimingRegistry
{
public:
    CommitTimingRegistry(wl_display *display, compositor::Compositor &compositor,
                         bool presentationClockAvailable);
    ~CommitTimingRegistry();
    CommitTimingRegistry(const CommitTimingRegistry &) = delete;
    CommitTimingRegistry &operator=(const CommitTimingRegistry &) = delete;
    bool available() const { return m_global != nullptr; }

private:
    wl_global *m_global = nullptr;
    base::Subscription m_unavailable;
    base::Subscription m_failure;
};

} // namespace cutefish::wayland
