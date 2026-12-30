// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/output_scheduler.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace cutefish::render {

OutputScheduler::OutputScheduler(Duration period, std::function<Time()> now)
    : m_period(period)
    , m_now(std::move(now))
    , m_lateBudget(period / 3)
    , m_drawnBudget(period / 3)
{
    if (period <= Duration::zero())
        throw std::invalid_argument("nonpositive output period");
}

OutputScheduler::Time OutputScheduler::drawPoint(Time slot) const
{
    return m_vblank ? slot + (m_period - budget()) : slot;
}

OutputScheduler::Duration OutputScheduler::budget() const
{
    // A full repaint after cheap frames starts as early as the last one needed,
    // or its first frame would miss.
    if (!m_fullDemand)
        return drawBudget();
    const Duration slowest = fullRepaintDrawTime();
    if (slowest == Duration::zero())
        return drawBudget();
    return std::max(drawBudget(), std::clamp(slowest + kLatchMargin, m_period / 3, m_period));
}

OutputScheduler::Duration OutputScheduler::fullRepaintDrawTime() const
{
    const Time now = m_now();
    Duration slowest = Duration::zero();
    for (const auto &[done, took] : m_fullDrawTimes) {
        if (done + kFullRepaintMemory >= now)
            slowest = std::max(slowest, took);
    }
    return slowest;
}

OutputScheduler::Time OutputScheduler::slotAt(Time time) const
{
    auto slots = (time - *m_vblank) / m_period;
    if (*m_vblank + slots * m_period > time)
        --slots;
    return *m_vblank + slots * m_period;
}

void OutputScheduler::request(Reason reason, bool fullRepaint, bool critical)
{
    ++m_stats.requests;
    ++m_stats.reasons.at(static_cast<size_t>(reason));
    if (m_requested != m_consumed)
        ++m_stats.coalesced;
    ++m_requested;
    critical = critical || reason == Reason::Surface || reason == Reason::Startup
            || reason == Reason::Resume;
    const bool interactive = reason == Reason::InteractiveAnimation;
    const bool upgraded = (fullRepaint && !m_fullDemand) || (critical && !m_criticalDemand)
            || (interactive && !m_interactiveDemand && m_interactiveCap < m_cap);
    m_fullDemand = m_fullDemand || fullRepaint;
    m_criticalDemand = m_criticalDemand || critical;
    m_interactiveDemand = m_interactiveDemand || interactive;
    if (upgraded)
        reschedule();
    schedule();
}

void OutputScheduler::schedule()
{
    if (m_state != State::Idle || m_requested == m_consumed
        || m_timingMode == TimingMode::RecoveryRequired)
        return;
    // Demand before the draw point waits for it; later demand is drawn at once.
    const Time now = m_now();
    if (m_timingMode != TimingMode::Fixed) {
        // No future vblank grid exists in a variable epoch. At most one
        // image is pending and the kernel owns the physical refresh bounds.
        m_deadline = std::max(now, m_next);
        if (!m_criticalDemand && m_variableBegan)
            m_deadline = std::max(m_deadline, *m_variableBegan + demandInterval());
        m_state = State::Scheduled;
        return;
    }
    m_deadline = std::max(now, drawPoint(m_next));
    // A full repaint from idle past the draw point would miss the vblank, so it
    // starts at the next one.
    if (m_vblank && m_fullDemand && m_next < slotAt(now)
        && now > drawPoint(slotAt(now)) + kWakeupSlack) {
        m_deadline = drawPoint(slotAt(now) + m_period);
    }
    m_deadline = cappedDeadline(m_deadline);
    m_state = State::Scheduled;
}

void OutputScheduler::reschedule()
{
    if (m_state == State::Scheduled) {
        m_state = State::Idle;
        schedule();
    }
}

void OutputScheduler::setFrameIntervalCap(Duration interval, std::optional<Duration> interactive)
{
    interval = std::max(Duration::zero(), interval);
    const auto interactiveInterval = std::min(interval, std::max(Duration::zero(), interactive.value_or(interval)));
    if (m_cap == interval && m_interactiveCap == interactiveInterval)
        return;
    m_cap = interval;
    m_interactiveCap = interactiveInterval;
    m_ideal.reset();
    m_idealInterval = demandInterval();
    if (m_timingMode == TimingMode::Fixed && m_hasCapAnchor && m_idealInterval > m_period)
        m_ideal = m_frameTime + m_idealInterval;
    reschedule();
}

