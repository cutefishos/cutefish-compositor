// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <charconv>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

namespace cutefish::display {

// Pure scheduling policy: the owner supplies idle inhibition, seat readiness,
// actual power ownership, and the result of a guarded native transaction.
class IdlePowerPolicy
{
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    enum class Action { None, Off, Wake };
    enum class Result { Busy, Succeeded, Failed };

    static std::optional<std::chrono::seconds> parseTimeout(std::string_view text)
    {
        if (text.empty())
            return std::nullopt;
        unsigned seconds = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), seconds);
        if (error != std::errc() || end != text.data() + text.size() || seconds > 86400)
            return std::nullopt;
        return std::chrono::seconds(seconds);
    }

    explicit IdlePowerPolicy(std::chrono::seconds timeout, Time now)
        : m_timeout(timeout), m_deadline(now + timeout)
    {
    }

    void setConditions(bool ready, bool inhibited, Time now)
    {
        if (m_ready == ready && m_inhibited == inhibited)
            return;
        m_ready = ready;
        m_inhibited = inhibited;
        restartIdle(now);
        m_waiting = false;
        m_waitingBusyWake = false;
    }

    // Updating a deadline on input does not require rearming the OS timer
    // for every motion event. The owner may keep its earlier wakeup.
    void activity(Time now, bool mayNeedWake)
    {
        ++m_activitySerial;
        restartIdle(now);
        // Repeated pointer events cannot poll a busy controller. A failed
        // native wake may be retried on new input; a busy wake waits for the
        // transaction-availability event already promised by the adapter.
        if (!m_waitingBusyWake)
            m_waiting = false;
        m_wakeRequested |= mayNeedWake;
    }

    void environmentChanged(Time now, bool restart)
    {
        if (restart)
            restartIdle(now);
        m_waiting = false;
        m_waitingBusyWake = false;
    }

    std::optional<Time> deadline() const
    {
        if (m_timeout.count() <= 0 || !m_ready || m_inhibited || m_offAttempted
            || m_waiting || m_wakeRequested || m_inFlight != Action::None)
            return std::nullopt;
        return m_deadline;
    }

    Action next(Time now, bool hasOn, bool hasWake)
    {
        if (!m_ready || m_waiting || m_inFlight != Action::None)
            return Action::None;
        if (m_wakeRequested) {
            if (hasWake)
                return Action::Wake;
            m_wakeRequested = false; // Explicit off or topology removal won.
        }
        if (!deadline() || now < m_deadline)
            return Action::None;
        if (!hasOn) {
            m_offAttempted = true;
            return Action::None;
        }
        return Action::Off;
    }

    void started(Action action)
    {
        m_inFlight = action;
        m_startedSerial = m_activitySerial;
    }

    void finished(Result result, Time now)
    {
        const auto action = m_inFlight;
        m_inFlight = Action::None;
        if (result == Result::Busy) {
            // A completion/topology/seat event, not a polling timer or a
            // second user input, will retry a still-owned wake.
            m_waiting = true;
            m_waitingBusyWake = action == Action::Wake;
            return;
        }
        m_waitingBusyWake = false;
        if (action == Action::Wake) {
            if (result == Result::Succeeded) {
                m_wakeRequested = false;
                restartIdle(now);
                m_waiting = false;
            } else {
                // Keep ownership and wait for input/recovery/availability.
                m_waiting = true;
            }
        } else if (action == Action::Off && m_startedSerial == m_activitySerial) {
            // A failed KMS commit must not lock/retry every timer turn.
            m_offAttempted = true;
        }
    }

    bool wakeRequested() const { return m_wakeRequested; }
    bool waiting() const { return m_waiting; }
    Action inFlight() const { return m_inFlight; }

private:
    void restartIdle(Time now)
    {
        m_deadline = now + m_timeout;
        m_offAttempted = false;
    }

    std::chrono::seconds m_timeout;
    Time m_deadline;
    bool m_ready = false, m_inhibited = false, m_offAttempted = false;
    bool m_wakeRequested = false, m_waiting = false, m_waitingBusyWake = false;
    uint64_t m_activitySerial = 0, m_startedSerial = 0;
    Action m_inFlight = Action::None;
};

} // namespace cutefish::display
