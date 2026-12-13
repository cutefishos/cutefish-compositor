// Copyright 2026 phmqXPD (phmq.xpd@gmail.com)

#ifndef CUTEFISH_RENDER_GPU_PROFILE_H_
#define CUTEFISH_RENDER_GPU_PROFILE_H_

#include <chrono>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "render/gpu_timer.h"

namespace cutefish::render {

class EglContext;

// Where a frame's GPU time goes, by the phases a draw names. Off unless
// CUTEFISH_GPU_PROFILE is set, and then a timestamp per phase, read a frame or two
// later; every few seconds the log has the average per frame:
//   gpu profile, 120 frames: capture 0.12 ms, blur 0.20 ms, aura 0.35 ms, glass 0.80 ms
// Run it with `intel_gpu_top` beside it to see the engines as well.
class GpuProfile
{
public:
    explicit GpuProfile(EglContext &context);

    bool enabled() const { return m_enabled; }

    // The stamps of one draw. The time since the stamp before is the phase `name`.
    class Run
    {
    public:
        explicit Run(GpuProfile &profile);
        // `name` is a string that outlives the profile (a literal).
        void lap(const char *name);

    private:
        GpuProfile &m_profile;
    };

    // Once a frame, with the context current.
    void frameEnded();

private:
    struct Stamp {
        GpuTimer::Mark mark;
        const char *name = nullptr; // null: a draw starts here
    };
    struct Total {
        double milliseconds = 0;
        int count = 0;
    };

    void add(const char *name);

    GpuTimer m_timer;
    bool m_enabled = false;
    std::vector<Stamp> m_stamps;
    // Frames whose stamps the GPU has not reached yet.
    std::deque<std::vector<Stamp>> m_waiting;
    std::map<std::string, Total> m_totals;
    int m_frames = 0;
};

} // namespace cutefish::render

#endif // CUTEFISH_RENDER_GPU_PROFILE_H_
