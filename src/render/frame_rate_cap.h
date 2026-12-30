// SPDX-License-Identifier: BSD-3-Clause

#ifndef CUTEFISH_RENDER_FRAME_RATE_CAP_H_
#define CUTEFISH_RENDER_FRAME_RATE_CAP_H_

namespace cutefish::render {

// One second is the longest decorative interval. Bounding before conversion
// also rejects NaN, infinity and reciprocals that would overflow a duration.
inline constexpr bool validFrameRateCap(double hz)
{
    return hz == 0 || (hz >= 1 && hz <= 1000);
}

} // namespace cutefish::render

#endif
