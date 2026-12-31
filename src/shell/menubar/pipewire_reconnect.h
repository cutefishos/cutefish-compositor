// Copyright 2026 The Cutefish Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <algorithm>
#include <chrono>
#include <optional>

namespace cutefish::shell {

class PipeWireReconnectBackoff
{
public:
    using Time = std::chrono::steady_clock::time_point;

    void connected(Time now) { m_connectedSince = now; }

    std::chrono::seconds failed(Time now)
    {
        // The connection API returns a proxy before the asynchronous handshake
        // completes. A proxy that is immediately disconnected is not a recovery.
        if (m_connectedSince && now - *m_connectedSince >= std::chrono::seconds(10))
            m_delay = std::chrono::seconds(1);
        m_connectedSince.reset();
        const auto delay = m_delay;
        // Keep recovery of the camera/microphone indicator reasonably prompt.
        m_delay = std::min(2 * m_delay, std::chrono::seconds(15));
        return delay;
    }

private:
    std::optional<Time> m_connectedSince;
    std::chrono::seconds m_delay {1};
};

} // namespace cutefish::shell
