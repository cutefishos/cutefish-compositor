// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <algorithm>
#include <array>
#include <cmath>

namespace cutefish::render {

// Applied to the display output after composition.
// Supports both diagonal RGB gains (Night Light, software/LUT fallback) and
// full row-major 3x3 chromatic adaptation matrices (True Tone via DRM CTM).
struct ColorTransform {
    std::array<float, 9> matrix = {
        1.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 1.0f,
    };

    constexpr ColorTransform() = default;

    constexpr ColorTransform(float r, float g, float b)
        : matrix{r, 0.0f, 0.0f, 0.0f, g, 0.0f, 0.0f, 0.0f, b}
    {
    }

    static constexpr ColorTransform fromDiagonal(float r, float g, float b)
    {
        return ColorTransform(r, g, b);
    }

    static constexpr ColorTransform fromMatrix(const std::array<float, 9> &m)
    {
        ColorTransform t;
        t.matrix = m;
        return t;
    }

    constexpr float red() const { return matrix[0]; }
    constexpr float green() const { return matrix[4]; }
    constexpr float blue() const { return matrix[8]; }

    constexpr float rowSum(int row) const
    {
        return matrix[row * 3 + 0] + matrix[row * 3 + 1] + matrix[row * 3 + 2];
    }

    constexpr float positiveRowSum(int row) const
    {
        return std::max(matrix[row * 3 + 0], 0.0f)
             + std::max(matrix[row * 3 + 1], 0.0f)
             + std::max(matrix[row * 3 + 2], 0.0f);
    }

    constexpr bool isDiagonal() const
    {
        return matrix[1] == 0.0f && matrix[2] == 0.0f
            && matrix[3] == 0.0f && matrix[5] == 0.0f
            && matrix[6] == 0.0f && matrix[7] == 0.0f;
    }

    constexpr bool isIdentity() const
    {
        return isDiagonal() && matrix[0] == 1.0f && matrix[4] == 1.0f && matrix[8] == 1.0f;
    }

    // Matrix multiplication: (lhs * rhs) applied to column vector v gives lhs * (rhs * v).
    friend constexpr ColorTransform operator*(const ColorTransform &lhs, const ColorTransform &rhs)
    {
        std::array<float, 9> out {};
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                out[r * 3 + c] = lhs.matrix[r * 3 + 0] * rhs.matrix[0 * 3 + c]
                               + lhs.matrix[r * 3 + 1] * rhs.matrix[1 * 3 + c]
                               + lhs.matrix[r * 3 + 2] * rhs.matrix[2 * 3 + c];
            }
        }
        return fromMatrix(out);
    }

    // Scales the matrix by 1/s where s = max(1.0, max_i sum_j max(M_ij, 0.0))
    // so no channel exceeds 1.0 for any in-gamut [0, 1]^3 input.
    // Any non-finite entry falls back to identity.
    ColorTransform normalizedForCtm() const
    {
        for (float v : matrix) {
            if (!std::isfinite(v))
                return ColorTransform();
        }
        float maxPositiveRowSum = 1.0f;
        for (int r = 0; r < 3; ++r) {
            const float sum = positiveRowSum(r);
            if (sum > maxPositiveRowSum)
                maxPositiveRowSum = sum;
        }
        if (maxPositiveRowSum <= 1.0f)
            return *this;
        const float inv = 1.0f / maxPositiveRowSum;
        std::array<float, 9> scaled {};
        for (size_t i = 0; i < 9; ++i)
            scaled[i] = matrix[i] * inv;
        return fromMatrix(scaled);
    }

    friend bool operator==(const ColorTransform &, const ColorTransform &) = default;
};

} // namespace cutefish::render
