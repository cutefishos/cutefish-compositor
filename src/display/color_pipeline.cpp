// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "display/color_pipeline.h"

#include <algorithm>

#include "base/settings.h"
#include "core/logging.h"

namespace cutefish::display {
namespace {

constexpr const char *kTrueToneEnabledKey = "TrueTone/enabled";

// Minimum combined green/blue row-sum floor when both Night Light and warm
// True Tone attenuate the same channel, preventing excessive double-crushing
// while still respecting Night Light's own lower bound (e.g. blue=0 at s=1).
constexpr float kMinCombinedGreen = 0.35f;
constexpr float kMinCombinedBlue = 0.15f;

float rowSum(const render::ColorTransform &transform, int row)
{
    return transform.rowSum(row);
}

float positiveRowSum(const std::array<float, 9> &matrix, int row)
{
    return std::max(matrix[row * 3 + 0], 0.0f)
         + std::max(matrix[row * 3 + 1], 0.0f)
         + std::max(matrix[row * 3 + 2], 0.0f);
}

void scaleRow(std::array<float, 9> &matrix, int row, float factor)
{
    matrix[row * 3 + 0] *= factor;
    matrix[row * 3 + 1] *= factor;
    matrix[row * 3 + 2] *= factor;
}

} // namespace

ColorPipeline::ColorPipeline(Apply apply, std::string settingsFile)
    : m_apply(std::move(apply))
    , m_settingsFile(std::move(settingsFile))
{
    if (!m_settingsFile.empty()) {
        base::Settings settings(m_settingsFile);
        m_trueToneEnabled = settings.boolValue(kTrueToneEnabledKey, false);
    }
}

void ColorPipeline::setNightLightTransform(const render::ColorTransform &transform)
{
    if (transform == m_nightLight)
        return;
    m_nightLight = transform;
    applyComposed();
}

void ColorPipeline::setTrueToneMatrix(const std::array<float, 9> &matrix, bool enabled)
{
    const bool enabledChanged = (enabled != m_trueToneEnabled);
    m_trueToneEnabled = enabled;
    m_trueTone = enabled ? render::ColorTransform::fromMatrix(matrix) : render::ColorTransform();
    if (enabledChanged)
        persistTrueToneEnabled(enabled);
    applyComposed();
}

render::ColorTransform ColorPipeline::composedTransform() const
{
    return compose(m_nightLight, m_trueToneEnabled ? m_trueTone : render::ColorTransform());
}

render::ColorTransform ColorPipeline::compose(const render::ColorTransform &nightLight,
                                              const render::ColorTransform &trueTone)
{
    render::ColorTransform composed = (nightLight * trueTone).normalizedForCtm();

    if (!nightLight.isIdentity() && !trueTone.isIdentity()) {
        const render::ColorTransform ttNorm = trueTone.normalizedForCtm();
        std::array<float, 9> adjusted = composed.matrix;
        bool modified = false;

        const auto clampChannel = [&](int row, float nlSum, float floorLimit) {
            const float ttSum = rowSum(ttNorm, row);
            const float combinedSum = rowSum(composed, row);
            if (nlSum < 1.0f && ttSum < 1.0f && combinedSum > 1e-4f) {
                const float targetFloor = std::min({floorLimit, nlSum, ttSum});
                if (combinedSum < targetFloor) {
                    const float posSum = positiveRowSum(adjusted, row);
                    const float maxFactor = posSum > 1e-6f ? (1.0f / posSum) : 1.0f;
                    const float factor = std::min(targetFloor / combinedSum, maxFactor);
                    if (factor > 1.0f) {
                        scaleRow(adjusted, row, factor);
                        modified = true;
                    }
                }
            }
        };

        clampChannel(1, rowSum(nightLight, 1), kMinCombinedGreen);
        clampChannel(2, rowSum(nightLight, 2), kMinCombinedBlue);

        if (modified)
            composed = render::ColorTransform::fromMatrix(adjusted).normalizedForCtm();
    }

    return composed;
}

void ColorPipeline::applyComposed()
{
    const render::ColorTransform composed = composedTransform();
    if (composed == m_lastApplied)
        return;
    m_lastApplied = composed;
    if (m_apply)
        m_apply(composed);
}

void ColorPipeline::persistTrueToneEnabled(bool enabled)
{
    if (m_settingsFile.empty())
        return;
    base::Settings settings(m_settingsFile);
    settings.setValue(kTrueToneEnabledKey, enabled);
    if (!settings.sync())
        CF_WARNING(cfWayland) << "Cannot persist True Tone setting to" << m_settingsFile;
}

} // namespace cutefish::display
