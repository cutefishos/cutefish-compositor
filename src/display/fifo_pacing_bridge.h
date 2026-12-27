// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include "base/geometry.h"
#include "base/signal.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>

namespace cutefish::backend { class DrmOutput; }
namespace cutefish::compositor { class Compositor; }

namespace cutefish::display {

// Bridges committed surface readiness to the actual output scheduler. No timer,
// independent frame clock, or wire protocol lives here.
class FifoPacingBridge
{
public:
    using Output = backend::DrmOutput;
    struct Route {
        std::string destination;
        base::Rect bounds;
        base::Size nativeSize;
        base::Rect nativeContent;
        double scale;
        uint32_t transform;
        bool operator==(const Route &) const = default;
    };
    using Routes = std::map<Output *, Route>;

    explicit FifoPacingBridge(compositor::Compositor &compositor);
    ~FifoPacingBridge();
    FifoPacingBridge(const FifoPacingBridge &) = delete;
    FifoPacingBridge &operator=(const FifoPacingBridge &) = delete;

    // Bind before ordinary presentation/discard callbacks; a published route
    // consists of exactly one native leader, not every member of a mirror.
    void bind(Output &output);
    void publish(const Routes &routes);
    // Freeze old selections BEFORE updating any visible mapping or invoking its
    // observers; publish only the complete owner set once installation settles.
    void publishAfter(const std::function<Routes()> &install);
    void setBlocked(bool blocked);

    // Snapshot before preparation. Reentrant upload/route changes must not
    // capture a newer route for an older image, even on the same connector.
    uint64_t imageLease(Output &output, uint64_t generation) const;
    void imagePrepared(Output &output, uint64_t generation, uint64_t lease);

private:
    struct Binding;
    void installRoutes(Routes routes);
    void refresh();
    void discard(Output &output, uint64_t generation);

    compositor::Compositor &m_compositor;
    std::map<Output *, std::unique_ptr<Binding>> m_bindings;
    base::Subscription m_requested;
    uint64_t m_serial = 0;
    bool m_blocked = false;
    bool m_publishing = false;
    uint64_t m_publicationSerial = 0;
    Routes m_pendingRoutes;
};

} // namespace cutefish::display
