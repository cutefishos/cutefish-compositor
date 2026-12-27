// SPDX-License-Identifier: BSD-3-Clause

#ifndef CUTEFISH_BACKEND_DRM_DRM_FLIP_TIMESTAMP_H_
#define CUTEFISH_BACKEND_DRM_DRM_FLIP_TIMESTAMP_H_

#include <chrono>
#include <cstdint>
#include <optional>
#include <xf86drmMode.h>

namespace cutefish::backend {

using NativeFlipTime = std::chrono::steady_clock::time_point;

enum class FlipTimestampStatus { Invalid, Reached, Future };

struct FlipTimestamp {
    FlipTimestampStatus status = FlipTimestampStatus::Invalid;
    std::optional<NativeFlipTime> stamp;
};

// KMS may timestamp the first active scanline rather than the instant the
// page-flip event was delivered. During blanking that phase is in the future.
// For progressive fixed timing, the whole nominal vertical blank is an
// upper envelope. VRR can extend the front porch; with no reliable minimum
// refresh range, one nominal period is a conservative phase-trust policy,
// not a guarantee of the maximum variable blanking or the driver's behavior.
inline std::optional<std::chrono::nanoseconds>
nativeFlipFuturePhaseBound(const drmModeModeInfo &mode, bool variableRefresh)
{
    if (!mode.clock || !mode.hdisplay || mode.htotal < mode.hdisplay
        || !mode.vdisplay || mode.vtotal <= mode.vdisplay
        || (mode.flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN)) || mode.vscan > 1)
        return std::nullopt;

    const uint64_t lines = variableRefresh ? mode.vtotal : mode.vtotal - mode.vdisplay;
    // htotal/vtotal are 16-bit and the pixel clock is in kHz. Calculate
    // the exact rational duration rounded up to nanoseconds, not a rounded
    // line duration multiplied by the number of lines. The product fits
    // uint64_t and the result fits chrono::nanoseconds even at clock == 1.
    const uint64_t numerator = uint64_t(mode.htotal) * lines * 1000000u;
    return std::chrono::nanoseconds(numerator / mode.clock + (numerator % mode.clock != 0));
}

// Classify the exact native stamp against the first kernel receipt. A caller
// must not substitute the time of a deferred continuation for receivedAt.
// The typed overload is for a raw stamp already decoded with valid usec.
// None of the timing verdicts grants ownership of a framebuffer: the caller
// separately validates the event's exact token, native authority and image.
inline FlipTimestamp classifyNativeFlipTimestamp(
        bool monotonicClock, std::optional<NativeFlipTime> stamp,
        std::optional<NativeFlipTime> submitStarted, std::optional<NativeFlipTime> receivedAt,
        std::optional<NativeFlipTime> lastPresented, const drmModeModeInfo &mode,
        bool variableRefresh, std::optional<NativeFlipTime> deadline = std::nullopt)
{
    using namespace std::chrono;
    if (!monotonicClock || !stamp || !submitStarted || !receivedAt
        || *stamp <= NativeFlipTime() || *submitStarted <= NativeFlipTime()
        || *receivedAt < *submitStarted
        || *stamp != floor<microseconds>(*stamp)
        || *stamp < floor<microseconds>(*submitStarted)
        || (lastPresented && *stamp <= *lastPresented)
        || (deadline && *stamp > *deadline))
        return {};

    if (*stamp <= *receivedAt)
        return {FlipTimestampStatus::Reached, stamp};

    const auto bound = nativeFlipFuturePhaseBound(mode, variableRefresh);
    if (bound && *stamp - *receivedAt <= *bound)
        return {FlipTimestampStatus::Future, stamp};
    return {};
}

inline FlipTimestamp classifyNativeFlipTimestamp(
        bool monotonicClock, uint32_t seconds, uint32_t microseconds,
        std::optional<NativeFlipTime> submitStarted, std::optional<NativeFlipTime> receivedAt,
        std::optional<NativeFlipTime> lastPresented, const drmModeModeInfo &mode,
        bool variableRefresh, std::optional<NativeFlipTime> deadline = std::nullopt)
{
    if (microseconds >= 1000000u)
        return {};
    const auto stamp = NativeFlipTime(std::chrono::seconds(seconds)
                                     + std::chrono::microseconds(microseconds));
    return classifyNativeFlipTimestamp(monotonicClock, stamp, submitStarted, receivedAt,
                                       lastPresented, mode, variableRefresh, deadline);
}

// Modulo-32-bit KMS sequence advancement. Zero alone cannot establish a
// native clock, but is a valid wrap after an advancing nonzero sequence.
inline bool nativeFlipSequenceAdvances(uint32_t sequence, std::optional<uint32_t> last)
{
    if (!last)
        return sequence != 0;
    const uint32_t step = sequence - *last;
    return step != 0 && step < 0x80000000u;
}

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_DRM_FLIP_TIMESTAMP_H_
