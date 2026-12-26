// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "display/display_types.h"

namespace cutefish::display {

// DisplayMode::flags carries DRM mode bits verbatim (`<drm_mode.h>`); the
// display layer does not depend on libdrm, so the bits it sets are named here.
inline constexpr uint32_t kModeFlagPositiveHsync = 0x1;
inline constexpr uint32_t kModeFlagNegativeHsync = 0x2;
inline constexpr uint32_t kModeFlagPositiveVsync = 0x4;
inline constexpr uint32_t kModeFlagNegativeVsync = 0x8;
inline constexpr uint32_t kModeFlagInterlace = 0x10;
inline constexpr uint32_t kModeFlagDoubleScan = 0x20;

// One user-requested timing, before blanking is generated for it.
struct CustomModeSpec {
    int width = 0;
    int height = 0;
    // Zero means the request did not name a rate and gets 60 Hz.
    int refreshMilliHz = 60000;

    friend bool operator==(const CustomModeSpec &, const CustomModeSpec &) = default;
};

// Accepts "1920x1200", "1920x1200@60" and "1920x1200@59.94". An explicit
// rate of zero, trailing garbage and sizes outside the sane range are
// rejected rather than guessed at.
std::optional<CustomModeSpec> parseCustomModeSpec(std::string_view text);

// Comma-, semicolon- or whitespace-separated specs, as in
// CUTEFISH_CUSTOM_MODES. Entries that do not parse are skipped: one typo in
// an environment variable must not keep the session from starting.
std::vector<CustomModeSpec> parseCustomModeSpecs(std::string_view text);

// The CUTEFISH_CUSTOM_MODES environment variable, parsed leniently.
std::vector<CustomModeSpec> customModeSpecsFromEnvironment();

// Sizes and rates a single generated timing may ask for. Deliberately wider
// than any current panel (the atomic test commit is what tells a mode the
// hardware cannot scan out), but bounded so a typo cannot ask KMS for a
// framebuffer of unbounded size.
bool isSaneCustomMode(int width, int height, int refreshMilliHz);

// VESA CVT reduced-blanking timing (version 1 constants, as in the kernel's
// drm_cvt_mode and wlroots' cvt.c), with one difference: the requested
// width and height are kept exactly instead of being rounded down to a
// multiple of eight, so 1366x768 stays 1366x768. The stored refresh is the
// rate the generated timings actually run at, rounded down to the 250 kHz
// clock step, as for EDID modes. A zero rate means 60 Hz.
std::optional<DisplayMode> makeCustomDisplayMode(int width, int height,
                                                 int refreshMilliHz = 60000);

// Vertical sync width in lines for the aspect ratio, from the CVT tables
// (4 for 4:3, 5 for 16:9, 6 for 16:10, 7 for 5:4 and 15:9, else 10).
int cvtVsyncWidth(int width, int height);

// The refresh the mode's clock and totals imply, in milli-Hz; 0 when the
// mode has no usable totals.
int derivedRefreshMilliHz(const DisplayMode &mode);

// Whether a mode that no connector advertised may still be driven: sane
// size and rate, progressive scan, plausible blanking, and a clock that
// agrees with the claimed refresh. The hardware gets the final word through
// the atomic test commit; this only keeps nonsense out of that commit.
bool isWellFormedCustomMode(const DisplayMode &mode);

// Appends the generated mode for every spec whose timing is not already in
// the list, as a native mode of the same timing would suppress the custom
// one.
void appendCustomDisplayModes(std::vector<DisplayMode> &modes,
                              const std::vector<CustomModeSpec> &specs);

} // namespace cutefish::display