OutputScheduler::Time OutputScheduler::cappedDeadline(Time deadline) const
{
    const auto interval = demandInterval();
    if (m_criticalDemand || !m_hasCapAnchor || interval <= m_period)
        return deadline;
    const Time ideal = m_ideal && m_idealInterval == interval ? *m_ideal : m_frameTime + interval;
    // Without measured vblanks, the timer itself supplies the cadence.
    if (!m_vblank)
        return std::max(deadline, ideal);
    // Nearest refresh, not ceil: two rounded 60 Hz periods may be a few
    // nanoseconds longer than a rounded 30 Hz period, or vice versa.
    const Time slot = slotAt(ideal + m_period / 2);
    return std::max(deadline, drawPoint(slot));
}

void OutputScheduler::settle()
{
    if (m_state != State::Idle && m_state != State::FlipPending)
        return;
    m_state = throttled() ? State::FlipPending : State::Idle;
    schedule();
}

void OutputScheduler::setMaxPendingFrames(unsigned count)
{
    m_maxPending = std::max(1u, count);
    settle();
}

void OutputScheduler::resetTimingHistory()
{
    m_landed.reset();
    m_vblank.reset();
    m_ideal.reset();
    m_hasCapAnchor = false;
    m_variableBegan.reset();
    m_verifiedPresentation.reset();
    m_drawTimes.clear();
    m_fullDrawTimes.clear();
    m_drawnBudget = m_lateBudget = m_period / 3;
}

void OutputScheduler::setPeriod(Duration period)
{
    if (period <= Duration::zero())
        throw std::invalid_argument("nonpositive output period");
    if (m_timingMode != TimingMode::Fixed) {
        if (period != m_period) {
            m_period = period;
            loseTiming();
        }
        return;
    }

    // The fixed scheduler's existing behavior.
    m_period = period;
    m_drawTimes.clear();
    m_drawnBudget = m_lateBudget = period / 3;
    m_vblank.reset();
    m_ideal.reset();
    m_hasCapAnchor = false;
    reschedule();
}

bool OutputScheduler::canChangeTimingHint(uint64_t frame, bool adaptive) const
{
    return frame && frame == m_frame && m_state == State::Rendering && m_pending.empty()
            && !m_hintAcceptedForFrame
            && m_timingMode == (adaptive ? TimingMode::Fixed : TimingMode::Adaptive);
}

bool OutputScheduler::acceptTimingHint(uint64_t frame, bool adaptive)
{
    if (!canChangeTimingHint(frame, adaptive))
        return false;
    const auto trusted = m_timingMode == TimingMode::Fixed ? m_vblank : m_verifiedPresentation;
    resetTimingHistory();
    m_verifiedPresentation = trusted;
    m_timingMode = adaptive ? TimingMode::Adaptive : TimingMode::FixedReanchor;
    m_hintAcceptedForFrame = true;
    // The accepted image has already begun. Keep its demand snapshot and
    // token, but rebase future work on when it really started.
    m_variableBegan = m_began;
    m_next = m_began + m_period;
    return true;
}

bool OutputScheduler::establishFixedTiming()
{
    if (m_state == State::Rendering || !m_pending.empty())
        return false;
    resetTimingHistory();
    m_timingMode = TimingMode::FixedReanchor;
    m_hintAcceptedForFrame = false;
    m_next = m_now();
    m_failures = 0;
    reschedule();
    settle();
    return true;
}

std::optional<OutputScheduler::TimingMode> OutputScheduler::frameTiming(uint64_t frame) const
{
    if (!frame)
        return std::nullopt;
    if (frame == m_frame && m_state == State::Rendering)
        return m_timingMode;
    const auto it = std::find_if(m_pending.begin(), m_pending.end(), [frame](const auto &p) {
        return p.frame == frame;
    });
    return it != m_pending.end() ? std::optional(it->timing) : std::nullopt;
}

void OutputScheduler::loseTiming()
{
    if (m_timingMode == TimingMode::RecoveryRequired)
        return;
    m_timingMode = TimingMode::RecoveryRequired;
    resetTimingHistory();
    ++m_stats.timingRecoveries;
    // The platform must establish fixed timing before another image is
    // begun. Preserve any outstanding demand and ensure the uncertain image
    // is repainted even if no client happens to submit another commit.
    if (m_state == State::Scheduled || (m_state == State::FlipPending && m_pending.empty()))
        m_state = State::Idle;
    request(Reason::Resume, true, true);
}

