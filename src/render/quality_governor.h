// Copyright 2026 phmqXPD (phmq.xpd@gmail.com)

#ifndef CUTEFISH_RENDER_QUALITY_GOVERNOR_H_
#define CUTEFISH_RENDER_QUALITY_GOVERNOR_H_

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

#include "render/effect_level.h"
#include "render/renderer_choice.h"

namespace cutefish::render {

// The most resolution a backdrop blur may run at, as a share of its own
// choice: 1 leaves it be, below that it is capped. Read by backdropQuality.
inline float &backdropQualityCap()
{
    static float cap = 1.0f;
    return cap;
}

// The cap in force, which every effect's cheap form follows: the governor's own under
// Auto, none under Full, and under Performance never above the half resolution the
// governor's first step takes.
inline float effectiveQualityCap()
{
    switch (effectLevel()) {
    case EffectLevel::Full:
        return 1.0f;
    case EffectLevel::Performance:
        return std::min(backdropQualityCap(), 0.5f);
    case EffectLevel::Auto:
        break;
    }
    return backdropQualityCap();
}

// Whether the cheap forms of the effects (no halo around the glass, one ray through
// its lens) are in force.
inline bool effectsLite()
{
    return effectiveQualityCap() < 0.999f;
}

// Lowers the resolution the backdrop blurs run at when frames take long to
// draw, as a weak GPU asked for many glass surfaces at once (several windows
// and the launchpad) does, and puts it back after the screen has been still.
// The blurs are blurred already, so half the resolution costs a quarter of
// the fill for a difference that is hard to see; a stutter is not.
//
// A frame's cost is the time from its start to its draw being handed over
// (the swap waits for the GPU once it is behind). Three steps: full, half,
// a third; it steps back up after a long run of light frames, waiting longer
// each time it had to drop again soon after. CUTEFISH_NO_ADAPTIVE_BLUR=1 keeps it at full; CUTEFISH_BLUR_LOG=1
// prints each change.
class QualityGovernor
{
public:
    // `output` tells the displays apart: with two, one's start and the other's
    // draw are not one frame.
    void frameBegan(const void *output, double nowMs)
    {
        if (m_disabled)
            return;
        // Still for a while: what it was asked to give up goes back, the
        // next heavy stretch takes it again.
        if (m_level > 0 && m_lastAny >= 0 && nowMs - m_lastAny > kIdleMs) {
            setLevel(0, nowMs);
            m_recoverMs = kRecoverMs;
        }
        m_lastAny = nowMs;
        for (auto &begin : m_begins) {
            if (begin.first == output) {
                begin.second = nowMs;
                return;
            }
        }
        m_begins.emplace_back(output, nowMs);
    }

    void frameDrawn(const void *output, double nowMs)
    {
        if (m_disabled)
            return;
        double began = -1;
        for (const auto &begin : m_begins) {
            if (begin.first == output)
                began = begin.second;
        }
        if (began < 0)
            return;
        const double cost = nowMs - began;
        if (cost < 0 || cost > 1000)
            return;
        if (m_log)
            report(output, cost, nowMs);
        if (cost > kHeavyMs) {
            m_score = std::min(kScoreMax, m_score + 2);
            m_lightRun = 0;
        } else if (cost < kLightMs) {
            m_score = std::max(0, m_score - 1);
            ++m_lightRun;
        }
        if (m_score >= kDegradeScore && m_level < 2 && nowMs - m_changed > kStepMs) {
            // Heavy again soon after a step back up: that quality is more than
            // this GPU holds, so the next try waits longer (up to a minute).
            if (m_recoveredAt >= 0 && nowMs - m_recoveredAt < kRelapseMs)
                m_recoverMs = std::min(m_recoverMs * 2, kRecoverMaxMs);
            setLevel(m_level + 1, nowMs);
            m_score = kScoreMax / 4;
            return;
        }
        // A long run of light frames while still drawing (a video, a scroll):
        // give back one step, rather than keep the cap until the screen is
        // still. The run counts frames the cap itself made cheap, so a relapse
        // lengthens the wait before the next step up.
        if (m_level > 0 && m_lightRun >= kRecoverFrames && nowMs - m_changed > m_recoverMs) {
            setLevel(m_level - 1, nowMs);
            m_recoveredAt = nowMs;
        }
    }

    int level() const { return m_level; }

private:
    static constexpr double kHeavyMs = 11;
    static constexpr double kLightMs = 6;
    static constexpr double kIdleMs = 8000;
    static constexpr double kStepMs = 1500;
    static constexpr double kRecoverMs = 10000;
    static constexpr double kRecoverMaxMs = 60000;
    static constexpr double kRelapseMs = 4000;
    static constexpr int kRecoverFrames = 240;
    static constexpr int kScoreMax = 40;
    static constexpr int kDegradeScore = 30;

    // With the log on: each display's frames and their mean and worst cost,
    // every two seconds, to tell which of several is the slow one.
    void report(const void *output, double cost, double nowMs)
    {
        Stats *stats = nullptr;
        for (auto &entry : m_stats) {
            if (entry.output == output)
                stats = &entry;
        }
        if (!stats) {
            m_stats.push_back({output, nowMs, 0, 0, 0});
            stats = &m_stats.back();
        }
        ++stats->frames;
        stats->total += cost;
        stats->worst = std::max(stats->worst, cost);
        if (nowMs - stats->since < 2000)
            return;
        std::fprintf(stderr, "cutefish: output %p: %d frames in %.1f s, cost mean %.1f ms, worst %.1f ms\n", output,
                     stats->frames, (nowMs - stats->since) / 1000, stats->total / stats->frames, stats->worst);
        stats->since = nowMs;
        stats->frames = 0;
        stats->total = stats->worst = 0;
    }

    struct Stats {
        const void *output;
        double since;
        int frames;
        double total;
        double worst;
    };
    std::vector<Stats> m_stats;

    void setLevel(int level, double nowMs)
    {
        static const float caps[] = {1.0f, 0.5f, 0.34f};
        m_level = level;
        m_changed = nowMs;
        m_score = 0;
        m_lightRun = 0;
        backdropQualityCap() = caps[level];
        if (m_log)
            std::fprintf(stderr, "cutefish: backdrop blur resolution cap %.2f\n", double(caps[level]));
    }

    bool m_disabled = std::getenv("CUTEFISH_NO_ADAPTIVE_BLUR") != nullptr || safeMode();
    bool m_log = std::getenv("CUTEFISH_BLUR_LOG") != nullptr;
    int m_level = 0;
    int m_score = 0;
    int m_lightRun = 0;
    double m_recoverMs = kRecoverMs;
    double m_recoveredAt = -1;
    double m_lastAny = -1;
    std::vector<std::pair<const void *, double>> m_begins;
    double m_changed = -1e9;
};

inline QualityGovernor &qualityGovernor()
{
    static QualityGovernor governor;
    return governor;
}

} // namespace cutefish::render

#endif // CUTEFISH_RENDER_QUALITY_GOVERNOR_H_
