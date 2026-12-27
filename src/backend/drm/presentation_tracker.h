// Copyright 2014 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/ozone/platform/drm/gpu/page_flip_request.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a
#pragma once

#include <map>

#include "render/presentation.h"

namespace cutefish::backend {

class PresentationTracker
{
public:
    PresentationTracker() = default;
    PresentationTracker(const PresentationTracker&) = delete;
    PresentationTracker& operator=(const PresentationTracker&) = delete;

    void submitted(uint64_t token, render::PresentationSubmission submission,
                   bool unknownRefresh = false)
    {
        // Duplicate cookies cannot acquire another participation or discard
        // the existing selection. Only a new native token enters the tracker.
        if (!m_closing)
            m_pending.try_emplace(token, std::move(submission), m_sequence, unknownRefresh);
    }

    void discontinuity()
    {
        auto next = std::make_shared<SequenceEpoch>();
        next->previous = m_sequence;
        m_sequence = std::move(next);
    }

    bool complete(uint64_t token, uint32_t seconds, uint32_t microseconds, uint32_t sequence,
                  bool monotonic, double refreshHz,
                  const std::shared_ptr<render::PresentationOutput>& output)
    {
        auto entry = m_pending.extract(token);
        if (!entry)
            return false;
        render::PresentationResult result;
        result.presented = monotonic && microseconds < 1000000;
        result.seconds = seconds;
        result.nanoseconds = microseconds < 1000000 ? microseconds * 1000u : 0;
        result.sequence = entry.mapped().sequence->extend(sequence).value_or(sequence);
        // Presentation-time v1 requires zero for variable refresh. Preserve
        // the mode of this submission, not the hint in force at delivery.
        result.refresh = entry.mapped().unknownRefresh ? 0 : render::refreshInterval(refreshHz);
        result.flags = render::PresentationResult::Vsync | render::PresentationResult::HwClock |
            render::PresentationResult::HwCompletion;
        result.output = output;
        entry.mapped().submission.complete(result);
        return true;
    }

    void abandon()
    {
        auto pending = std::exchange(m_pending, {});
        for (auto& [token, submission] : pending)
            submission.submission.complete({});
    }

    void abandon(uint64_t token)
    {
        if (auto entry = m_pending.extract(token))
            entry.mapped().submission.complete({});
    }

    ~PresentationTracker()
    {
        // Abandonment invokes callbacks; they must not re-enroll a dying
        // tracker's tokens while its member map is being destroyed.
        m_closing = true;
        abandon();
    }

private:
    struct SequenceEpoch {
        render::PresentationSequence counter;
        std::shared_ptr<SequenceEpoch> previous;

        std::optional<uint64_t> extend(uint32_t value)
        {
            if (previous) {
                counter = previous->counter;
                counter.reset();
                previous.reset();
            }
            return counter.extend(value);
        }
    };

    struct Pending {
        Pending(render::PresentationSubmission selection, std::shared_ptr<SequenceEpoch> epoch,
                bool unknown)
            : submission(std::move(selection).accept()), sequence(std::move(epoch)),
              unknownRefresh(unknown)
        {
        }

        render::PresentationSubmission::Accepted submission;
        std::shared_ptr<SequenceEpoch> sequence;
        bool unknownRefresh = false;
    };

    std::shared_ptr<SequenceEpoch> m_sequence = std::make_shared<SequenceEpoch>();
    std::map<uint64_t, Pending> m_pending;
    bool m_closing = false;
};

} // namespace cutefish::backend
