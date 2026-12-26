// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <array>
#include <functional>
#include <string>

#include "render/color_transform.h"

namespace cutefish::display {

// Composes independent display color transforms (Night Light and True Tone)
// into a single normalized 3x3 CTM so neither overwrites the other.
class ColorPipeline
{
public:
    using Apply = std::function<void(const render::ColorTransform &)>;

    explicit ColorPipeline(Apply apply, std::string settingsFile = {});

    void setNightLightTransform(const render::ColorTransform &transform);
    void setTrueToneMatrix(const std::array<float, 9> &matrix, bool enabled);

    bool trueToneEnabled() const { return m_trueToneEnabled; }
    const render::ColorTransform &nightLightTransform() const { return m_nightLight; }
    const render::ColorTransform &trueToneTransform() const { return m_trueTone; }
    render::ColorTransform composedTransform() const;

    // Composes CTM_total = (CTM_nightlight * CTM_truetone).normalizedForCtm()
    // with a double-warm safety clamp on green/blue channels when both Night Light
    // and warm True Tone are simultaneously active.
    static render::ColorTransform compose(const render::ColorTransform &nightLight,
                                          const render::ColorTransform &trueTone);

private:
    void applyComposed();
    void persistTrueToneEnabled(bool enabled);

    Apply m_apply;
    std::string m_settingsFile;
    render::ColorTransform m_nightLight;
    render::ColorTransform m_trueTone;
    bool m_trueToneEnabled = false;
    render::ColorTransform m_lastApplied;
};

} // namespace cutefish::display
