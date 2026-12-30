// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_RENDER_OUTPUT_SCHEDULER_H_
#define CUTEFISH_RENDER_OUTPUT_SCHEDULER_H_

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>

namespace cutefish::render {

class OutputScheduler
{
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    using Duration = Clock::duration;

    // Timers wake in whole milliseconds, so a wakeup this close to the deadline
    // draws.
    static constexpr Duration kWakeupSlack = std::chrono::milliseconds(1);

    // amdgpu missed flips with up to 1.4 ms to spare.
    static constexpr Duration kLatchMargin = std::chrono::milliseconds(2);
    static constexpr size_t kDrawTimeWindow = 60;
    // So an output-wide animation after cheap frames is begun early enough.
    static constexpr Duration kFullRepaintMemory = std::chrono::seconds(10);

    enum class State {
        Idle,
        Scheduled,
        Rendering,
        // The next frame is rendered once the oldest lands.
        FlipPending,
        Suspended
    };
    // Fixed is the existing vblank-grid policy. The other states are used
    // only by callers which explicitly confirm a KMS timing transition.
    enum class TimingMode {
        Fixed,
        Adaptive,
        FixedReanchor,
        RecoveryRequired,
    };
    enum class Reason {
        Startup,
        Resume,
        Scene,
        Surface,
        Decoration,
        InteractiveAnimation,
        Count
    };

    struct Stats {
        uint64_t requests = 0, coalesced = 0, failures = 0, staleCompletions = 0, skips = 0;
        uint64_t missed = 0;
        // Counted apart: their lost refresh is latency, not judder.
        uint64_t lateDemand = 0;
        uint64_t timingRecoveries = 0;
        std::array<uint64_t, static_cast<size_t>(Reason::Count)> reasons {};
    };

    OutputScheduler(Duration period, std::function<Time()> now = Clock::now);
    // `fullRepaint`: what is requested will redraw the whole output.
    // Critical demand (including any client frame) bypasses decorative pacing.
    void request(Reason reason, bool fullRepaint = false, bool critical = false);
    void resume();
    void suspend();
    std::optional<Time> deadline() const;
    // Called only by the on-demand wakeup; early/spurious wakeups are harmless.
    uint64_t begin();
    // Native plane-only updates still occupy a real timing slot but do not
    // measure or retune the GPU draw-point budget.
    bool submitted(uint64_t frame, bool budgetSample = true);
    // Frames land in submission order; `presented` is the display's stamp on
    // this clock, if any. An invalid/missing stamp on an adaptive or reanchor
    // submission retires its scheduler token but returns false and requires
    // recovery. No synthetic timestamp establishes an adaptive timing epoch.
    bool complete(uint64_t frame, std::optional<Time> presented = std::nullopt);
    // A genuine ordinary native receipt without trustworthy timing metadata
    // retires its token but provides no vblank, landing or missed-slot sample.
    // Unlike the existing software-paced completion, it must not substitute
    // the monotonic receipt for the rejected native phase.
    bool completeUnmeasured(uint64_t frame);
    // Called before its complete().
    void drawn(uint64_t frame, Time done);
    void failed(uint64_t frame);
    enum class SkipKind { Serviced, NoWork };
    // Callback-only service keeps the software cadence. A quiet adaptive
    // demand check with no work did not consume any display time.
    void skipped(uint64_t frame, SkipKind kind = SkipKind::Serviced);

    // With two, the next frame renders during the previous one's flip; one is
    // double buffering.
    void setMaxPendingFrames(unsigned count);

    // Target average cadence on the refresh grid, not a hard inter-frame limit.
    // The optional interactive interval may only raise the cadence.
    // Zero disables the cap. Changing the cap never creates demand.
    void setFrameIntervalCap(Duration interval, std::optional<Duration> interactive = std::nullopt);
    Duration frameIntervalCap() const { return m_cap; }
    Duration interactiveFrameIntervalCap() const { return m_interactiveCap; }

    TimingMode timingMode() const { return m_timingMode; }

    // The transition must be part of a real image commit with no older
    // submission or queued image. The caller preflights this before its ioctl
    // and confirms the hint *only* after acceptance on that same frame.
    bool canChangeTimingHint(uint64_t frame, bool adaptive) const;
    bool acceptTimingHint(uint64_t frame, bool adaptive);

    // An externally confirmed fixed modeset/recovery which has drained or
    // retired all image tokens. The first real subsequent flip re-anchors the
    // grid. This neither changes hardware nor fabricates a timestamp.
    bool establishFixedTiming();

    // For integration's per-submission presentation metadata. A transition
    // frame must not claim a constant refresh period.
    std::optional<TimingMode> frameTiming(uint64_t frame) const;