void OutputScheduler::resume()
{
    if (m_state != State::Suspended || m_timingMode == TimingMode::RecoveryRequired)
        return;
    m_next = m_now();
    m_failures = 0;
    m_state = State::Idle;
    request(m_serial ? Reason::Resume : Reason::Startup);
}

void OutputScheduler::suspend()
{
    m_state = State::Suspended;
    m_frame = 0;
    m_pending.clear();
    // A display may have lost mastership or changed timing. The optional
    // adaptive path must explicitly confirm a new fixed mode on resume.
    if (m_timingMode != TimingMode::Fixed)
        m_timingMode = TimingMode::RecoveryRequired;
    resetTimingHistory();
    m_hintAcceptedForFrame = false;
    m_fullDemand = m_fullFrame = false;
    m_criticalDemand = m_criticalFrame = false;
    m_interactiveDemand = m_interactiveFrame = false;
}

std::optional<OutputScheduler::Time> OutputScheduler::deadline() const
{
    if (m_state == State::Scheduled)
        return m_deadline;
    return std::nullopt;
}

uint64_t OutputScheduler::begin()
{
    const auto now = m_now();
    const bool fixed = m_timingMode == TimingMode::Fixed;
    if (m_state != State::Scheduled
        || (fixed ? now + kWakeupSlack <= m_deadline : now < m_deadline))
        return 0;
    // Variable pacing uses a strict software deadline (the platform should
    // round its timer UP), and permits exactly one image in flight.
    if ((!fixed && throttled()) || (fixed && behindPendingFrame(now))) {
        m_state = State::FlipPending;
        return 0;
    }
    // Save the ideal target chosen with the previous frame's anchor before
    // replacing m_frameTime below. A class change must carry its first
    // rounded-slot residual into the new cadence just like a steady one.
    const auto interval = demandInterval();
    const auto ideal = m_hasCapAnchor && interval > m_period
            ? std::optional(m_ideal && m_idealInterval == interval ? *m_ideal : m_frameTime + interval)
            : std::nullopt;
    m_snapshot = m_requested;
    m_began = now;
    m_frame = ++m_serial;
    m_state = State::Rendering;
    m_hintAcceptedForFrame = false;
    if (!fixed) {
        m_frameTime = now;
        if (m_timingMode != TimingMode::Adaptive)
            m_variableBegan = now;
    } else if (m_vblank) {
        // A wakeup up to kWakeupSlack early still draws for the slot it was
        // scheduled in.
        m_frameTime = slotAt(std::max(now, m_deadline));
    } else {
        // Preserve the nominal phase for ordinary jitter; skip all missed slots.
        m_frameTime = m_deadline + ((now - m_deadline) / m_period) * m_period;
    }
    // Demand drawn at once, early in a slot, shows the moment it was drawn.
    m_sampleTime = fixed ? std::min(drawPoint(m_frameTime), std::max(now, m_deadline)) : now;
    m_punctual = !fixed || !m_vblank || now <= drawPoint(m_frameTime) + kWakeupSlack;
    m_frameBudget = budget();
    m_hasCapAnchor = fixed;
    m_criticalFrame = m_criticalDemand;
    m_interactiveFrame = m_interactiveDemand;
    m_criticalDemand = m_interactiveDemand = false;
    if (fixed && interval > m_period) {
        // Critical work and missed cadences start fresh. A long idle does
        // not accumulate a debt of frames to catch up.
        const bool onCadence = !m_criticalFrame && ideal
                && *ideal >= m_frameTime - m_period && *ideal <= m_frameTime + m_period;
        m_ideal = (onCadence ? *ideal : m_frameTime) + interval;
    } else {
        m_ideal.reset();
    }
    m_idealInterval = interval;
    m_fullFrame = m_fullDemand;
    m_fullDemand = false;
    if (m_timingMode != TimingMode::Adaptive)
        m_next = m_frameTime + m_period;
    return m_frame;
}

void OutputScheduler::advanceAdaptiveCadence()
{
    if (m_timingMode == TimingMode::Adaptive) {
        m_variableBegan = m_began;
        m_next = m_began + m_period;
    }
}

bool OutputScheduler::submitted(uint64_t frame, bool budgetSample)
{
    if (!frame || frame != m_frame || m_state != State::Rendering)
        return false;
    advanceAdaptiveCadence();
    m_consumed = m_snapshot; // Re-entrant requests after begin remain outstanding.
    m_pending.push_back({frame, m_frameTime + m_period, !m_pending.empty(), m_began, m_punctual,
                         m_fullFrame, m_frameBudget, std::nullopt, m_timingMode, budgetSample});
    m_frame = 0;
    m_hintAcceptedForFrame = false;
    m_failures = 0;
    // Outstanding demand is served in the next slot, whether or not this frame
    // has landed by then, up to the display's limit.
    m_state = State::Idle;
    settle();
    return true;
}

