// Copyright 2026 phmqXPD (phmq.xpd@gmail.com)

#include "render/gpu_profile.h"

#include <cstdlib>
#include <format>
#include <utility>

#include "core/logging.h"
#include "render/egl_context.h"

namespace cutefish::render {

namespace {

constexpr int kLogEvery = 120;
// A frame the GPU is this far behind is dropped, not waited for.
constexpr size_t kMaxWaiting = 6;

} // namespace

GpuProfile::GpuProfile(EglContext &context)
    : m_timer(context)
    , m_enabled(std::getenv("CUTEFISH_GPU_PROFILE") != nullptr && m_timer.available())
{
}

GpuProfile::Run::Run(GpuProfile &profile)
    : m_profile(profile)
{
    if (m_profile.m_enabled)
        m_profile.m_stamps.push_back({m_profile.m_timer.mark(), nullptr});
}

void GpuProfile::Run::lap(const char *name)
{
    if (m_profile.m_enabled)
        m_profile.m_stamps.push_back({m_profile.m_timer.mark(), name});
}

void GpuProfile::frameEnded()
{
    if (!m_enabled)
        return;
    if (!m_stamps.empty())
        m_waiting.push_back(std::move(m_stamps));
    m_stamps.clear();
    // Oldest first: a frame counts once the GPU has reached its last stamp.
    while (!m_waiting.empty()) {
        std::vector<Stamp> &frame = m_waiting.front();
        if (!m_timer.reached(frame.back().mark)) {
            if (m_waiting.size() > kMaxWaiting)
                m_waiting.pop_front();
            break;
        }
        std::optional<GpuTimer::Time> previous;
        bool voided = false;
        std::vector<std::pair<const char *, double>> phases;
        for (const Stamp &stamp : frame) {
            const std::optional<GpuTimer::Time> at = m_timer.reached(stamp.mark);
            if (!at) {
                voided = true;
                break;
            }
            if (stamp.name && previous) {
                phases.push_back(
                        {stamp.name, std::chrono::duration<double, std::milli>(*at - *previous).count()});
            }
            previous = at;
        }
        if (!voided) {
            for (const auto &[name, milliseconds] : phases) {
                Total &total = m_totals[name];
                total.milliseconds += milliseconds;
                ++total.count;
            }
            ++m_frames;
        }
        m_waiting.pop_front();
    }
    if (m_frames >= kLogEvery) {
        std::string line;
        for (const auto &[name, total] : m_totals) {
            if (!line.empty())
                line += ", ";
            line += std::format("{} {:.2f} ms", name, total.milliseconds / m_frames);
        }
        CF_INFO(cfRender) << "gpu profile, " << m_frames << " frames drawn: " << line;
        m_totals.clear();
        m_frames = 0;
    }
}

} // namespace cutefish::render