    unsigned pendingFrames() const { return unsigned(m_pending.size()); }

    // Fixed: nominal slot start. Adaptive/reanchor: actual frame begin time.
    Time frameTime() const { return m_frameTime; }

    // Fixed: slot's draw point. Adaptive/reanchor: monotonic begin time.
    Time sampleTime() const { return m_sampleTime; }

    State state() const { return m_state; }
    bool isRendering(uint64_t frame) const
    {
        return frame && m_state == State::Rendering && m_frame == frame;
    }

    const Stats& stats() const { return m_stats; }

    Duration period() const { return m_period; }

    // Also drops the vblank the slots were laid on. Changing the nominal
    // period during an unconfirmed adaptive epoch requires fixed recovery.
    void setPeriod(Duration period);

    // Once flips carry timestamps.
    Duration drawBudget() const { return std::max(m_lateBudget, m_drawnBudget); }

    // Zero without one.
    Duration fullRepaintDrawTime() const;

    // Snapshot of the already measured recent begin-to-draw-completion
    // elapsed estimates, not pure GPU execution or presentation latency.
    struct DrawCompletionStats {
        size_t samples = 0;
        Duration p50 {};
        Duration p95 {};
    };
    // Nearest rank percentiles; samples == 0 means there is no measurement.
    DrawCompletionStats drawCompletionStats() const;

    Duration slowestDrawTime() const
    {
        return m_drawTimes.empty() ? Duration::zero()
                                   : *std::max_element(m_drawTimes.begin(), m_drawTimes.end());
    }

private:
    struct Pending {
        uint64_t frame;
        Time aimed;
        // Cannot land before a refresh after the one ahead of it.
        bool queued = false;
        Time began {};
        // Begun by its draw point, so landing late means the budget is short.
        bool punctual = true;
        bool fullRepaint = false;
        Duration budget {};
        std::optional<Duration> took;
        TimingMode timing = TimingMode::Fixed;
        bool budgetSample = true;
    };

    void schedule();
    void settle();
    void reschedule();
    Time cappedDeadline(Time deadline) const;
    Duration demandInterval() const { return m_interactiveDemand ? m_interactiveCap : m_cap; }
    Time drawPoint(Time slot) const;
    Duration budget() const;
    Time slotAt(Time time) const;
    bool behindPendingFrame(Time now) const;
    bool throttled() const
    {
        return m_pending.size() >= (m_timingMode == TimingMode::Fixed ? m_maxPending : 1u);
    }
    void advanceAdaptiveCadence();
    void resetTimingHistory();
    void loseTiming();
    bool completeVariable(std::optional<Time> presented);
    Duration m_period;
    std::function<Time()> m_now;
    State m_state = State::Suspended;
    TimingMode m_timingMode = TimingMode::Fixed;
    // Software cadence uses actual begin times, not a fabricated vblank grid.
    std::optional<Time> m_variableBegan;
    // Only a valid actual presentation (never a timeout's fallback time).
    std::optional<Time> m_verifiedPresentation;
    bool m_hintAcceptedForFrame = false;
    Time m_next {}, m_deadline {}, m_frameTime {}, m_sampleTime {}, m_began {};
    // Unset without timestamps.
    std::optional<Time> m_vblank;
    bool m_punctual = true;
    Duration m_frameBudget {};
    Duration m_lateBudget;
    // Drops as soon as that frame leaves the window.
    Duration m_drawnBudget;
    std::deque<Duration> m_drawTimes;
    std::deque<std::pair<Time, Duration>> m_fullDrawTimes;
    // The next ideal decor slot, before rounding to a physical refresh. Carry
    // this phase to alternate e.g. two and three slots on a 144 Hz panel.
    Duration m_cap {}, m_interactiveCap {};
    // The ideal phase belongs to one cadence. Rebase at the last actual
    // frame when a different class is requested, not at an unrelated timer.
    Duration m_idealInterval {};
    std::optional<Time> m_ideal;
    bool m_hasCapAnchor = false;
    bool m_criticalDemand = false;
    bool m_criticalFrame = false;
    bool m_interactiveDemand = false;
    bool m_interactiveFrame = false;
    bool m_fullDemand = false;
    bool m_fullFrame = false;
    uint64_t m_requested = 0, m_consumed = 0, m_snapshot = 0;
    uint64_t m_serial = 0, m_frame = 0;
    std::deque<Pending> m_pending;
    std::optional<Time> m_landed;
    unsigned m_maxPending = 1;
    unsigned m_failures = 0;
    Stats m_stats;
};
} // namespace cutefish::render
#endif
