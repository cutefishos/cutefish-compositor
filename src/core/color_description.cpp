// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "core/color_description.h"

#include <algorithm>
#include <cmath>

namespace cutefish::core {

namespace {

struct Vec3 {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
};

// Row-major 3x3 double-precision matrix for colorimetry math.
struct Mat3d {
    double v[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
};

bool validChromaticity(const CieXy &xy)
{
    return std::isfinite(xy.x) && std::isfinite(xy.y) && xy.x > 1e-4f && xy.y > 1e-4f
            && (xy.x + xy.y) <= 1.0f + 1e-5f;
}

Vec3 xyToXyz(const CieXy &xy)
{
    const double x = xy.x;
    const double y = xy.y;
    return {x / y, 1.0, (1.0 - x - y) / y};
}

Vec3 mul(const Mat3d &m, const Vec3 &v)
{
    return {m.v[0][0] * v.x + m.v[0][1] * v.y + m.v[0][2] * v.z,
            m.v[1][0] * v.x + m.v[1][1] * v.y + m.v[1][2] * v.z,
            m.v[2][0] * v.x + m.v[2][1] * v.y + m.v[2][2] * v.z};
}

Mat3d mul(const Mat3d &a, const Mat3d &b)
{
    Mat3d out {};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            out.v[r][c] = a.v[r][0] * b.v[0][c] + a.v[r][1] * b.v[1][c]
                    + a.v[r][2] * b.v[2][c];
        }
    }
    return out;
}

bool invert(const Mat3d &m, Mat3d &out)
{
    const double c00 = m.v[1][1] * m.v[2][2] - m.v[1][2] * m.v[2][1];
    const double c01 = -(m.v[1][0] * m.v[2][2] - m.v[1][2] * m.v[2][0]);
    const double c02 = m.v[1][0] * m.v[2][1] - m.v[1][1] * m.v[2][0];
    const double det = m.v[0][0] * c00 + m.v[0][1] * c01 + m.v[0][2] * c02;
    if (!std::isfinite(det) || std::abs(det) < 1e-12)
        return false;
    const double invDet = 1.0 / det;
    out.v[0][0] = c00 * invDet;
    out.v[0][1] = -(m.v[0][1] * m.v[2][2] - m.v[0][2] * m.v[2][1]) * invDet;
    out.v[0][2] = (m.v[0][1] * m.v[1][2] - m.v[0][2] * m.v[1][1]) * invDet;
    out.v[1][0] = c01 * invDet;
    out.v[1][1] = (m.v[0][0] * m.v[2][2] - m.v[0][2] * m.v[2][0]) * invDet;
    out.v[1][2] = -(m.v[0][0] * m.v[1][2] - m.v[0][2] * m.v[1][0]) * invDet;
    out.v[2][0] = c02 * invDet;
    out.v[2][1] = -(m.v[0][0] * m.v[2][1] - m.v[0][1] * m.v[2][0]) * invDet;
    out.v[2][2] = (m.v[0][0] * m.v[1][1] - m.v[0][1] * m.v[1][0]) * invDet;
    return true;
}

bool rgbToXyzMatrix(const ColorPrimaries &p, Mat3d &out)
{
    if (!validChromaticity(p.red) || !validChromaticity(p.green) || !validChromaticity(p.blue)
        || !validChromaticity(p.white))
        return false;
    const Vec3 r = xyToXyz(p.red);
    const Vec3 g = xyToXyz(p.green);
    const Vec3 b = xyToXyz(p.blue);
    const Vec3 w = xyToXyz(p.white);
    const Mat3d raw {{{r.x, g.x, b.x}, {r.y, g.y, b.y}, {r.z, g.z, b.z}}};
    Mat3d rawInv;
    if (!invert(raw, rawInv))
        return false;
    const Vec3 s = mul(rawInv, w);
    if (!std::isfinite(s.x) || !std::isfinite(s.y) || !std::isfinite(s.z) || !(s.x > 0.0)
        || !(s.y > 0.0) || !(s.z > 0.0))
        return false;
    out.v[0][0] = r.x * s.x;
    out.v[0][1] = g.x * s.y;
    out.v[0][2] = b.x * s.z;
    out.v[1][0] = r.y * s.x;
    out.v[1][1] = g.y * s.y;
    out.v[1][2] = b.y * s.z;
    out.v[2][0] = r.z * s.x;
    out.v[2][1] = g.z * s.y;
    out.v[2][2] = b.z * s.z;
    return true;
}

Mat3d bradfordAdaptation(const CieXy &srcWhite, const CieXy &dstWhite)
{
    if (!validChromaticity(srcWhite) || !validChromaticity(dstWhite))
        return {};
    if (std::abs(srcWhite.x - dstWhite.x) < 1e-5f && std::abs(srcWhite.y - dstWhite.y) < 1e-5f)
        return {};
    static constexpr Mat3d kBradford {{
            {0.8951000, 0.2664000, -0.1614000},
            {-0.7502000, 1.7135000, 0.0367000},
            {0.0389000, -0.0685000, 1.0296000},
    }};
    static constexpr Mat3d kBradfordInv {{
            {0.9869929, -0.1470543, 0.1599627},
            {0.4323053, 0.5183603, 0.0492912},
            {-0.0085287, 0.0400428, 0.9684867},
    }};
    const Vec3 srcCone = mul(kBradford, xyToXyz(srcWhite));
    const Vec3 dstCone = mul(kBradford, xyToXyz(dstWhite));
    if (!std::isfinite(srcCone.x) || !std::isfinite(srcCone.y) || !std::isfinite(srcCone.z)
        || !std::isfinite(dstCone.x) || !std::isfinite(dstCone.y) || !std::isfinite(dstCone.z)
        || !(std::abs(srcCone.x) >= 1e-9) || !(std::abs(srcCone.y) >= 1e-9)
        || !(std::abs(srcCone.z) >= 1e-9))
        return {};
    const Mat3d scale {{
            {dstCone.x / srcCone.x, 0.0, 0.0},
            {0.0, dstCone.y / srcCone.y, 0.0},
            {0.0, 0.0, dstCone.z / srcCone.z},
    }};
    return mul(kBradfordInv, mul(scale, kBradford));
}

float srgbToLinear(float c)
{
    c = std::max(c, 0.0f);
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

float linearToSrgb(float c)
{
    c = std::clamp(c, 0.0f, 1.0f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

float sanitizePower(float power)
{
    return (std::isfinite(power) && power >= 1e-4f) ? power : 1.0f;
}

float applyEotf(float c, TransferFunction tf, float power)
{
    if (!std::isfinite(c))
        return 0.0f;
    // ext_linear is defined over all real numbers; preserve negative values
    // through the gamut matrix so out-of-gamut colors convert accurately.
    if (tf == TransferFunction::Linear)
        return c;
    if (tf == TransferFunction::Power)
        return std::copysign(std::pow(std::abs(c), sanitizePower(power)), c);
    c = std::max(c, 0.0f);
    switch (tf) {
    case TransferFunction::Srgb:
        return srgbToLinear(c);
    case TransferFunction::Gamma22:
        return std::pow(c, 2.2f);
    case TransferFunction::Linear:
        return c;
    case TransferFunction::Power:
        return std::pow(c, sanitizePower(power));
    }
    return srgbToLinear(c);
}

float applyInvEotf(float c, TransferFunction tf, float power)
{
    if (!std::isfinite(c))
        return 0.0f;
    c = std::clamp(c, 0.0f, 1.0f);
    switch (tf) {
    case TransferFunction::Srgb:
        return linearToSrgb(c);
    case TransferFunction::Gamma22:
        return std::pow(c, 1.0f / 2.2f);
    case TransferFunction::Linear:
        return c;
    case TransferFunction::Power:
        return std::pow(c, 1.0f / sanitizePower(power));
    }
    return linearToSrgb(c);
}

bool transferFunctionsEqual(const ColorDescription &a, const ColorDescription &b)
{
    if (a.transferFunction != b.transferFunction) {
        if (a.transferFunction == TransferFunction::Gamma22
            && b.transferFunction == TransferFunction::Power)
            return std::abs(b.transferPower - 2.2f) < 1e-4f;
        if (b.transferFunction == TransferFunction::Gamma22
            && a.transferFunction == TransferFunction::Power)
            return std::abs(a.transferPower - 2.2f) < 1e-4f;
        return false;
    }
    if (a.transferFunction == TransferFunction::Power)
        return std::abs(a.transferPower - b.transferPower) < 1e-4f;
    return true;
}

} // namespace

bool ColorPrimaries::isValid() const
{
    if (!validChromaticity(red) || !validChromaticity(green) || !validChromaticity(blue)
        || !validChromaticity(white))
        return false;
    const double area = 0.5
            * ((green.x - red.x) * (blue.y - red.y) - (blue.x - red.x) * (green.y - red.y));
    if (std::abs(area) <= 0.02)
        return false;
    Mat3d m;
    return rgbToXyzMatrix(*this, m);
}

bool ColorPrimaries::nearlyEquals(const ColorPrimaries &other, float tolerance) const
{
    const auto near = [tolerance](const CieXy &a, const CieXy &b) {
        return std::abs(a.x - b.x) <= tolerance && std::abs(a.y - b.y) <= tolerance;
    };
    return near(red, other.red) && near(green, other.green) && near(blue, other.blue)
            && near(white, other.white);
}

bool ColorDescription::isSrgb() const
{
    return effectivelyEquals(srgb());
}

bool ColorDescription::effectivelyEquals(const ColorDescription &other) const
{
    return primaries.nearlyEquals(other.primaries, 1e-4f) && transferFunctionsEqual(*this, other);
}

std::array<float, 3> Mat3::multiply(float r, float g, float b) const
{
    return {m[0] * r + m[3] * g + m[6] * b,
            m[1] * r + m[4] * g + m[7] * b,
            m[2] * r + m[5] * g + m[8] * b};
}

ColorConversion ColorConversion::between(const ColorDescription &source,
                                         const ColorDescription &target)
{
    ColorConversion result;
    result.sourceTf = source.transferFunction;
    result.sourcePower = source.transferPower;
    result.targetTf = target.transferFunction;
    result.targetPower = target.transferPower;

    if (source.effectivelyEquals(target)) {
        result.isNoop = true;
        result.matrix = Mat3::identity();
        return result;
    }

    Mat3d srcToXyz;
    Mat3d dstToXyz;
    Mat3d xyzToDst;
    if (!rgbToXyzMatrix(source.primaries, srcToXyz) || !rgbToXyzMatrix(target.primaries, dstToXyz)
        || !invert(dstToXyz, xyzToDst)) {
        result.isNoop = true;
        result.matrix = Mat3::identity();
        return result;
    }

    const Mat3d adapt = bradfordAdaptation(source.primaries.white, target.primaries.white);
    const Mat3d combined = mul(xyzToDst, mul(adapt, srcToXyz));

    // Store column-major for glUniformMatrix3fv(..., GL_FALSE, ...).
    for (int col = 0; col < 3; ++col) {
        for (int row = 0; row < 3; ++row)
            result.matrix.m[col * 3 + row] = static_cast<float>(combined.v[row][col]);
    }
    result.isNoop = false;
    return result;
}

std::array<float, 3> ColorConversion::apply(float r, float g, float b) const
{
    if (isNoop)
        return {r, g, b};
    const float lr = applyEotf(r, sourceTf, sourcePower);
    const float lg = applyEotf(g, sourceTf, sourcePower);
    const float lb = applyEotf(b, sourceTf, sourcePower);
    const auto dst = matrix.multiply(lr, lg, lb);
    return {applyInvEotf(dst[0], targetTf, targetPower),
            applyInvEotf(dst[1], targetTf, targetPower),
            applyInvEotf(dst[2], targetTf, targetPower)};
}

} // namespace cutefish::core
