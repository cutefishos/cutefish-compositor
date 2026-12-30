// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "display/custom_mode.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>

namespace cutefish::display {
namespace {

// CVT reduced blanking v1: fixed horizontal blanking and sync, a three-line
// vertical front porch, at least 460 us of vertical blanking, and a minimum
// six-line vertical back porch.
constexpr int kHorizontalBlank = 160;
constexpr int kHorizontalSync = 32;
constexpr int kVerticalFrontPorch = 3;
constexpr int kVerticalBackPorchMinimum = 6;
constexpr double kMinimumVerticalBlankMicroseconds = 460.0;
constexpr int kClockStepKHz = 250;
constexpr int kMaximumPixelClockKHz = 2000000;

constexpr int kMinimumDimension = 16;
constexpr int kMaximumDimension = 16384;
constexpr int kMinimumRefreshMilliHz = 10000;
constexpr int kMaximumRefreshMilliHz = 1000000;
constexpr int kDefaultRefreshMilliHz = 60000;

std::string_view trimmed(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r'
                             || text.back() == '\n'))
        text.remove_suffix(1);
    return text;
}

// A run of decimal digits at the head of `text`; nullopt when there is none
// or the value overflows int.
std::optional<std::pair<int, std::string_view>> takeNumber(std::string_view text)
{
    long long value = 0;
    size_t count = 0;
    while (count < text.size() && text[count] >= '0' && text[count] <= '9') {
        value = value * 10 + (text[count] - '0');
        if (value > 100000000)
            return std::nullopt;
        ++count;
    }
    if (count == 0)
        return std::nullopt;
    return std::pair {int(value), text.substr(count)};
}

std::string refreshName(int refreshMilliHz)
{
    if (refreshMilliHz % 1000 == 0)
        return std::to_string(refreshMilliHz / 1000);
    std::string text = std::format("{:.3f}", refreshMilliHz / 1000.0);
    while (!text.empty() && text.back() == '0')
        text.pop_back();
    if (!text.empty() && text.back() == '.')
        text.pop_back();
    return text;
}

} // namespace

bool isSaneCustomMode(int width, int height, int refreshMilliHz)
{
    return width >= kMinimumDimension && width <= kMaximumDimension
            && height >= kMinimumDimension && height <= kMaximumDimension
            && int64_t(width) * height <= int64_t(kMaximumDimension) * kMaximumDimension
            && refreshMilliHz >= kMinimumRefreshMilliHz
            && refreshMilliHz <= kMaximumRefreshMilliHz;
}

std::optional<CustomModeSpec> parseCustomModeSpec(std::string_view text)
{
    text = trimmed(text);
    const size_t separator = text.find_first_of("xX");
    if (separator == std::string_view::npos)
        return std::nullopt;
    const auto width = takeNumber(text.substr(0, separator));
    if (!width || !width->second.empty())
        return std::nullopt;
    const std::string_view rest = text.substr(separator + 1);
    const auto height = takeNumber(rest);
    if (!height)
        return std::nullopt;
    CustomModeSpec spec;
    spec.width = width->first;
    spec.height = height->first;
    std::string_view tail = height->second;
    if (!tail.empty()) {
        if (tail.front() != '@')
            return std::nullopt;
        const auto whole = takeNumber(tail.substr(1));
        if (!whole)
            return std::nullopt;
        tail = whole->second;
        int milliHz = whole->first * 1000;
        if (!tail.empty() && tail.front() == '.') {
            const auto fraction = takeNumber(tail.substr(1));
            const size_t digits = fraction ? tail.size() - 1 - fraction->second.size() : 4;
            if (!fraction || digits == 0 || digits > 3)
                return std::nullopt;
            int part = fraction->first;
            for (size_t scale = digits; scale < 3; ++scale)
                part *= 10;
            milliHz += part;
            tail = fraction->second;
        }
        if (whole->first == 0 && milliHz == 0)
            return std::nullopt;
        spec.refreshMilliHz = milliHz;
        tail = trimmed(tail);
    }
    if (!tail.empty() || !isSaneCustomMode(spec.width, spec.height, spec.refreshMilliHz))
        return std::nullopt;
    return spec;
}

std::vector<CustomModeSpec> parseCustomModeSpecs(std::string_view text)
{
    std::vector<CustomModeSpec> result;
    size_t begin = 0;
    while (begin <= text.size()) {
        const size_t end = text.find_first_of(",; \t", begin);
        const std::string_view token =
                text.substr(begin, (end == std::string_view::npos ? text.size() : end) - begin);
        if (const auto spec = parseCustomModeSpec(token))
            result.push_back(*spec);
        if (end == std::string_view::npos)
            break;
        begin = end + 1;
    }
    return result;
}

