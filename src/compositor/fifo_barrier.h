// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace cutefish::compositor {

// Internal readiness constraint. Protocol advertisement and the display
// scheduler's non-tearing latch adapter are separate from this state.
class FifoBarrier
{
public:
    struct Commit {
        bool set = false;
        bool wait = false;
    };

    struct Ticket {
        uint64_t epoch;
        std::string output;
        uint64_t generation;
    };

    enum class Selection { Unchanged, PacerChanged, Cleared };

    void set()
    {
        m_active = true;
        ++m_epoch;
        m_output.reset();
    }

    bool active() const { return m_active; }

    bool blocks(const Commit &commit, bool synchronized, bool selectingPacer = false) const
    {
        return commit.wait && m_active && !synchronized && (m_output || selectingPacer);
    }

    // Loss of every eligible output allows early clearing for forward
    // progress. A different pacing output invalidates earlier tickets.
    Selection select(std::optional<std::string> output)
    {
        if (!m_active)
            return Selection::Unchanged;
        if (!output) {
            clear();
            return Selection::Cleared;
        }
        if (m_output == output)
            return Selection::Unchanged;
        m_output = std::move(output);
        ++m_epoch;
        return Selection::PacerChanged;
    }

    bool needsOpportunity(const std::string &output) const
    {
        return m_active && m_output == output;
    }

    std::optional<Ticket> capture(const std::string &output, uint64_t generation) const
    {
        if (!generation || !needsOpportunity(output))
            return std::nullopt;
        return Ticket {m_epoch, output, generation};
    }

    bool complete(const Ticket &ticket, const std::string &output, uint64_t generation)
    {
        if (!needsOpportunity(output) || ticket.epoch != m_epoch || ticket.output != output
            || ticket.generation != generation)
            return false;
        clear();
        return true;
    }

private:
    void clear()
    {
        m_active = false;
        m_output.reset();
        ++m_epoch;
    }

    bool m_active = false;
    uint64_t m_epoch = 0;
    std::optional<std::string> m_output;
};

} // namespace cutefish::compositor