bool OutputScheduler::complete(uint64_t frame, std::optional<Time> presented)
{
    if (!frame || m_pending.empty() || frame != m_pending.front().frame
        || m_state == State::Suspended) {
        ++m_stats.staleCompletions;
        return false;
    }
    if (m_pending.front().timing != TimingMode::Fixed
        || m_timingMode == TimingMode::RecoveryRequired)
        return completeVariable(presented);
    const auto now = m_now();
    const Time landed = presented && *presented <= now ? *presented : now;
    // A queued frame waits for the flip ahead of it; counting that as a miss
    // would pin the budget at the full period.
    Time expected = m_pending.front().aimed;
    if (m_pending.front().queued && m_landed)
        expected = std::max(expected, *m_landed + m_period);
    const bool missed = landed >= expected + m_period / 2;
    m_landed = landed;
    if (missed && m_pending.front().punctual)
        ++m_stats.missed;
    else if (missed)
        ++m_stats.lateDemand;
    if (presented && *presented <= now) {
        // A late frame moves the draw point earlier and on-time ones win it
        // back over about twenty frames; frames begun late or slower than their
        // budget do not count.
        const Pending &front = m_pending.front();
        const bool overran = front.took && *front.took + kLatchMargin > front.budget;
        if (front.budgetSample) {
            if (missed && front.punctual && !overran)
                m_lateBudget = std::min(m_period, drawBudget() * 2);
            else if (m_lateBudget > m_period / 3)
                m_lateBudget = std::max(m_period / 3, m_lateBudget - m_period / 30);
        }
        m_vblank = *presented;
        m_next = slotAt(m_next + m_period / 2);
        // A frame that waited for a late one is drawn for the slot it landed in.
        m_next = std::max(m_next, slotAt(now));
        if (m_state == State::Scheduled)
            m_deadline = cappedDeadline(std::max(now, drawPoint(m_next)));
    }
    m_pending.pop_front();
    settle(); // Only outstanding demand; never creates demand itself.
    return true;
}

bool OutputScheduler::completeUnmeasured(uint64_t frame)
{
    if (!frame || m_pending.empty() || frame != m_pending.front().frame
        || m_state == State::Suspended) {
        ++m_stats.staleCompletions;
        return false;
    }
    if (m_pending.front().timing != TimingMode::Fixed
        || m_timingMode == TimingMode::RecoveryRequired)
        return completeVariable(std::nullopt);

    // The previous measured flip remains the last vblank anchor. Its
    // landing time, however, is no longer evidence of when this frame
    // reached the CRTC, so do not use it for subsequent queued-frame misses.
    m_landed.reset();
    m_pending.pop_front();
    settle();
    return true;
}

bool OutputScheduler::completeVariable(std::optional<Time> presented)
{
    const auto now = m_now();
    const Pending front = m_pending.front();
    // Caller has already checked order/token. Retire this precise token
    // without inventing a timestamp when its event was lost or implausible.
    m_pending.pop_front();
    const bool valid = m_timingMode != TimingMode::RecoveryRequired && presented
            && *presented >= front.began && *presented <= now
            && (!m_verifiedPresentation || *presented > *m_verifiedPresentation);
    if (!valid) {
        loseTiming();
        settle();
        return false;
    }
    m_verifiedPresentation = *presented;
    m_landed = *presented;
    // A long variable interval is not a missed fixed slot. Never tune the
    // fixed draw-point budget with these intervals, nor synthesize vblanks.
    if (front.timing == TimingMode::FixedReanchor) {
        m_timingMode = TimingMode::Fixed;
        m_vblank = *presented;
        m_next = std::max(*presented, slotAt(now));
        m_frameTime = *presented - m_period;
        m_hasCapAnchor = true;
        m_idealInterval = demandInterval();
        if (m_idealInterval > m_period)
            m_ideal = m_frameTime + m_idealInterval;
        m_variableBegan.reset();
        m_verifiedPresentation.reset();
    }
    settle();
    return true;
}

