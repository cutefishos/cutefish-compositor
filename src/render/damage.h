// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include "render/glass.h"
#include "render/quality_governor.h"
#include "render/output_render_context.h"
#include <algorithm>
#include <cmath>
#include <deque>
#include <optional>
#include <vector>
#include "base/region.h"

namespace cutefish::render {

inline constexpr int kBackdropBlurSupport = 90;

// The farthest texel blur_fragment_shader reaches: fifteen linear taps of two.
inline constexpr int kGaussianMaxReach = 30;
// Skia's kMaxLinearSigma, in texels of the glass capture.
inline constexpr float kMaxGlassSigma = 4;
inline constexpr float kPlainBlurQuality = 0.33f;

// The farthest a reflecting rim reads across its glass, in logical pixels:
// glass_fragment_shader's cap on `across`.
inline constexpr int kRimReflectionReach = 160;

// The farthest the lens moves where it samples, in units of the displacement.
// glass_fragment_shader bends a ray by ray.xy / max(-ray.z, 0.45); the steepest the
// surface can turn it is a grazing one, which leaves it acos(eta) off straight down
// (eta, 1 / ior, is under one), so no ray bends more than sin / max(cos, 0.45) of
// that: 1.37 for glass of 1.7, not the 1 / 0.45 a ray of any direction could.
inline float maxLensBend(float ior)
{
    const float eta = 1.0f / std::max(ior, 1.001f);
    return std::sqrt(1.0f - eta * eta) / std::max(eta, 0.45f);
}

// How far the glass's lens may bend what it shows, in logical pixels.
inline double lensBend(const GlassParams &glass)
{
    return glass.enabled
            ? glass.displacement * maxLensBend(glass.ior) * (1 + std::clamp(glass.chroma, 0.0f, 1.0f))
            : 0;
}

// How far past its lens BackdropFilter captures for `glass`, in logical
// pixels: three sigmas of a plain blur, kBackdropBlurSupport at its full size.
inline float backdropSupport(const GlassParams &glass)
{
    if (!glass.enabled)
        return std::min(3 * glass.plainSigma, float(kBackdropBlurSupport));
    if (glass.sampleReach > 0)
        return std::min(glass.sampleReach, float(kBackdropBlurSupport));
    return float(kBackdropBlurSupport);
}

// Glass samples per output pixel until its sigma passes Skia's kMaxLinearSigma;
// the plain blur is in logical pixels.
inline float backdropQuality(const GlassParams &glass, double scale)
{
    // Capped while frames run long (render/quality_governor.h).
    const float cap = effectiveQualityCap();
    if (!glass.enabled)
        return std::min(kPlainBlurQuality / float(scale), cap);
    const float sigma = std::max(glass.blurSigma, 0.05f) * scale;
    float quality = 1.0f;
    while (sigma * quality > kMaxGlassSigma)
        quality /= 2;
    return std::min(quality, cap);
}

inline int backdropKernelReach(const GlassParams &glass, double scale)
{
    const float sigma =
            (glass.enabled ? std::max(glass.blurSigma, 0.05f) : std::max(glass.plainSigma, 0.05f))
            * float(scale);
    const float scaledSigma = sigma * backdropQuality(glass, scale);
    return std::clamp(int(std::ceil(3.5f * scaledSigma)), 0, kGaussianMaxReach);
}

// In logical pixels.
struct BackdropReach {
    int shown = 0;
    int read = 0;
};

inline BackdropReach backdropReach(const GlassParams &glass, double scale)
{
    const double texel = 1 / (backdropQuality(glass, scale) * scale);
    const int reach = std::min(kGaussianMaxReach, backdropKernelReach(glass, scale) + 1);
    const double bend = lensBend(glass);
    // A change shows on the edge across the glass from it.
    const bool reflects = glass.enabled && glass.rim > 0 && glass.rimStyle == GlassRim::Reflection;
    const double across = reflects ? kRimReflectionReach : 0;
    return {int(std::ceil((reach + 5) * texel + std::max(bend, across))),
            int(std::ceil((2 * reach + 4) * texel))};
}

// The items' own bends and the aura's blur reach as far.
inline BackdropReach backdropReach(const GlassParams &glass, const std::vector<BackdropItem> &items, double scale)
{
    BackdropReach reach = backdropReach(glass, scale);
    if (!glass.enabled)
        return reach;
    for (const BackdropItem &item : items) {
        if (!item.glass)
            continue;
        GlassParams own = glass;
        own.displacement = item.glass->displacement;
        own.chroma = item.glass->chroma;
        reach.shown = std::max(reach.shown, backdropReach(own, scale).shown);
    }
    if (glass.auraSpread > 0 && glass.auraSigma > 0)
        reach.shown = std::max(reach.shown, int(std::ceil(3 * glass.auraSigma)) + 1);
    return reach;
}

inline base::Rect physicalDamage(const base::Region &damage, const OutputRenderContext &context,
                            const base::Size &targetSize)
{
    const base::Rect target(base::Point(), targetSize);
    const base::Rect content = context.nativeContentRect.isEmpty() ? target : context.nativeContentRect;
    if (context.transform > 3 || context.scale <= 0)
        return target;
    // drawTextureMapped rounds a native-density texture's origin and size
    // apart, which can reach one pixel past the enclosing rect on the far side.
    const double overhang = context.scale == std::floor(context.scale) ? 0 : 1;
    base::Region result;
    for (const base::Rect &rect : damage.intersected(context.logicalViewport)) {
        base::RectF local(rect.translated(-context.logicalViewport.topLeft()));
        local = base::RectF(local.topLeft() * context.scale,
                       local.size() * context.scale + base::SizeF(overhang, overhang));
        const double w = content.width(), h = content.height();
        switch (context.transform) {
        case 1:
            local = base::RectF(local.y(), h - local.x() - local.width(), local.height(), local.width());
            break;
        case 2:
            local = base::RectF(w - local.x() - local.width(), h - local.y() - local.height(),
                           local.width(), local.height());
            break;
        case 3:
            local = base::RectF(w - local.y() - local.height(), local.x(), local.height(),
                           local.width());
            break;
        }
        // Enclose after transforming; adjacent fractional edges must never lose pixels.
        result += local.translated(content.topLeft()).toEnclosingRect().intersected(content);
    }
    return result.boundingRect().intersected(target);
}

// None for flips.
inline std::optional<base::Rect> logicalRepaint(const base::Rect &repaint,
                                           const OutputRenderContext &context,
                                           const base::Size &targetSize)
{
    if (context.transform > 3 || context.scale <= 0)
        return std::nullopt;
    const base::Rect content = context.nativeContentRect.isEmpty() ? base::Rect(base::Point(), targetSize)
                                                              : context.nativeContentRect;
    base::RectF local(repaint.translated(-content.topLeft()));
    const double w = content.width(), h = content.height();
    switch (context.transform) {
    case 1:
        local = base::RectF(h - local.y() - local.height(), local.x(), local.height(), local.width());
        break;
    case 2:
        local = base::RectF(w - local.x() - local.width(), h - local.y() - local.height(),
                       local.width(), local.height());
        break;
    case 3:
        local = base::RectF(local.y(), w - local.x() - local.width(), local.height(), local.width());
        break;
    }
    local = base::RectF(local.topLeft() / context.scale, local.size() / context.scale);
    // A pixel more on every side covers the overhang and the rounding out.
    return local.toEnclosingRect()
            .adjusted(-1, -1, 1, 1)
            .translated(context.logicalViewport.topLeft());
}

// A blur reads all of `samples`, and outside the repaint the target holds a
// finished frame, so a repaint reaching a region takes in all of it.
inline base::Rect coverSamples(base::Rect repaint, const std::vector<base::Rect> &samples)
{
    for (bool grown = true; grown && !repaint.isEmpty();) {
        grown = false;
        for (const base::Rect &sampled : samples) {
            if (repaint.intersects(sampled) && !repaint.contains(sampled)) {
                repaint = repaint.united(sampled);
                grown = true;
            }
        }
    }
    return repaint;
}

inline base::Rect coverSamples(const base::Rect &repaint, const std::vector<base::Rect> &samples,
                          const OutputRenderContext &context, const base::Size &targetSize)
{
    std::vector<base::Rect> physical;
    for (const base::Rect &sampled : samples)
        physical.push_back(physicalDamage(sampled, context, targetSize));
    return coverSamples(repaint, physical);
}

class BufferDamageHistory
{
public:
    base::Rect repair(const base::Rect &damage, int age, const base::Rect &full) const
    {
        if (age <= 0 || size_t(age - 1) > m_history.size())
            return full;
        base::Rect result = damage;
        for (int i = 0; i < age - 1; ++i)
            result = result.united(m_history[i]);
        return result.intersected(full);
    }

    // repair() as a region: the swap damage the driver is told about stays the
    // union of every frame the presented buffer's age skips, so multiple
    // rectangles survive instead of collapsing into their bounding box.
    base::Region repairRegion(const base::Region &damage, int age, const base::Rect &full) const
    {
        if (age <= 0 || size_t(age - 1) > m_history.size())
            return base::Region(full);
        base::Region result = damage;
        for (int i = 0; i < age - 1; ++i)
            result += m_history[i];
        return result.intersected(full);
    }

    void presented(const base::Rect &damage)
    {
        m_history.push_front(damage);
        if (m_history.size() > 16)
            m_history.pop_back();
    }

    void reset() { m_history.clear(); }

private:
    std::deque<base::Rect> m_history;
};

} // namespace cutefish::render
