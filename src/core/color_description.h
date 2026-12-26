// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_CORE_COLOR_DESCRIPTION_H_
#define CUTEFISH_CORE_COLOR_DESCRIPTION_H_

#include <array>
#include <cstdint>

namespace cutefish::core {

struct CieXy {
    float x = 0.0f;
    float y = 0.0f;

    friend bool operator==(const CieXy &, const CieXy &) = default;
};

struct ColorPrimaries {
    CieXy red;
    CieXy green;
    CieXy blue;
    CieXy white;

    static constexpr ColorPrimaries srgb()
    {
        return {{0.640f, 0.330f}, {0.300f, 0.600f}, {0.150f, 0.060f}, {0.3127f, 0.3290f}};
    }

    static constexpr ColorPrimaries displayP3()
    {
        return {{0.680f, 0.320f}, {0.265f, 0.690f}, {0.150f, 0.060f}, {0.3127f, 0.3290f}};
    }

    static constexpr ColorPrimaries bt2020()
    {
        return {{0.708f, 0.292f}, {0.170f, 0.797f}, {0.131f, 0.046f}, {0.3127f, 0.3290f}};
    }

    bool isValid() const;
    bool nearlyEquals(const ColorPrimaries &other, float tolerance = 1e-4f) const;

    friend bool operator==(const ColorPrimaries &, const ColorPrimaries &) = default;
};

enum class NamedPrimaries : uint8_t {
    Custom = 0,
    Srgb = 1,
    DisplayP3 = 2,
    Bt2020 = 3,
};

enum class TransferFunction : uint8_t {
    Srgb = 0,
    Gamma22 = 1,
    Linear = 2,
    Power = 3,
};

struct ColorDescription {
    ColorPrimaries primaries = ColorPrimaries::srgb();
    NamedPrimaries namedPrimaries = NamedPrimaries::Srgb;
    TransferFunction transferFunction = TransferFunction::Srgb;
    // Used only when transferFunction == TransferFunction::Power.
    float transferPower = 2.2f;
    float minLuminance = 0.2f;
    float maxLuminance = 80.0f;
    float referenceLuminance = 80.0f;

    static constexpr ColorDescription srgb()
    {
        return {ColorPrimaries::srgb(), NamedPrimaries::Srgb, TransferFunction::Srgb, 2.2f,
                0.2f, 80.0f, 80.0f};
    }

    static constexpr ColorDescription displayP3()
    {
        return {ColorPrimaries::displayP3(), NamedPrimaries::DisplayP3, TransferFunction::Srgb,
                2.2f, 0.2f, 80.0f, 80.0f};
    }

    static constexpr ColorDescription bt2020()
    {
        return {ColorPrimaries::bt2020(), NamedPrimaries::Bt2020, TransferFunction::Srgb,
                2.2f, 0.2f, 80.0f, 80.0f};
    }

    bool isSrgb() const;
    bool effectivelyEquals(const ColorDescription &other) const;

    friend bool operator==(const ColorDescription &, const ColorDescription &) = default;
};

// Column-major 3x3 matrix matching GLSL mat3 layout.
struct Mat3 {
    std::array<float, 9> m {1, 0, 0, 0, 1, 0, 0, 0, 1};

    static constexpr Mat3 identity() { return {}; }

    std::array<float, 3> multiply(float r, float g, float b) const;

    friend bool operator==(const Mat3 &, const Mat3 &) = default;
};

struct ColorConversion {
    bool isNoop = true;
    Mat3 matrix = Mat3::identity();
    TransferFunction sourceTf = TransferFunction::Srgb;
    float sourcePower = 2.2f;
    TransferFunction targetTf = TransferFunction::Srgb;
    float targetPower = 2.2f;

    static ColorConversion between(const ColorDescription &source,
                                   const ColorDescription &target);

    // Converts a single straight-alpha RGB triplet in [0, 1].
    std::array<float, 3> apply(float r, float g, float b) const;
};

} // namespace cutefish::core

#endif // CUTEFISH_CORE_COLOR_DESCRIPTION_H_