bool OutputScheduler::behindPendingFrame(Time now) const
{
    if (!m_vblank || m_pending.empty())
        return false;
    // A pending frame past its own vblank, or aimed at it, takes it first.
    const Time aimed = m_pending.back().aimed;
    return aimed <= now || aimed > slotAt(now) + m_period / 2;
}

OutputScheduler::DrawCompletionStats OutputScheduler::drawCompletionStats() const
{
    // A query is cold-path only, reusing the bounded scheduler window.
    // No additional allocation, timing query, or per-frame bookkeeping.
    DrawCompletionStats result;
    result.samples = m_drawTimes.size();
    if (!result.samples)
        return result;
    std::array<Duration, kDrawTimeWindow> ordered;
    std::copy(m_drawTimes.begin(), m_drawTimes.end(), ordered.begin());
    std::sort(ordered.begin(), ordered.begin() + result.samples);
    const auto rank = [&](size_t percentile) {
        // Nearest rank: ceil(N * percentile / 100), converted to a zero-based index.
        return ordered[(result.samples * percentile + 99) / 100 - 1];
    };
    result.p50 = rank(50);
    result.p95 = rank(95);
    return result;
}

void OutputScheduler::drawn(uint64_t frame, Time done)
{
    const auto it = std::find_if(m_pending.begin(), m_pending.end(), [frame](const auto &p) {
        return p.frame == frame;
    });
    if (it == m_pending.end() || !it->budgetSample || done < it->began)
        return;
    it->took = done - it->began;
    // The draw point moves early enough for the slowest recent frame.
    m_drawTimes.push_back(done - it->began);
    if (m_drawTimes.size() > kDrawTimeWindow)
        m_drawTimes.pop_front();
    if (it->fullRepaint) {
        m_fullDrawTimes.emplace_back(done, done - it->began);
        while (m_fullDrawTimes.front().first + kFullRepaintMemory < done)
            m_fullDrawTimes.pop_front();
    }
    const Duration slowest = *std::max_element(m_drawTimes.begin(), m_drawTimes.end());
    m_drawnBudget = std::clamp(slowest + kLatchMargin, m_period / 3, m_period);
}

void OutputScheduler::skipped(uint64_t frame, SkipKind kind)
{
    if (!frame || frame != m_frame || m_state != State::Rendering)
        return;
    if (m_hintAcceptedForFrame) {
        // A frame which changed KMS timing cannot become callback-only.
        m_hintAcceptedForFrame = false;
        m_frame = 0;
        m_state = State::Idle;
        loseTiming();
        return;
    }
    // A peer's broadcast may wake this output without touching any local
    // pixels or servicing any callback. Charging it a variable interval
    // delays the next actual local frame without a presentation to pace.
    // If selection itself requested more work, retain the normal cooldown
    // to keep a reentrant producer from spinning on empty checks.
    if (kind == SkipKind::Serviced || m_requested != m_snapshot)
        advanceAdaptiveCadence();
    m_consumed = m_snapshot;
    m_frame = 0;
    ++m_stats.skips;
    m_state = State::Idle;
    settle();
}

void OutputScheduler::failed(uint64_t frame)
{
    if (!frame)
        return;
    if (frame == m_frame && m_state == State::Rendering) {
        // This snapshot was never consumed. Its retry (still subject to the
        // existing failure backoff) retains its priority and repaint budget.
        advanceAdaptiveCadence();
        m_criticalDemand = m_criticalDemand || m_criticalFrame;
        m_interactiveDemand = m_interactiveDemand || m_interactiveFrame;
        m_fullDemand = m_fullDemand || m_fullFrame;
        m_frame = 0;
        m_state = State::Idle;
        if (std::exchange(m_hintAcceptedForFrame, false)) {
            ++m_stats.failures;
            loseTiming();
            return;
        }
    } else {
        const auto it = std::find_if(m_pending.begin(), m_pending.end(), [frame](const auto &p) {
            return p.frame == frame;
        });
        if (it == m_pending.end())
            return;
        const auto timing = it->timing;
        m_pending.erase(it);
        if (timing != TimingMode::Fixed || m_timingMode == TimingMode::RecoveryRequired) {
            ++m_stats.failures;
            loseTiming();
            settle();
            return;
        }
    }
    ++m_stats.failures;
    const auto backoff = std::chrono::milliseconds(50 * (1u << std::min(m_failures++, 5u)));
    m_next = std::max(m_next, m_now() + backoff);
    // A pending frame can fail with another request already scheduled.
    // Its previously computed deadline must not bypass the new backoff.
    reschedule();
    settle();
}
} // namespace cutefish::render