std::vector<CustomModeSpec> customModeSpecsFromEnvironment()
{
    const char *value = std::getenv("CUTEFISH_CUSTOM_MODES");
    return value ? parseCustomModeSpecs(value) : std::vector<CustomModeSpec> {};
}

int cvtVsyncWidth(int width, int height)
{
    const auto aspect = [width, height](int numerator, int denominator) {
        return height % denominator == 0 && int64_t(height) * numerator / denominator == width
                && int64_t(height) * numerator % denominator == 0;
    };
    if (aspect(4, 3))
        return 4;
    if (aspect(16, 9))
        return 5;
    if (aspect(16, 10))
        return 6;
    if (aspect(5, 4) || aspect(15, 9))
        return 7;
    return 10;
}

int derivedRefreshMilliHz(const DisplayMode &mode)
{
    if (mode.pixelClockKHz <= 0 || mode.horizontalTotal <= 0 || mode.verticalTotal <= 0)
        return 0;
    const double total = double(mode.horizontalTotal) * mode.verticalTotal;
    return int(std::llround(double(mode.pixelClockKHz) * 1000000.0 / total));
}

std::optional<DisplayMode> makeCustomDisplayMode(int width, int height, int refreshMilliHz)
{
    if (refreshMilliHz == 0)
        refreshMilliHz = kDefaultRefreshMilliHz;
    if (!isSaneCustomMode(width, height, refreshMilliHz))
        return std::nullopt;

    const double fieldRate = refreshMilliHz / 1000.0;
    const double horizontalPeriod =
            (1000000.0 / fieldRate - kMinimumVerticalBlankMicroseconds) / height;
    if (!(horizontalPeriod > 0))
        return std::nullopt;
    int verticalBlank = int(kMinimumVerticalBlankMicroseconds / horizontalPeriod) + 1;
    const int minimumBlank =
            kVerticalFrontPorch + cvtVsyncWidth(width, height) + kVerticalBackPorchMinimum;
    verticalBlank = std::max(verticalBlank, minimumBlank);

    DisplayMode mode;
    mode.pixelSize = {width, height};
    mode.horizontalTotal = width + kHorizontalBlank;
    mode.verticalTotal = height + verticalBlank;
    long long clock = static_cast<long long>(mode.horizontalTotal * 1000.0 / horizontalPeriod);
    clock -= clock % kClockStepKHz;
    if (clock <= 0 || clock > kMaximumPixelClockKHz)
        return std::nullopt;
    mode.pixelClockKHz = int(clock);
    mode.refreshMilliHz = derivedRefreshMilliHz(mode);
    mode.flags = kModeFlagPositiveHsync | kModeFlagNegativeVsync;
    mode.name = std::format("{}x{}@{}", width, height, refreshName(refreshMilliHz));
    mode.preferred = false;
    if (!mode.isValid() || !isSaneCustomMode(width, height, mode.refreshMilliHz))
        return std::nullopt;
    return mode;
}

bool isWellFormedCustomMode(const DisplayMode &mode)
{
    if (!mode.isValid() || !isSaneCustomMode(mode.pixelSize.width(), mode.pixelSize.height(),
                                             mode.refreshMilliHz))
        return false;
    if (mode.flags & (kModeFlagInterlace | kModeFlagDoubleScan))
        return false;
    if (mode.pixelClockKHz <= 0 || mode.pixelClockKHz > kMaximumPixelClockKHz)
        return false;
    const int horizontalBlank = mode.horizontalTotal - mode.pixelSize.width();
    const int verticalBlank = mode.verticalTotal - mode.pixelSize.height();
    // At least the 80 pixels a reduced-blanking sync pulse needs centred in
    // the blanking, and at most a blanking no real timing has.
    if (horizontalBlank < 80 || horizontalBlank > 8192 || verticalBlank < 16
        || verticalBlank > 8192)
        return false;
    const int derived = derivedRefreshMilliHz(mode);
    if (derived <= 0)
        return false;
    const int tolerance = std::max(2000, mode.refreshMilliHz / 50);
    return std::abs(derived - mode.refreshMilliHz) <= tolerance;
}

void appendCustomDisplayModes(std::vector<DisplayMode> &modes,
                              const std::vector<CustomModeSpec> &specs)
{
    for (const CustomModeSpec &spec : specs) {
        const auto generated = makeCustomDisplayMode(spec.width, spec.height, spec.refreshMilliHz);
        if (!generated)
            continue;
        const bool present = std::any_of(modes.begin(), modes.end(), [&](const DisplayMode &mode) {
            return mode.stableKey() == generated->stableKey();
        });
        if (!present)
            modes.push_back(*generated);
    }
}

} // namespace cutefish::display
