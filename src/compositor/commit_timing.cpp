// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "compositor/commit_timing.h"

#include <cerrno>
#include <limits>
#include <new>
#include <utility>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <vector>

#include "base/event_loop.h"
#include "compositor/compositor.h"
#include "compositor/surface.h"
#include "core/client_work.h"
#include "core/logging.h"
#include "core/main_loop.h"

namespace cutefish::compositor {

std::optional<CommitTimestamp> CommitTimestamp::now()
{
    timespec stamp {};
    if (::clock_gettime(CLOCK_MONOTONIC, &stamp) != 0 || stamp.tv_sec < 0
        || stamp.tv_nsec < 0 || stamp.tv_nsec >= 1000000000)
        return {};
    return CommitTimestamp {uint64_t(stamp.tv_sec), uint32_t(stamp.tv_nsec)};
}

std::optional<timespec> CommitTimestamp::kernelDeadline() const
{
    constexpr uint64_t billion = 1000000000;
    constexpr uint64_t maxNs = std::numeric_limits<int64_t>::max();
    if (!valid() || seconds > uint64_t(std::numeric_limits<time_t>::max())
        || seconds > maxNs / billion
        || (seconds == maxNs / billion && nanos > maxNs % billion))
        return {};
    return timespec {time_t(seconds), long(nanos)};
}

CommitTiming::CommitTiming(Compositor &compositor, ProgramTimer program)
    : m_compositor(compositor)
    , m_program(program ? std::move(program) : ProgramTimer([](int fd, const itimerspec &value) {
        return ::timerfd_settime(fd, TFD_TIMER_ABSTIME, &value, nullptr);
    }))
{
}

CommitTiming::~CommitTiming()
{
    *m_alive = nullptr;
    stop();
}

bool CommitTiming::initialize()
{
    m_loop = core::mainLoop();
    if (!m_loop || !CommitTimestamp::now())
        return false;
    m_fd.reset(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
    if (!m_fd.isValid())
        return false;
    m_watch = m_loop->watch(m_fd.get(), EPOLLIN, [this](uint32_t events) {
        if (events & (EPOLLERR | EPOLLHUP))
            fail();
        else
            wake();
    });
    itimerspec disarmed {};
    int result;
    do {
        result = m_program(m_fd.get(), disarmed);
    } while (result < 0 && errno == EINTR);
    if (!m_watch || result != 0) {
        stop();
        return false;
    }
    m_available = true;
    return true;
}

void CommitTiming::stop()
{
    if (m_watch)
        m_loop->unwatch(std::exchange(m_watch, 0));
    m_fd.reset();
    m_armed.reset();
    m_waiters.clear();
    m_available = false;
}

void CommitTiming::fail()
{
    if (!m_available)
        return;
    CF_WARNING(cfCompositor) << "Commit timing clock/wakeup unavailable; failing timed clients";
    stop();
    // Explicitly fail live clients with timing constraints even if an older
    // fence or FIFO wait meant their timestamp was not in the timer map.
    m_loop->post([alive = m_alive] {
        if (*alive)
            (*alive)->m_compositor.reportCommitTimingFailure();
    });
}

bool CommitTiming::eligible(Surface &surface, uint64_t sequence,
                            CommitTimestamp target, bool held)
{
    if (!m_available)
        return false;
    const auto now = CommitTimestamp::now();
    if (!now) {
        fail();
        return false;
    }
    if (*now >= target) {
        forget(surface);
        return m_available;
    }
    if (held) {
        if (const auto found = m_waiters.find(&surface); found != m_waiters.end()
            && found->second.sequence == sequence && found->second.target == target)
            return false; // The same head already owns the wake.
        try {
            m_waiters.insert_or_assign(&surface, Waiter {surface.lifetimeToken(), sequence, target});
        } catch (const std::bad_alloc &) {
            fail();
            return false;
        }
        arm();
    }
    return false;
}

void CommitTiming::forget(Surface &surface)
{
    if (m_waiters.erase(&surface))
        arm();
}

void CommitTiming::arm()
{
    if (!m_available)
        return;
    std::optional<CommitTimestamp> first;
    for (const auto &[surface, waiter] : m_waiters) {
        if (waiter.target.kernelDeadline() && (!first || waiter.target < *first))
            first = waiter.target;
    }
    if (first == m_armed)
        return;
    itimerspec value {};
    if (first)
        value.it_value = *first->kernelDeadline();
    int result;
    do {
        result = m_program(m_fd.get(), value);
    } while (result < 0 && errno == EINTR);
    if (result != 0) {
        fail();
        return;
    }
    m_armed = first;
}

void CommitTiming::wake()
{
    uint64_t expirations;
    ssize_t bytes;
    do {
        bytes = ::read(m_fd.get(), &expirations, sizeof(expirations));
    } while (bytes < 0 && errno == EINTR);
    if (bytes < 0 && errno == EAGAIN)
        return; // A notification for a timer that was already rearmed.
    if (bytes != ssize_t(sizeof(expirations)) || !expirations) {
        fail();
        return;
    }
    m_armed.reset();
    const auto now = CommitTimestamp::now();
    if (!now) {
        fail();
        return;
    }
    std::vector<Waiter> due;
    try {
        for (auto it = m_waiters.begin(); it != m_waiters.end();) {
            if (!*it->second.alive)
                it = m_waiters.erase(it);
            else if (it->second.target <= *now) {
                due.push_back(it->second);
                it = m_waiters.erase(it);
            } else {
                ++it;
            }
        }
    } catch (const std::bad_alloc &) {
        fail();
        return;
    }
    arm();
    if (!m_available)
        return;
    // Snapshot/erase before running role observers; they can destroy or move
    // any hierarchy. A queued wake never owns the old root or its head.
    m_loop->post([alive = m_alive, due = std::move(due)] {
        if (!*alive || !(*alive)->available())
            return;
        core::ClientWorkScope work;
        for (const auto &waiter : due) {
            if (!*alive || !(*alive)->available())
                break;
            if (auto *surface = *waiter.alive)
                surface->commitTimingDue(waiter.sequence);
        }
    });
}

} // namespace cutefish::compositor
