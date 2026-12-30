// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <compare>
#include <cstdint>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <optional>

#include "core/scoped_fd.h"

namespace cutefish::base {
class EventLoop;
}

namespace cutefish::compositor {
class Compositor;
class Surface;

// The wire accepts the entire unsigned seconds range. Keep it separate from
// the signed nanoseconds used by std::chrono and Linux ktime.
struct CommitTimestamp {
    uint64_t seconds = 0;
    uint32_t nanos = 0;
    bool valid() const { return nanos < 1000000000u; }
    auto operator<=>(const CommitTimestamp &) const = default;

    static std::optional<CommitTimestamp> now();
    // A valid timestamp beyond the kernel clock's range is not an error and
    // must never be rounded down to an earlier admissible update.
    std::optional<timespec> kernelDeadline() const;
};

// One absolute MONOTONIC timer for the oldest ready-except-time commits of the
// active root hierarchies. Nothing on the ordinary frame path consults it.
class CommitTiming
{
public:
    using ProgramTimer = std::function<int(int, const itimerspec &)>;
    explicit CommitTiming(Compositor &compositor, ProgramTimer program = {});
    ~CommitTiming();
    CommitTiming(const CommitTiming &) = delete;
    CommitTiming &operator=(const CommitTiming &) = delete;

    bool initialize();
    bool available() const { return m_available; }
    // Only a held, current head needs a wakeup. Every admission rechecks the
    // actual clock, not any estimated compositor deadline or frame period.
    bool eligible(Surface &surface, uint64_t sequence, CommitTimestamp target, bool held);
    void forget(Surface &surface);

private:
    struct Waiter {
        std::shared_ptr<Surface *> alive;
        uint64_t sequence;
        CommitTimestamp target;
    };

    void stop();
    void fail();
    void arm();
    void wake();

    Compositor &m_compositor;
    ProgramTimer m_program;
    base::EventLoop *m_loop = nullptr;
    ScopedFd m_fd;
    int m_watch = 0;
    bool m_available = false;
    std::optional<CommitTimestamp> m_armed;
    std::map<Surface *, Waiter> m_waiters;
    std::shared_ptr<CommitTiming *> m_alive = std::make_shared<CommitTiming *>(this);
};

} // namespace cutefish::compositor
